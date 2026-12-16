#include "hbf_eventlab/runtime/device_driver.hpp"
#include <algorithm>

namespace hbf_eventlab {
void DeviceDriver::selected(CommandKey key,SourceIdentity source) {
    next_selection_=checked_add(next_selection_,1);
    statistics_sink_->observe(StatReadSourceSelected{key,next_selection_,events_.now(),host_unit_bytes,std::move(source)});
}
void DeviceDriver::set_statistics_sink(IStatisticsSink& sink) {
    if(next_attempt_||statistics_sink_)throw std::logic_error("attach Device statistics once before handoff");
    writes_.set_statistics_sink(sink);
    statistics_sink_=&sink;
    reads_.source_selected_=[this](CommandKey key,SourceIdentity source){selected(key,std::move(source));};
    for(ChannelId ch=0;ch<channels_.size();++ch)
        channels_[ch]->window.set_release_observer([this,ch](const DispatchBatch& batch,ReadReleaseReason reason,Tick first,Tick due,Tick at) {
            StatReadWindowReleased event{ch,{},reason,first,due,at};
            for(auto command:batch) {
                const auto* t=find(ch,command);
                if(!t)throw std::logic_error("window member lost its transaction");
                event.members.push_back(t->id);
            }
            statistics_sink_->observe(event);
        });
}
namespace {
ExecutionConfiguration validated(ExecutionConfiguration c,const StaticDeviceDescription& d) { c.validate(d); return c; }
Tick after(Tick now,Tick delay) { return Tick{checked_add(now.value,delay.value)}; }
PhysicalNandAddress page_address(PhysicalBlockKey b) { return {b.channel,b.die,b.bank,b.block,0,0}; }
}
bool DeviceActivity::drained() const {
    return !(unsettled_transfers || ingress || in_flight_requests || outstanding || pending_dlus ||
        bank_operations || waiting_erases || window_reads || queued_reads || egress || in_flight_responses || feedback_events ||
        protected_cache_slots || filling_cache_slots || scheduled_driver_events || queued_wakeups);
}
DeviceDriver::DeviceDriver(StaticDeviceDescription d,ExecutionConfiguration c,EventQueue& e,
        std::unique_ptr<INandSchedulingPolicy> nand,std::unique_ptr<IUcieArbitrationPolicy> link,
        std::unique_ptr<IReadDispatchPolicy> dispatch)
    :description_(std::move(d)),config_(validated(std::move(c),description_)),events_(e),
     topology_(description_.geometry(),description_.topology()),layout_(description_.geometry()),
     zones_(description_),replacements_(description_.geometry()),media_(description_.geometry()),
     capacity_(description_,layout_,zones_,replacements_,media_,description_.capacity_policy()),signals_(events_),
     admission_(description_.geometry().host_channels,description_.configuration().mocs_selected,signals_),
     cache_(config_.bank_cache_pages_per_bank),
     egress_(description_.geometry().host_channels,config_.buffers.egress),
     writes_(description_,layout_,capacity_,media_,events_,admission_),
     reads_(description_,layout_,capacity_,media_,admission_,writes_,egress_),
     nand_policy_(std::move(nand)),link_policy_(std::move(link)),dispatch_policy_(std::move(dispatch)) {
    if(nand_policy_) config_.nand_scheduler="custom";
    else {
        if(config_.nand_scheduler=="fcfs") nand_policy_=std::make_unique<FcfsNandPolicy>();
        else if(config_.nand_scheduler=="read_priority") nand_policy_=std::make_unique<ReadPriorityNandPolicy>();
        else throw std::invalid_argument("execution.nand_scheduler: unsupported policy");
    }
    if(link_policy_) config_.ucie_scheduler="custom";
    else {
        if(config_.ucie_scheduler!="fifo") throw std::invalid_argument("execution.ucie_scheduler: unsupported policy");
        link_policy_=std::make_unique<FifoUciePolicy>();
    }
    if(dispatch_policy_) config_.read_dispatch.policy="custom";
    else {
        if(config_.read_dispatch.policy!="window") throw std::invalid_argument("execution.read_dispatch.policy: unsupported policy");
        dispatch_policy_=std::make_unique<WindowDispatchPolicy>(config_.read_dispatch.wait,config_.read_dispatch.threshold);
    }
    for(ChannelId ch=0;ch<description_.geometry().host_channels;++ch) {
        channels_.push_back(std::make_unique<Channel>(config_.buffers.ingress,*dispatch_policy_));
        watch_responses(ch);
    }
    writes_.set_cache_invalidator([this]{ cache_.invalidate_all(); });
    const auto response_ready=[this](ChannelId ch,CommandId cmd){mark_response_ready(ch,cmd);};
    reads_.response_ready_=response_ready;
    writes_.response_ready_=response_ready;
}
DeviceDriver::~DeviceDriver() {
    for(auto id:events_owned_) events_.cancel(id);
    for(auto& ch:channels_) if(ch->response_wait) signals_.cancel(*ch->response_wait);
    for(auto& item:transactions_) if(item.second.wait) signals_.cancel(*item.second.wait);
    // Cache leases in transaction records die before cache_. Canceled event closures
    // contain only IDs, never leases referring to a subsequently destroyed cache.
}
EventId DeviceDriver::schedule(Tick at,EventPhase phase,std::function<void()> f) {
    auto id=std::make_shared<EventId>();
    *id=events_.schedule_at(at,phase,[this,id,f=std::move(f)] {
        events_owned_.erase(*id); f();
    });
    events_owned_.insert(*id); return *id;
}
void DeviceDriver::emit(const char* action,ChannelId ch,std::uint64_t id,std::optional<PhysicalNandAddress> target) {
    if(trace_) trace_({action,events_.now(),ch,id,target});
}
WaitKey DeviceDriver::bank_wait(WaitReason reason,BankKey b) { return {reason,b.channel,b.die,b.bank,0}; }
void DeviceDriver::notify_cache(BankKey b) { signals_.notify(bank_wait(WaitReason::CacheSpace,b)); }
void DeviceDriver::notify_bank(BankKey b) { signals_.notify(bank_wait(WaitReason::Bank,b)); }
const BufferBudget& DeviceDriver::ingress(ChannelId ch) const { return channels_.at(ch)->rx; }
DeviceDriver::Transaction* DeviceDriver::find(ChannelId ch,CommandId id) {
    const auto it=identities_.find({ch,id}); return it==identities_.end()?nullptr:&transactions_.at(it->second);
}
std::vector<WaitObservation> DeviceDriver::channel_send_blockers(ChannelId ch) const {
    const auto& channel=*channels_.at(ch);
    const auto link=signals_.observe(WaitKey::channel_key(WaitReason::RequestLink,ch));
    // RX payload fit depends on the chosen transaction; do not turn a blocked
    // large write into a channel-wide barrier for reads or smaller writes.
    if(channel.request_busy)return {link};
    // A full entry budget stops every command, including reads without payload.
    if(!channel.rx.fits(0))
        return {signals_.observe(WaitKey::channel_key(WaitReason::IngressSpace,ch))};
    return {};
}
HandoffResult DeviceDriver::try_submit(const LocalTransaction& input,Receiver receiver,AcceptanceObserver acceptance) {
    const auto& cmd=input.command; const auto ch=cmd.address.channel;
    if(ch>=channels_.size() || !receiver) throw std::invalid_argument("bad channel/receiver");
    if(identities_.count({ch,cmd.id})) throw std::logic_error("duplicate unsettled command attempt");
    if((cmd.op!=Op::Read && cmd.op!=Op::Write) || (cmd.op==Op::Read && !input.data.empty()) ||
       (cmd.op==Op::Write && input.data.size()!=cmd.size_bytes/host_unit_bytes))
        throw std::invalid_argument("invalid transaction payload shape");
    if((cmd.op==Op::Read && cmd.size_bytes!=host_unit_bytes) ||
       (cmd.op==Op::Write && cmd.size_bytes!=host_unit_bytes && !(description_.capabilities().write_burst && cmd.size_bytes==dlu_bytes)))
        throw std::invalid_argument("unsupported transaction size");
    auto& channel=*channels_[ch]; std::vector<WaitKey> waits;
    const std::size_t payload=cmd.op==Op::Write?cmd.size_bytes:0;
    if(channel.request_busy) waits.push_back(WaitKey::channel_key(WaitReason::RequestLink,ch));
    if(!channel.rx.fits(payload)) waits.push_back(WaitKey::channel_key(WaitReason::IngressSpace,ch));
    if(!waits.empty()) return {HandoffDisposition::NotTaken,{},std::move(waits)};
    const TransferAttemptId id{checked_add(next_attempt_,1)};
    const auto service=checked_add(config_.ucie.overhead.request_control_bytes,payload);
    // There is no hidden unbounded request queue: source offers only when this lane
    // can start. Request-side arbitration of multiple source records belongs to Host.
    const std::vector<TransferCandidateView> offer{{id.value,id.value,cmd.op,service}};
    if(link_policy_->select(offer)!=id.value) throw std::logic_error("link policy selected a noncandidate");
    Transaction transaction{id,input,std::move(receiver),std::move(acceptance)};
    auto& stored=transactions_.emplace(id.value,std::move(transaction)).first->second;
    identities_.emplace(CommandKey{ch,cmd.id},id.value); // Handoff registered before ANY callback/event.
    channel.transactions.emplace(id.value,&stored);
    channel.rx.reserve(payload); channel.request_busy=true; ++channel.request_flights;
    next_attempt_=id.value; ++stats_.handoffs; ++stats_.request_transfers;
    const auto serialized=after(events_.now(),config_.ucie.serialization(service));
    schedule(serialized,EventPhase::Completion,[this,ch] {
        channels_[ch]->request_busy=false;
        signals_.notify(WaitKey::channel_key(WaitReason::RequestLink,ch));
    });
    schedule(after(serialized,config_.ucie.overhead.request_fixed_latency),EventPhase::Arrival,[this,ch,id] {
        auto& t=transactions_.at(id.value); t.stage=Stage::Ingress;
        channels_[ch]->ingress_ready.emplace(id.value,&t);
        --channels_[ch]->request_flights; // RX reservation becomes resident, unchanged accounting.
        if(statistics_sink_)statistics_sink_->observe(StatAttemptAdvanced{id,AttemptMilestone::RxArrival,events_.now()});
        emit("rx-arrival",ch,id.value); request_pump(ch);
    });
    if(statistics_sink_)statistics_sink_->observe(StatAttemptStarted{id,cmd,events_.now()});
    emit("handoff",ch,id.value);
    return {HandoffDisposition::Taken,id,{}};
}
void DeviceDriver::watch_responses(ChannelId ch) {
    const auto key=WaitKey::channel_key(WaitReason::ResponseReady,ch);
    channels_[ch]->response_wait=signals_.subscribe({signals_.observe(key)},[this,ch] {
        channels_[ch]->response_wait.reset(); watch_responses(ch); request_pump(ch);
    });
}
void DeviceDriver::mark_response_ready(ChannelId ch,CommandId cmd) {
    auto* transaction=find(ch,cmd);
    if(!transaction)throw std::logic_error("response without active transaction");
    auto& t=*transaction;
    t.response_ready=true;
    auto& channel=*channels_[ch];
    channel.responses_ready.emplace(t.id.value,&t);
    channel.egress_blocked_at.reset();
    // A sleeping candidate may complete independently via the read path.
    if(t.read && !t.cache_pending)channel.reads_to_check.emplace(t.id.value,&t);
}
void DeviceDriver::clear_read_candidate(Transaction& t) {
    if(t.read) {
        auto& channel=*channels_[t.input.command.address.channel];
        channel.read_candidates.erase(t.id.value);
        channel.reads_to_check.erase(t.id.value);
        t.read.reset();
    }
}
void DeviceDriver::request_pump(ChannelId ch) {
    auto& channel=*channels_[ch]; if(channel.pump) return;
    channel.pump=schedule(events_.now(),EventPhase::Arrival,[this,ch] {
        channels_[ch]->pump.reset(); pump(ch);
    });
}
void DeviceDriver::wait(Transaction& t,const std::vector<WaitKey>& keys) {
    if(t.wait) signals_.cancel(*t.wait);
    if(keys.empty()) throw std::logic_error("blocked transaction without a wake condition");
    std::vector<WaitObservation> observations;
    // Path checks and registration are one single-thread step. No callbacks run
    // between them; subscribe still compares revisions to guard later refactors.
    for(auto key:keys) observations.push_back(signals_.observe(key));
    const auto id=t.id.value;
    if(t.read)channels_[t.input.command.address.channel]->reads_to_check.erase(id);
    t.wait=signals_.subscribe(observations,[this,id] {
        auto it=transactions_.find(id); if(it==transactions_.end()) return;
        auto& tx=it->second;
        const auto ch=tx.input.command.address.channel;
        end_order_wait(tx);
        tx.wait.reset();
        if(tx.stage==Stage::Ingress)channels_[ch]->ingress_ready.emplace(id,&tx);
        if(tx.read && !tx.cache_pending)channels_[ch]->reads_to_check.emplace(id,&tx);
        request_pump(ch);
    });
}
bool DeviceDriver::admit(Transaction& t) {
    const auto& cmd=t.input.command; const auto ch=cmd.address.channel;
    // An unaccepted earlier member of an ordered read group must not be bypassed.
    if(cmd.op==Op::Read && cmd.read_group) {
        for(const auto& [identity,transaction]:channels_[ch]->transactions) {
            if(identity>=t.id.value) break;
            const auto& earlier=*transaction; const auto& e=earlier.input.command;
            if(e.address.channel==ch && e.op==Op::Read && e.read_group==cmd.read_group &&
               (earlier.stage==Stage::Link || earlier.stage==Stage::Ingress)) {
                wait(t,{WaitKey::order(ch,*cmd.read_group)}); return false;
            }
        }
    }
    ++stats_.ingress_attempts;
    if(cmd.op==Op::Write) {
        const auto result=writes_.submit(cmd,t.input.data);
        if(result.admission==SubmitResult::Backpressured) { wait(t,result.waits); return false; }
        if(!result.immediate_status) {
            const DluKey key{ch,LocalDlu{cmd.address.local.value/dlu_bytes}};
            channels_[ch]->programs.try_emplace(key,stats_.accepted+1);
            if(result.disposition==WriteDisposition::BeginBlock)
                for(const auto& erase:writes_.pending_erases())
                    if(erase.logical==layout_.logical_view(cmd.address).block)
                        channels_[ch]->erases.emplace(erase.id,stats_.accepted+1);
        }
    } else {
        const auto result=reads_.submit(cmd);
        if(result.admission==SubmitResult::Backpressured) { wait(t,result.waits); return false; }
        t.read=result.candidate;
        if(t.read) {
            channels_[ch]->read_candidates.emplace(t.id.value,&t);
            channels_[ch]->reads_to_check.emplace(t.id.value,&t);
            t.target=capacity_.inspect(cmd.address); // Nonbinding route hint, no physical lease.
        }
    }
    t.stage=Stage::Accepted;
    channels_[ch]->rx.release(cmd.op==Op::Write?cmd.size_bytes:0);
    t.input.data.clear(); t.input.data.shrink_to_fit(); // Assembly/Egress now owns accepted payload.
    t.accepted_sequence=++stats_.accepted; emit("accepted",ch,t.id.value);
    if(statistics_sink_)statistics_sink_->observe(StatAttemptAdvanced{t.id,AttemptMilestone::Accepted,events_.now()});
    if(t.acceptance) {
        const AcceptedNotice notice{t.id,ch,cmd.id,events_.now()};
        auto observer=std::move(t.acceptance);
        schedule(events_.now(),EventPhase::Arrival,[observer=std::move(observer),notice]{observer(notice);});
    }
    signals_.notify(WaitKey::channel_key(WaitReason::IngressSpace,ch));
    if(cmd.read_group) signals_.notify(WaitKey::order(ch,*cmd.read_group));
    if(cmd.op==Op::Read) {
        // Only real acceptance can close a Batch collection, including immediate
        // Pending forwarding/0xA and cache hits. Invalid read_hint has no Batch effect.
        if(trace_) emit("read-accepted",ch,t.id.value);
        if(read_order_out_)*read_order_out_<<"order-accepted "<<events_.now().value<<" "<<t.id.value<<" "<<t.accepted_sequence<<"\n";
        if(t.read) try_cache(t);
        const bool member=t.read.has_value() && !t.cache_pending;
        if(member && statistics_sink_)statistics_sink_->observe(StatReadWindowEntered{t.id,events_.now()});
        auto hint=cmd.read_hint;
        if(hint!=ReadHint::Regular && hint!=ReadHint::Batch) hint=ReadHint::Regular;
        release_batches(ch,channels_[ch]->window.accept(member?std::optional<CommandId>{cmd.id}:std::nullopt,hint,events_.now()));
        update_timer(ch);
    }
    return true;
}
void DeviceDriver::release_batches(ChannelId ch,const std::vector<DispatchBatch>& batches) {
    for(const auto& batch:batches) {
        ++stats_.window_batches;
        std::uint64_t round=0;
        if(config_.sense_order==SenseOrder::ReadyRound)
            round=last_sense_round_=checked_add(last_sense_round_,1);
        for(auto command:batch) {
            auto* t=find(ch,command);
            if(!t) continue;
            t->released=true;
            emit("window-release",ch,t->id.value);
            if(round && t->read) {
                const auto probe=reads_.probe(*t->read,false);
                if(probe.state==ProbeState::Ready && !cache_.contains(*probe.target))
                    t->sense_round=round;
            }
        }
    }
}
void DeviceDriver::update_timer(ChannelId ch) {
    auto& channel=*channels_[ch];
    if(channel.timer) { events_.cancel(*channel.timer); events_owned_.erase(*channel.timer); channel.timer.reset(); }
    const auto wake=channel.window.wakeup(); if(!wake) return;
    channel.timer=schedule(wake->at,EventPhase::Arrival,[this,ch,token=*wake] {
        auto& c=*channels_[ch]; c.timer.reset();
        const auto batch=c.window.flush_due(token,events_.now());
        if(batch) release_batches(ch,{*batch});
        update_timer(ch); request_pump(ch);
    });
}
void DeviceDriver::remove_window(Transaction& t) {
    const auto& cmd=t.input.command;
    if(channels_[cmd.address.channel]->window.remove(cmd.id)) {
        if(statistics_sink_)statistics_sink_->observe(StatReadWindowRemoved{t.id,events_.now()});
        update_timer(cmd.address.channel);
    }
}
bool DeviceDriver::try_cache(Transaction& t) {
    if(!t.read || t.cache_pending || t.wait) return false;
    const auto c=*t.read;
    const auto probe=reads_.probe_for_cache(c);
    if(probe.state==ProbeState::Stale) {
        remove_window(t); clear_read_candidate(t); notify_sense_order(t); return true;
    }
    if(probe.state==ProbeState::Blocked) { wait(t,probe.waits); return false; }
    if(probe.state!=ProbeState::Ready) return false;
    t.target=probe.target;
    auto result=cache_.pin(*probe.target); if(!result) return false;
    observe_served_page(t,*probe.target);
    t.cache_result=std::move(result); t.cache_pending=true;
    channels_[c.channel]->reads_to_check.erase(t.id.value);
    notify_sense_order(t);
    remove_window(t); ++stats_.cache_hits; emit("cache-hit",c.channel,t.id.value,probe.target);
    if(statistics_sink_)statistics_sink_->observe(StatReadServed{t.id,ReadServiceKind::Cache,{},events_.now()});
    const auto id=t.id.value;
    schedule(after(events_.now(),config_.media_timing.cache_access),EventPhase::Completion,[this,id,c] {
        auto& tx=transactions_.at(id);
        const auto fill=statistics_sink_ ? std::optional<CacheFill>(cache_.identity(tx.cache_result->id())) : std::nullopt;
        if(reads_.serve_cached(c,std::move(*tx.cache_result)) && fill)
            selected({c.channel,c.command},CacheSourceIdentity{*fill,tx.target->byte_offset});
        tx.cache_result.reset();
        tx.cache_pending=false; clear_read_candidate(tx); notify_sense_order(tx);
        notify_cache(bank_of(*tx.target)); request_pump(c.channel);
    });
    return true;
}
void DeviceDriver::pump(ChannelId ch) {
    RuntimeScope timing(signals_.runtime_profile(),RuntimeRegion::DevicePump);
    // Bounded active-command/Ingress directories only; never scan NAND or historical
    // mappings. Sleeping records are not retried unless their indexed condition fires.
    {
        RuntimeScope ingress(signals_.runtime_profile(),RuntimeRegion::DeviceIngress);
        auto& ready=channels_[ch]->ingress_ready;
        while(!ready.empty()) {
            auto& t=*ready.begin()->second;
            ready.erase(ready.begin());
            admit(t);
        }
    }
    {
        RuntimeScope candidates(signals_.runtime_profile(),RuntimeRegion::DeviceReadCandidates);
        auto& reads=channels_[ch]->reads_to_check;
        for(auto it=reads.begin();it!=reads.end();) {
            auto& t=*(it++)->second;
            // A path can independently settle an error while its candidate sleeps.
            if(t.response_ready) {
                remove_window(t); clear_read_candidate(t); notify_sense_order(t); if(t.wait) {end_order_wait(t);signals_.cancel(*t.wait);t.wait.reset();}
            } else try_cache(t);
        }
    }
    execute_media(ch);
    queue_responses(ch);
    start_response(ch);
}
void DeviceDriver::notify_sense_order(const Transaction& t) {
    if(t.target) signals_.notify(bank_wait(WaitReason::SenseOrder,bank_of(*t.target)));
}
const DeviceDriver::Transaction* DeviceDriver::prior_sense(const Transaction& t, BankKey bank) const {
    for (const auto& entry : channels_[bank.channel]->read_candidates) {
        const auto& older = *entry.second;
        if(!older.read || older.cache_pending) continue;
        if(config_.sense_order==SenseOrder::ReadyRound) {
            if(!older.sense_round || older.sense_round>=t.sense_round) continue;
        } else if(older.accepted_sequence>=t.accepted_sequence) continue;
        const auto p=reads_.probe(*older.read,false);
        if(p.state==ProbeState::Stale || p.state==ProbeState::Terminal) continue;
        const auto b=bank_of(capacity_.inspect(older.input.command.address));
        if(!(b<bank) && !(bank<b)) return &older;
    }
    return nullptr;
}
void DeviceDriver::observe_served_page(const Transaction& t,const PhysicalNandAddress& p) {
    if(read_order_out_)*read_order_out_<<"order-page "<<events_.now().value<<" "<<t.id.value<<" "
        <<p.channel<<" "<<p.die<<" "<<p.bank<<" "<<p.block<<" "<<p.page<<"\n";
}
void DeviceDriver::end_order_wait(Transaction& t) {
    if(!t.observed_order_wait)return;
    *read_order_out_<<"order-wait-end "<<events_.now().value<<" "<<t.id.value<<"\n";
    t.observed_order_wait=false;
}
void DeviceDriver::execute_media(ChannelId ch) {
    RuntimeScope timing(signals_.runtime_profile(),RuntimeRegion::DeviceMedia);
    // Rebuild the bounded READY set after each commit. Resource-blocked high priority
    // work is excluded, so another Bank can issue in this same Tick.
    struct Choice {
        MediaCandidateView view;
        std::optional<ReadCandidate> read;
        std::optional<ProgramCandidate> program;
        std::optional<CandidateId> erase;
        std::uint64_t transaction=0;
    };
    for(;;) {
        std::vector<Choice> choices;
        std::uint64_t newly_ready_round=0;
        for(const auto& entry:channels_[ch]->erases) {
            const auto candidate=writes_.erase_candidate(entry.first);
            if(!candidate) throw std::logic_error("stale erase directory");
            const auto& e=*candidate;
            if(writes_.probe_erase(e.id).state!=ProbeState::Ready || !runtime_.available(bank_of(e.physical))) continue;
            const auto sequence=entry.second;
            choices.push_back({{choices.size()+1,sequence,MediaOperationKind::Erase,page_address(e.physical)},{},{},e.id,0});
        }
        auto& programs=channels_[ch]->programs;
        for(auto it=programs.begin();it!=programs.end();) {
            const auto c=writes_.program_candidate(it->first);
            if(!c) {it=programs.erase(it);continue;}
            const auto p=writes_.probe_program(*c);
            const auto a=writes_.program_target(*c);
            if(p.state==ProbeState::Ready && a && runtime_.available(bank_of(*a)))
                choices.push_back({{choices.size()+1,it->second,MediaOperationKind::Program,*a},{},c,{},0});
            ++it;
        }
        auto& reads=channels_[ch]->reads_to_check;
        for(auto it=reads.begin();it!=reads.end();) {
            auto& t=*(it++)->second;
            if(!t.released || t.cache_pending || t.wait) continue;
            const auto p=reads_.probe(*t.read,false);
            if(p.state==ProbeState::Terminal) { reads_.resolve_terminal(*t.read); continue; }
            if(p.state==ProbeState::Blocked) { wait(t,p.waits); continue; }
            if(p.state!=ProbeState::Ready) continue;
            t.target=p.target; const auto bank=bank_of(*p.target);
            // Another sense in this loop may make a formerly missed page a hit at
            // completion. Cache is rechecked by the next notification-driven pump.
            if(cache_.contains(*p.target)) { try_cache(t); continue; }
            if(config_.sense_order==SenseOrder::ReadyRound && !t.sense_round) {
                // Released earlier with an unresolved dependency. All such misses first
                // found ready in this pass share a round, even when the Bank is busy.
                if(!newly_ready_round)
                    newly_ready_round=last_sense_round_=checked_add(last_sense_round_,1);
                t.sense_round=newly_ready_round;
            }
            if(const auto* older=prior_sense(t,bank)) {
                if(trace_) emit("prior-sense",ch,t.id.value,p.target);
                if(read_order_out_) {
                    const auto blocked=*p.target;
                    const auto before=capacity_.inspect(older->input.command.address);
                    *read_order_out_<<"order-wait-begin "<<events_.now().value<<" "<<t.id.value<<" "<<older->id.value;
                    for(const auto& page:{blocked,before})
                        *read_order_out_<<" "<<page.channel<<" "<<page.die<<" "<<page.bank<<" "<<page.block<<" "<<page.page;
                    *read_order_out_<<"\n";
                    t.observed_order_wait=true;
                }
                wait(t,{bank_wait(WaitReason::SenseOrder,bank)});
                continue;
            }
            if(!runtime_.available(bank)) { wait(t,{bank_wait(WaitReason::Bank,bank)});continue; }
            if(!cache_.can_fill(bank)) { ++stats_.cache_blocked;wait(t,{bank_wait(WaitReason::CacheSpace,bank)});continue; }
            choices.push_back({{choices.size()+1,t.accepted_sequence,MediaOperationKind::Read,*p.target},t.read,{},{},t.id.value});
        }
        if(choices.empty()) break;
        std::vector<MediaCandidateView> views; for(const auto& c:choices) views.push_back(c.view);
        const auto selected=nand_policy_->select(views);
        const auto it=std::find_if(choices.begin(),choices.end(),[&](const auto& c){return c.view.identity==selected;});
        if(it==choices.end()) throw std::logic_error("NAND policy selected a noncandidate");
        if(trace_ && it->read) {
            for(const auto& candidate:choices)
                if(candidate.read) emit("sense-candidate",ch,candidate.transaction,candidate.view.target);
            emit("sense-selected",ch,it->transaction,it->view.target);
        }
        const auto choice=*it; const auto bank=bank_of(choice.view.target);
        // Includes topology validation/routing even though the Core link is ideal.
        (void)topology_.core_channel(bank.die);
        const auto ticket=runtime_.acquire(bank,choice.view.kind,events_.now());
        if(choice.erase) {
            const auto operation=writes_.issue_erase(*choice.erase);
            if(!operation) {runtime_.release(bank,ticket);throw std::logic_error("erase readiness changed during commit");}
            channels_[ch]->erases.erase(*choice.erase); ++stats_.erases;
            if(statistics_sink_)statistics_sink_->observe(StatBankOperationStarted{ticket,MediaOperationKind::Erase,choice.view.target,events_.now()});
            emit("erase-issue",ch,ticket,choice.view.target);
            schedule(after(events_.now(),config_.media_timing.erase),EventPhase::Completion,[this,op=*operation,bank,ticket] {
                cache_.invalidate(op.physical); writes_.finish_erase(op.id);
                if(statistics_sink_)statistics_sink_->observe(StatBlockErased{
                    op.physical,media_.erase_count(op.physical),events_.now()});
                runtime_.release(bank,ticket);
                if(statistics_sink_)statistics_sink_->observe(StatBankOperationFinished{ticket,events_.now()});
                notify_bank(bank); notify_cache(bank);
                emit("erase-finish",bank.channel,ticket,page_address(op.physical)); request_pump(bank.channel);
            });
        } else if(choice.program) {
            const auto operation=writes_.issue_program(*choice.program);
            if(!operation) {runtime_.release(bank,ticket);throw std::logic_error("program readiness changed during commit");}
            if(statistics_sink_)statistics_sink_->observe(StatBankOperationStarted{ticket,MediaOperationKind::Program,operation->physical,events_.now()});
            if(statistics_sink_)statistics_sink_->observe(StatProgramTransition{
                operation->id,operation->dlu,operation->context,operation->physical,
                media_.erase_count(block_of(operation->physical)),events_.now(),std::nullopt});
            ++stats_.programs; emit("program-issue",ch,ticket,operation->physical);
            schedule(after(events_.now(),config_.media_timing.program),EventPhase::Completion,[this,op=*operation,bank,ticket] {
                const auto outcome=outcome_(op);
                // Actual media update invalidates tags, never protected response bytes.
                if(outcome==ProgramOutcome::Success) cache_.invalidate_page(op.physical);
                else cache_.invalidate(block_of(op.physical));
                writes_.finish_program(op.id,outcome);
                if(statistics_sink_)statistics_sink_->observe(StatProgramTransition{
                    op.id,op.dlu,op.context,op.physical,media_.erase_count(block_of(op.physical)),events_.now(),outcome});
                if(statistics_sink_ && outcome==ProgramOutcome::Success)
                    statistics_sink_->observe(StatPageProgrammed{op.dlu,op.physical,media_.erase_count(block_of(op.physical)),events_.now()});
                runtime_.release(bank,ticket);
                if(statistics_sink_)statistics_sink_->observe(StatBankOperationFinished{ticket,events_.now()});
                notify_bank(bank); notify_cache(bank);
                emit("program-finish",bank.channel,ticket,op.physical); request_pump(bank.channel);
            });
        } else {
            auto fill=cache_.begin_fill(choice.view.target,media_.read(choice.view.target));
            if(!fill) {runtime_.release(bank,ticket);throw std::logic_error("Cache readiness changed during commit");}
            auto result=cache_.pin_fill(*fill,choice.view.target.byte_offset);
            const auto operation=reads_.issue_reserved(*choice.read,std::move(result));
            if(!operation) {cache_.cancel_fill(*fill);runtime_.release(bank,ticket);continue;}
            if(statistics_sink_)
                this->selected({operation->channel,operation->command},NandSourceIdentity{operation->physical,
                    media_.erase_count(block_of(operation->physical)),operation->id,media_.read(operation->physical)!=nullptr,*fill});
            auto& tx=transactions_.at(choice.transaction); remove_window(tx); clear_read_candidate(tx); notify_sense_order(tx);
            if(statistics_sink_)statistics_sink_->observe(StatBankOperationStarted{ticket,MediaOperationKind::Read,operation->physical,events_.now()});
            observe_served_page(tx,operation->physical);
            if(statistics_sink_)statistics_sink_->observe(StatReadServed{tx.id,ReadServiceKind::Sense,ticket,events_.now()});
            ++stats_.senses; emit("sense-issue",ch,ticket,operation->physical);
            schedule(after(events_.now(),config_.media_timing.sense),EventPhase::Completion,[this,op=*operation,fill=*fill,bank,ticket] {
                cache_.finish_fill(fill); reads_.finish_read(op.id);
                runtime_.release(bank,ticket);
                if(statistics_sink_)statistics_sink_->observe(StatBankOperationFinished{ticket,events_.now()});
                notify_bank(bank); notify_cache(bank);
                emit("sense-finish",bank.channel,ticket,op.physical); request_pump(bank.channel);
            });
        }
    }
}
void DeviceDriver::queue_responses(ChannelId ch) {
    RuntimeScope timing(signals_.runtime_profile(),RuntimeRegion::DeviceResponseQueue);
    auto& channel=*channels_[ch];
    if(channel.responses_ready.empty()) return;
    const auto& budget=egress_.budget(ch);
    const auto used=[&budget]{return std::make_pair(budget.entries(),budget.bytes());};
    if(channel.egress_blocked_at==used()) return;
    channel.egress_blocked_at.reset();
    bool waiting_only_for_space=true;
    for(auto it=channel.responses_ready.begin();it!=channel.responses_ready.end();) {
        auto current=it++;
        auto& t=*current->second; const auto& cmd=t.input.command;
        if(t.stage!=Stage::Accepted || t.cache_pending) {waiting_only_for_space=false;continue;}
        if(cmd.op==Op::Read) {
            const auto response=reads_.response(ch,cmd.id);
            if(!response) {waiting_only_for_space=false;continue;}
            if(response->data) {
                auto slot=reads_.result_in(ch,cmd.id,egress_);
                if(!slot) {
                    slot=egress_.reserve(ch); if(!slot) continue; // Cache retains the result.
                    reads_.transfer_result(ch,cmd.id,ReadResultLease(egress_,*slot));
                    if(t.target) notify_cache(bank_of(*t.target));
                }
                t.egress=slot; t.egress_in_path=true;
            } else {
                t.egress=egress_.reserve_metadata(ch); if(!t.egress) continue;
            }
        } else {
            if(!writes_.response(ch,cmd.id)) {waiting_only_for_space=false;continue;}
            t.egress=egress_.reserve_metadata(ch); if(!t.egress) continue;
        }
        if(t.wait) {end_order_wait(t);signals_.cancel(*t.wait);t.wait.reset();}
        remove_window(t); clear_read_candidate(t); t.stage=Stage::Egress;
        channel.responses_ready.erase(current);
        if(config_.ucie_scheduler=="fifo")
            channel.egress_fifo.emplace(t.accepted_sequence,t.id.value);
        else
            channel.egress_custom.emplace(t.id.value,&t);
        emit("egress-ready",ch,t.id.value);
    }
    // Responses that own an Egress slot already have been moved above, even
    // when the buffer was full. The remaining reservations need a budget change.
    if(waiting_only_for_space && !channel.responses_ready.empty())
        channel.egress_blocked_at=used();
}
void DeviceDriver::start_response(ChannelId ch) {
    RuntimeScope timing(signals_.runtime_profile(),RuntimeRegion::DeviceResponseLink);
    auto& channel=*channels_[ch]; if(channel.response_busy) return;
    const auto candidate=[this,ch](const Transaction& t) -> TransferCandidateView {
        const auto& cmd=t.input.command;
        const auto payload=cmd.op==Op::Read && reads_.response(ch,cmd.id)->data?host_unit_bytes:0;
        return {t.id.value,t.accepted_sequence,cmd.op,checked_add(config_.ucie.overhead.response_control_bytes,payload)};
    };
    TransferCandidateView chosen{};
    if(config_.ucie_scheduler=="fifo") {
        if(channel.egress_fifo.empty()) return;
        const auto id=channel.egress_fifo.top().second;
        chosen=candidate(transactions_.at(id));
        channel.egress_fifo.pop();
    } else {
        std::vector<TransferCandidateView> candidates;
        for(const auto& entry:channel.egress_custom)
            if(entry.second->stage==Stage::Egress) candidates.push_back(candidate(*entry.second));
        if(candidates.empty()) return;
        const auto id=link_policy_->select(candidates);
        const auto selected=std::find_if(candidates.begin(),candidates.end(),[&](const auto& c){return c.identity==id;});
        if(selected==candidates.end()) throw std::logic_error("link policy selected a noncandidate");
        chosen=*selected;
        channel.egress_custom.erase(id);
    }
    const auto id=chosen.identity;
    auto& t=transactions_.at(id);
    if(t.stage!=Stage::Egress) throw std::logic_error("response selected outside Egress");
    t.stage=Stage::ResponseLink;
    channel.response_busy=true; ++channel.response_flights;
    const auto serialized=after(events_.now(),config_.ucie.serialization(chosen.service_bytes));
    schedule(serialized,EventPhase::Completion,[this,ch] { channels_[ch]->response_busy=false; request_pump(ch); });
    schedule(after(serialized,config_.ucie.overhead.response_fixed_latency),EventPhase::Completion,[this,id]{deliver(id);});
    emit("response-issue",ch,id);
}
void DeviceDriver::deliver(std::uint64_t id) {
    auto& t=transactions_.at(id); const auto& cmd=t.input.command; const auto ch=cmd.address.channel;
    if(t.stage!=Stage::ResponseLink) throw std::logic_error("duplicate response delivery");
    if(cmd.op==Op::Read) {
        t.delivered=*reads_.response(ch,cmd.id); reads_.response_delivered(ch,cmd.id);
    } else {
        t.delivered=*writes_.response(ch,cmd.id); writes_.response_delivered(ch,cmd.id);
    }
    if(!t.egress_in_path) {
        egress_.release(*t.egress);
        signals_.notify(WaitKey::channel_key(WaitReason::ResultSpace,egress_.space_channel(ch)));
    }
    t.egress.reset(); t.stage=Stage::Feedback;
    auto& channel=*channels_[ch]; --channel.response_flights; ++channel.feedback;
    ++stats_.delivered; emit("delivered",ch,id);
    if(statistics_sink_)std::visit([&](const auto& response) {
        statistics_sink_->observe(StatAttemptDelivered{t.id,events_.now(),cmd.op,static_cast<std::uint8_t>(response.status)});
    },*t.delivered);
    if(t.target) notify_cache(bank_of(*t.target));
    // Cleanup first; feedback is a subsequent normal event, never a recursive call.
    const auto delivery_time=events_.now();
    schedule(delivery_time,EventPhase::Arrival,[this,id,ch,delivery_time] {
        auto& tx=transactions_.at(id); const auto command=tx.input.command.id;
        DeliveredResponse response{tx.id,std::move(*tx.delivered),delivery_time};
        auto receiver=std::move(tx.receiver);
        identities_.erase({ch,command}); channels_[ch]->transactions.erase(id);
        transactions_.erase(id); --channels_[ch]->feedback;
        receiver(response); // Host owns delivered symbolic bytes from this boundary.
    });
    request_pump(ch);
}
DeviceActivity DeviceDriver::activity() const {
    DeviceActivity a;
    a.unsettled_transfers=transactions_.size(); a.outstanding=admission_.total_outstanding();
    a.protected_cache_slots=cache_.protected_slots(); a.filling_cache_slots=cache_.filling_slots();
    a.scheduled_driver_events=events_owned_.size(); a.queued_wakeups=signals_.queued_wakeups();
    a.bank_operations=runtime_.active(); a.waiting_erases=writes_.waiting_erases(); a.queued_reads=reads_.waiting();
    for(ChannelId ch=0;ch<channels_.size();++ch) {
        const auto& c=*channels_[ch];
        a.ingress+=c.rx.entries(); a.in_flight_requests+=c.request_flights;
        a.pending_dlus+=writes_.pending(ch); a.window_reads+=c.window.size();
        a.egress+=egress_.budget(ch).entries(); a.in_flight_responses+=c.response_flights; a.feedback_events+=c.feedback;
    }
    return a; // Persistent cache/media/mapping state is deliberately excluded.
}
void DeviceDriver::declare_discardable(ChannelId ch,std::uint64_t z) { capacity_.declare_discardable(ch,z); }
bool DeviceDriver::quiesce_pair(ChannelId ch,std::uint64_t a,std::uint64_t b) { return capacity_.quiesce_pair(ch,a,b); }
void DeviceDriver::cancel_quiesce(ChannelId ch,std::uint64_t a,std::uint64_t b) { capacity_.cancel_quiesce(ch,a,b); request_pump(ch); }
RemapResult DeviceDriver::commit_swap(ChannelId ch,std::uint64_t a,std::uint64_t b) {
    const auto result=capacity_.commit_swap(ch,a,b,[this]{cache_.invalidate_all();});
    if(result==RemapResult::Applied) { request_pump(ch); emit("zone-swap",ch,0); }
    return result;
}
} // namespace hbf_eventlab

