#include "hbf_eventlab/runtime/read_path.hpp"
#include <utility>

namespace hbf_eventlab {
namespace {
ReadSubmission deferred_read(std::vector<WaitKey> keys) {
    return {SubmitResult::Backpressured,ReadDisposition::Deferred,{},{},std::move(keys)};
}
}
WaitKey ReadPath::result_space(ChannelId ch) const {
    return WaitKey::channel_key(WaitReason::ResultSpace,results_.space_channel(ch));
}
void ReadPath::release_result(std::optional<ReadResultLease>& data,ChannelId ch) {
    const bool released=data && data->belongs_to(results_);
    data.reset();
    if(released)admission_.notifications().notify(result_space(ch));
}
ReadPath::ReadPath(const StaticDeviceDescription& d,const IAddressLayout& layout,
        CapacityRetirementCoordinator& capacity,NandMediaState& media,CommandAdmission& admission,
        const WritePath& writes,IReadResultStorage& results)
    : description_(d),layout_(layout),capacity_(capacity),media_(media),admission_(admission),writes_(writes),results_(results) {
    if (&d!=&writes.description_ || &layout!=&writes.layout_ || &capacity!=&writes.capacity_ ||
        &media!=&writes.media_ || &admission!=&writes.admission_)
        throw std::invalid_argument("read/write paths must share runtime and command ledger");
}
ReadPath::~ReadPath() {
    for (auto& item:parents_) {
        auto& p=item.second;
        if (p.wait) admission_.notifications().cancel(*p.wait);
        if (p.guard) capacity_.release_read(*p.guard,false);
        admission_.read_order().abandon(item.first);
        admission_.abandon_on_shutdown(item.first.first,item.first.second);
    }
}
ReadPath::Parent& ReadPath::accept_parent(const HostCommand& cmd) {
    const CandidateId id{checked_add(next_candidate_,1)};
    if (admission_.try_accept(cmd)!=SubmitResult::Accepted) throw std::logic_error("admission changed after preflight");
    admission_.read_order().accept({cmd.address.channel,cmd.id},cmd.read_group);
    auto& p=parents_.emplace(CommandKey{cmd.address.channel,cmd.id},
        Parent{cmd,id,{},{},{},{},false}).first->second;
    next_candidate_=id.value; return p;
}
ReadPath::Observation ReadPath::observe(const HostCommand& cmd) const {
    const auto logical=layout_.logical_view(cmd.address);
    if (capacity_.retired(logical.block)) return {true,{ReadStatus::InvalidAddress},{}};
    const auto view=writes_.read_view(logical.block);
    if (view.current_contents) {
        const auto forward=writes_.forward({cmd.address.channel,LocalDlu{cmd.address.local.value/dlu_bytes}},
            static_cast<std::uint32_t>(cmd.address.local.value%dlu_bytes/host_unit_bytes));
        if (forward.kind!=ForwardKind::NoPendingWrite) {
            if (cmd.read_group) throw std::invalid_argument("LIMIT-READ-001: ordered Pending reads are unsupported");
            if (forward.kind==ForwardKind::Available) return {true,{ReadStatus::Success},forward.data};
            return {true,{ReadStatus::PendingWriteMissing},{}};
        }
    }
    if (view.replay==ReplayPhase::AwaitingRestart)
        return {true,{ReadStatus::TemporarilyRestricted,ReadRestrictionReason::AwaitingReplay},{}};
    if (view.replay==ReplayPhase::Replaying)
        return {true,{ReadStatus::TemporarilyRestricted,ReadRestrictionReason::ReplayInProgress},{}};
    if (!view.current_contents) return {true,{ReadStatus::UnwrittenPage},{}};
    const auto target=capacity_.inspect(cmd.address);
    if (media_.unusable(block_of(target)))
        return {true,{ReadStatus::TemporarilyRestricted,ReadRestrictionReason::PhysicalRepairRequired},{}};
    Observation result;
    result.target=target;
    if(view.preparation==BlockPreparation::ErasePending) result.erase_pending=logical.block;
    return result;
}
ReadSubmission ReadPath::immediate(const HostCommand& cmd,Observation observation) {
    std::optional<ReadResultLease> data;
    if (observation.data) {
        const auto slot=results_.reserve(cmd.address.channel); if (!slot) return deferred_read({result_space(cmd.address.channel)});
        data.emplace(results_,*slot); data->store(*observation.data);
    }
    auto& p=accept_parent(cmd);
    p.response=observation.result; p.result=std::move(data);
    if(response_ready_)response_ready_(cmd.address.channel,cmd.id);
    admission_.notifications().notify(WaitKey::channel_key(WaitReason::ResponseReady,cmd.address.channel));
    return {SubmitResult::Accepted,observation.data?ReadDisposition::Forwarded:ReadDisposition::Error,
        observation.result.status,{},{}};
}
ReadSubmission ReadPath::submit(const HostCommand& cmd) {
    if (cmd.op!=Op::Read) throw std::invalid_argument("ReadPath accepts reads only");
    if (admission_.contains(cmd.address.channel,cmd.id)) throw std::logic_error("duplicate outstanding command ID");
    if (!admission_.has_credit(cmd.address.channel))
        return deferred_read({WaitKey::channel_key(WaitReason::Credit,cmd.address.channel)});
    const auto normalized=inspect_command(cmd,description_);
    if (normalized.error) return immediate(cmd,{true,{*normalized.error==CommandError::InvalidAddress?
        ReadStatus::InvalidAddress:ReadStatus::InvalidUserField},{}});
    if(cmd.retry_stage>7) return immediate(cmd,{true,{ReadStatus::InvalidUserField},{}});
    if (cmd.size_bytes!=host_unit_bytes) throw std::invalid_argument("read burst unsupported by minimal ReadPath");
    const auto observation=observe(cmd); // includes LIMIT-READ-001 before ANY acceptance side effect
    if (observation.terminal) return immediate(cmd,observation);
    if (observation.erase_pending)
        return deferred_read({WaitKey::block_key(WaitReason::BlockProgress,*observation.erase_pending)});
    const auto guard=capacity_.acquire_read(cmd.address);
    if (!guard) return deferred_read({capacity_.zone_wait(cmd.address)});
    auto& p=accept_parent(cmd); p.guard=guard; ++waiting_;
    const ReadCandidate c{cmd.address.channel,cmd.id,p.identity};
    arm(c);
    return {SubmitResult::Accepted,ReadDisposition::Queued,{},c,{}};
}
bool ReadPath::valid(ReadCandidate c) const {
    const auto it=parents_.find({c.channel,c.command});
    return it!=parents_.end() && it->second.identity==c.identity && !it->second.issued && !it->second.response;
}
std::optional<ReadCandidate> ReadPath::candidate(ChannelId ch,CommandId id) const {
    const auto it=parents_.find({ch,id});
    if (it==parents_.end() || it->second.issued || it->second.response) return {};
    return ReadCandidate{ch,id,it->second.identity};
}
ReadProbe ReadPath::probe(ReadCandidate c, bool require_result_space) const {
    const auto it=parents_.find({c.channel,c.command});
    if(it==parents_.end() || it->second.identity!=c.identity || it->second.issued || it->second.response)
        return {ProbeState::Stale,{},{}};
    const auto& p=it->second;
    const auto observation=observe(p.command);
    if (observation.terminal) return {ProbeState::Terminal,{},{}};
    return probe_nonterminal(p,observation,require_result_space);
}
ReadProbe ReadPath::probe_nonterminal(const Parent& p,const Observation& observation,bool require_result_space) const {
    const auto ch=p.command.address.channel;
    if (!admission_.read_order().head({ch,p.command.id}))
        return {ProbeState::Blocked,{WaitKey::order(ch,*p.command.read_group)},{}};
    if (observation.erase_pending)
        return {ProbeState::Blocked,{WaitKey::block_key(WaitReason::BlockProgress,*observation.erase_pending)},{}};
    if (require_result_space && !results_.can_reserve(ch))
        return {ProbeState::Blocked,{result_space(ch)},{}};
    return {ProbeState::Ready,{},observation.target};
}
void ReadPath::complete(Parent& p,Result result,std::optional<ReadResultLease> data) {
    if (valid_read_data(result.status)!=data.has_value()) throw std::logic_error("read result owner missing");
    if (p.wait) { admission_.notifications().cancel(*p.wait); p.wait.reset(); }
    p.response=result; p.result=std::move(data);
    if (!p.issued) --waiting_;
    if (p.guard) { capacity_.release_read(*p.guard); p.guard.reset(); }
    if(response_ready_)response_ready_(p.command.address.channel,p.command.id);
    admission_.notifications().notify(WaitKey::channel_key(WaitReason::ResponseReady,p.command.address.channel));
}
bool ReadPath::resolve_terminal(ReadCandidate c) {
    const auto it=parents_.find({c.channel,c.command});
    if(it==parents_.end() || it->second.identity!=c.identity || it->second.issued || it->second.response)
        return false;
    return resolve_terminal_state(c,it->second,observe(it->second.command))==TerminalResolution::Completed;
}
ReadProbe ReadPath::probe_for_cache(ReadCandidate c) {
    const auto it=parents_.find({c.channel,c.command});
    if(it==parents_.end() || it->second.identity!=c.identity || it->second.issued || it->second.response)
        return {ProbeState::Stale,{},{}};
    const auto observation=observe(it->second.command);
    const auto state=resolve_terminal_state(c,it->second,observation);
    if(state==TerminalResolution::Completed)return {ProbeState::Stale,{},{}};
    if(state==TerminalResolution::BlockedOnResult)return {ProbeState::Terminal,{},{}};
    return probe_nonterminal(it->second,observation,false);
}
ReadPath::TerminalResolution ReadPath::resolve_terminal_state(ReadCandidate c,Parent& p,const Observation& o) {
    const auto finish_check=[&](TerminalResolution state) {
        const bool needs_space=state==TerminalResolution::BlockedOnResult;
        // Also arm when called directly by the driver: a failed reserve must
        // never rely on a later unrelated event to retry.
        if(p.waiting_result_space!=needs_space || !p.wait) {
            p.waiting_result_space=needs_space;arm(c);
        }
        return state;
    };
    if (!o.terminal) return finish_check(TerminalResolution::Nonterminal);
    std::optional<ReadResultLease> data;
    if (o.data) {
        const auto slot=results_.reserve(c.channel); if (!slot) {
            if(auto* profile=admission_.notifications().runtime_profile())profile->add(RuntimeCounter::ReadResultBlocked);
            return finish_check(TerminalResolution::BlockedOnResult);
        }
        data.emplace(results_,*slot); data->store(*o.data);
    }
    complete(p,o.result,std::move(data));
    return TerminalResolution::Completed;
}
void ReadPath::arm(ReadCandidate c) {
    auto* profile=admission_.notifications().runtime_profile();
    if(profile)profile->add(RuntimeCounter::ReadArms);
    auto& p=parents_.at({c.channel,c.command});
    if (p.wait) admission_.notifications().cancel(*p.wait);
    const auto logical=layout_.logical_view(p.command.address);
    std::vector<WaitObservation> observations;
    auto& signals=admission_.notifications();
    for (const auto key:{WaitKey::block_key(WaitReason::BlockProgress,logical.block),
                         capacity_.zone_wait(p.command.address),
                         WaitKey::physical_state(block_of(capacity_.inspect(p.command.address)))})
        observations.push_back(signals.observe(key));
    if(p.waiting_result_space)observations.push_back(signals.observe(result_space(c.channel)));
    p.wait=signals.subscribe(observations,[this,c] {
        auto* profile=admission_.notifications().runtime_profile();
        RuntimeScope timing(profile,RuntimeRegion::ReadWakeup);
        if(profile)profile->add(RuntimeCounter::ReadWakeups);
        if (!valid(c)) return;
        parents_.at({c.channel,c.command}).wait.reset();
        if (!resolve_terminal(c)) { if(profile)profile->add(RuntimeCounter::ReadRearms); }
        else if(profile)profile->add(RuntimeCounter::ReadWakeResolved);
    });
}
std::optional<ReadOperation> ReadPath::issue(ReadCandidate c) {
    if (!valid(c) || resolve_terminal(c)) return {};
    const auto pview=probe(c); if (pview.state!=ProbeState::Ready) return {};
    const auto slot=results_.reserve(c.channel); if (!slot) return {};
    return issue_impl(c,ReadResultLease(results_,*slot));
}
std::optional<ReadOperation> ReadPath::issue_reserved(ReadCandidate c, ReadResultLease data) {
    std::optional<ReadResultLease> reserved(std::move(data));
    if (!valid(c) || resolve_terminal(c) || probe(c,false).state!=ProbeState::Ready) {
        release_result(reserved,c.channel);return {};
    }
    return issue_impl(c,std::move(*reserved));
}
std::optional<ReadOperation> ReadPath::issue_deferred(ReadCandidate c) {
    if(!valid(c) || resolve_terminal(c) || probe(c,false).state!=ProbeState::Ready) return {};
    return issue_impl(c,std::nullopt);
}
std::optional<ReadOperation> ReadPath::issue_impl(ReadCandidate c,std::optional<ReadResultLease> data) {
    auto& p=parents_.at({c.channel,c.command});
    const auto id=ReadOperationId{checked_add(next_operation_,1)};
    auto address=capacity_.pin_read(p.command.address,*p.guard);
    if (!address) {release_result(data,c.channel);return {};}
    // A deferred driver command only pins its address here. Sample its status
    // and bytes together when the NAND operation actually starts.
    Result result{ReadStatus::UnwrittenPage};
    if(data) {
        if(const auto* page=media_.read(address->physical())) {
            result.status=ReadStatus::Success;
            data->store(page->at(address->physical().byte_offset/host_unit_bytes));
        } else release_result(data,c.channel);
    }
    ReadOperation operation{id,c.channel,c.command,address->physical(),p.command.axi_id,p.command.read_hint};
    reads_.emplace(id,Active{operation,result,std::move(data),std::move(address)});
    if (p.wait) { admission_.notifications().cancel(*p.wait); p.wait.reset(); }
    p.issued=true; --waiting_; next_operation_=id.value;
    return operation;
}
bool ReadPath::serve_cached(ReadCandidate c, ReadResultLease data) {
    std::optional<ReadResultLease> reserved(std::move(data));
    if (!valid(c) || resolve_terminal(c) || probe(c,false).state!=ProbeState::Ready) {
        release_result(reserved,c.channel);return false;
    }
    complete(parents_.at({c.channel,c.command}),{ReadStatus::Success},std::move(reserved));
    return true;
}
std::optional<ReadResultId> ReadPath::result_in(ChannelId ch,CommandId id,const IReadResultStorage& storage) const {
    const auto& p=parents_.at({ch,id});
    if (p.result && p.result->belongs_to(storage)) return p.result->id();
    return {};
}
void ReadPath::transfer_result(ChannelId ch,CommandId id,ReadResultLease destination) {
    auto& p=parents_.at({ch,id});
    if (!p.response || !p.result) throw std::logic_error("no result to transfer");
    destination.store(p.result->load());
    const bool released=p.result->belongs_to(results_);
    p.result=std::move(destination);
    if(released)admission_.notifications().notify(result_space(ch));
}
std::optional<ReadResponse> ReadPath::response(ChannelId ch,CommandId id) const {
    const auto it=parents_.find({ch,id});
    if(it==parents_.end() || !it->second.response || !admission_.read_order().head(it->first)) return {};
    const auto& p=it->second;
    return ReadResponse{ch,id,p.response->status,p.result?std::optional<DataToken>{p.result->load()}:std::nullopt,p.response->restriction,p.response->info};
}
std::vector<ReadOperation> ReadPath::pending_reads() const {
    std::vector<ReadOperation> out; for (const auto& r:reads_) out.push_back(r.second.operation); return out;
}
const PageData* ReadPath::sample_deferred(ReadOperationId id) {
    auto& active=reads_.at(id);
    const auto* page=media_.read(active.operation.physical);
    active.result.status=page?ReadStatus::Success:ReadStatus::UnwrittenPage;
    return page;
}
void ReadPath::bind_fill(ReadOperationId id,ReadResultLease data) {
    auto& active=reads_.at(id);
    if(active.data) throw std::logic_error("read result already bound");
    if(valid_read_data(active.result.status)) active.data.emplace(std::move(data));
}
void ReadPath::finish_read(ReadOperationId id) {
    const auto it=reads_.find(id); if (it==reads_.end()) throw std::logic_error("unknown/stale read operation");
    auto& p=parents_.at({it->second.operation.channel,it->second.operation.command});
    complete(p,it->second.result,std::move(it->second.data));
    reads_.erase(it); // Stable result owner exists before physical lease is released.
    capacity_.publish_releases();
}
std::vector<ReadResponse> ReadPath::responses() const {
    std::vector<ReadResponse> out;
    for (const auto& item:parents_) {
        const auto& p=item.second;
        if (p.response && admission_.read_order().head(item.first))
            out.push_back({item.first.first,item.first.second,p.response->status,
                p.result?std::optional<DataToken>{p.result->load()}:std::nullopt,p.response->restriction,p.response->info});
    }
    return out;
}
void ReadPath::response_delivered(ChannelId ch,CommandId id) {
    auto it=parents_.find({ch,id});
    if (it==parents_.end() || !it->second.response || !admission_.read_order().head({ch,id}))
        throw std::logic_error("read response not deliverable/already delivered");
    const auto group=admission_.read_order().delivered({ch,id});
    admission_.response_delivered(ch,id);
    const bool released=it->second.result && it->second.result->belongs_to(results_);
    parents_.erase(it);
    auto& signals=admission_.notifications();
    if(released)signals.notify(result_space(ch));
    if (group) signals.notify(WaitKey::order(ch,*group));
}
} // namespace hbf_eventlab

