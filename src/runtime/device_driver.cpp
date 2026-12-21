#include "hbf_eventlab/runtime/device_driver.hpp"
#include <algorithm>

namespace hbf_eventlab {
void DeviceDriver::set_statistics_sink(IStatisticsSink& sink) {
    if(next_attempt_||statistics_sink_)throw std::logic_error("attach Device statistics once before handoff");
    writes_.set_statistics_sink(sink);
    statistics_sink_=&sink;
    for(ChannelId ch=0;ch<channels_.size();++ch)
        channels_[ch]->window.set_release_observer([this,ch](const DispatchBatch& batch,ReadReleaseReason reason,Tick first,Tick due,Tick at) {
            StatReadWindowReleased event{ch,{},reason,first,due,at};
            for(auto command:batch) {
                const auto* t=find(ch,command);
                if(!t)throw std::logic_error("window member lost its transaction");
                event.members.push_back(t->id);
            }
            auto& state=*channels_[ch];
            state.previous_due.reset();
            state.previous_edge.reset();
            if(reason==ReadReleaseReason::Timer && config_.clock.enabled()) {
                state.previous_due=due;
                state.previous_edge=at;
                const auto phase=channels_[ch]->grid.phase;
                statistics_sink_->observe(StatClockBoundary{ch,ClockStage::Timer,due,at,phase,batch.size()});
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
    return !(pending_program_data || sram_pending || sram_busy || sram_tail || retry_reads || command_serializing || command_propagating || command_slot_waiters || unsettled_transfers || ingress || in_flight_requests || outstanding || pending_dlus ||
        bank_operations || waiting_erases || window_reads || queued_reads || egress || in_flight_responses || feedback_events ||
        ecc_reserved || ecc_occupied || ecc_waiting || ecc_decoding || queued_transfers || serializing || propagating || active_fills || pending_fills || raw_reserved || raw_occupied || protected_cache_slots || filling_cache_slots || scheduled_driver_events || queued_wakeups);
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
    load_ecc_script();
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
    if(dispatch_policy_ && (config_.clock.enabled() || config_.clock.timer_resolution.value!=1))
        throw std::invalid_argument("clocked timer requires the built-in window policy");
    if(dispatch_policy_) config_.read_dispatch.policy="custom";
    else {
        if(config_.read_dispatch.policy!="window") throw std::invalid_argument("execution.read_dispatch.policy: unsupported policy");
        dispatch_policy_=std::make_unique<WindowDispatchPolicy>(config_.clock.timer_wait(config_.read_dispatch.wait),config_.read_dispatch.threshold);
    }
    for(ChannelId ch=0;ch<description_.geometry().host_channels;++ch) {
        channels_.push_back(std::make_unique<Channel>(config_.buffers.ingress,*dispatch_policy_));
        auto& channel=*channels_.back();
        channel.grid=config_.clock.domain(ch);
        if(config_.clock.enabled())
            channel.window.set_timer_grid(config_.clock.align_timer?channel.grid:ClockDomain{});
        watch_responses(ch);
    }
    writes_.set_cache_invalidator([this]{
        clear_protections(ReadStage::ProtectionInvalidate);
        cache_.invalidate_all();
    });
    const auto response_ready=[this](ChannelId ch,CommandId cmd){mark_response_ready(ch,cmd);};
    reads_.response_ready_=response_ready;
    writes_.response_ready_=response_ready;
}
DeviceDriver::~DeviceDriver() {
    for(auto& bank:fills_) for(auto& entry:bank.second)
        if(entry.second.wait) signals_.cancel(*entry.second.wait);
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
void DeviceDriver::notify_cache(BankKey b) {
    signals_.notify(bank_wait(WaitReason::CacheSpace,b));
    if(retry_reads_.count(b)) request_pump(b.channel);
}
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
    if(cmd.op==Op::Write && cmd.retry_stage) throw std::invalid_argument("read retry stage on write");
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
void DeviceDriver::wake_edge(ChannelId ch,Tick edge,bool ingress,std::size_t count) {
    auto& c=*channels_[ch];
    auto& recorded=ingress?c.sampled_ingress:c.sampled_nand;
    if(recorded) return;
    recorded=true;
    if(statistics_sink_) statistics_sink_->observe(StatClockBoundary{ch,
        ingress?ClockStage::Acceptance:ClockStage::Nand,events_.now(),edge,c.grid.phase,count});
    if(c.edge) return;
    c.edge=schedule(edge,EventPhase::Arrival,[this,ch] {
        auto& channel=*channels_[ch];
        channel.edge.reset();
        channel.sampled_ingress=channel.sampled_nand=false;
        request_pump(ch); // re-probe, never hold a speculative slot, credit or wire
    });
}
void DeviceDriver::request_pump(ChannelId ch) {
    auto& channel=*channels_[ch]; if(channel.pump) return;
    channel.pump=schedule(events_.now(),config_.clock.enabled()?EventPhase::Sample:EventPhase::Arrival,[this,ch] {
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
        // A retry cannot return credit to the channel until it is admitted.
        // Do not leave all available credits held by protected followers.
        if(cmd.retry_stage && !protections_.empty() && !admission_.has_credit(ch))
            clear_protections(ReadStage::ProtectionCredit,ch);
        const auto result=reads_.submit(cmd);
        if(result.admission==SubmitResult::Backpressured) { wait(t,result.waits); return false; }
        t.retry_stage=cmd.retry_stage;
        t.read=result.candidate;
        if(t.read) {
            channels_[ch]->read_candidates.emplace(t.id.value,&t);
            channels_[ch]->reads_to_check.emplace(t.id.value,&t);
            t.target=capacity_.inspect(cmd.address); // Nonbinding route hint, no physical lease.
            // A retry may be stuck outside RX behind ordinary reads. Break the
            // cycle as soon as every credit belongs to a protected follower.
            const auto& active=channels_[ch]->read_candidates;
            if(!protections_.empty() && active.size()==admission_.limit() &&
               std::all_of(active.begin(),active.end(),[this](const auto& entry) {
                   const auto& candidate=*entry.second;
                   return !candidate.cache_pending && candidate.target &&
                          protected_miss(candidate,*candidate.target);
               }))
                clear_protections(ReadStage::ProtectionCredit,ch);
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
        if(member && statistics_sink_) {
            StatReadWindowEntered entry{t.id,events_.now()};
            auto& state=*channels_[ch];
            if(config_.clock.enabled() && config_.read_dispatch.wait.value) {
                // Include the first miss after a timer to expose just-late reads.
                entry.previous_timer=!state.window.size() && state.previous_due.has_value();
                entry.nominal_due=entry.previous_timer?state.previous_due:state.window.nominal_due();
                entry.sample_edge=entry.previous_timer?state.previous_edge:state.window.next_wakeup();
                state.previous_due.reset();
                state.previous_edge.reset();
            }
            statistics_sink_->observe(entry);
        }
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
    const auto phase=config_.clock.enabled() && config_.clock.same_edge=="arrival_first"
        ?EventPhase::Release:EventPhase::Arrival;
    channel.timer=schedule(wake->at,phase,[this,ch,token=*wake] {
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
    bool reserved=false;
    auto result=cache_.pin(*probe.target,&reserved); if(!result) return false;
    if(reserved) {
        ++stats_.reserved_hits;
        emit("reserved-hit",c.channel,t.id.value,probe.target);
    }
    observe_served_page(t,*probe.target);
    t.cache_result=std::move(result); t.cache_pending=true;
    channels_[c.channel]->reads_to_check.erase(t.id.value);
    notify_sense_order(t);
    remove_window(t); ++stats_.cache_hits; emit("cache-hit",c.channel,t.id.value,probe.target);
    if(statistics_sink_)statistics_sink_->observe(StatReadServed{t.id,ReadServiceKind::Cache,{},events_.now()});
    const auto id=t.id.value;
    if(config_.sram.enabled())enqueue_sram({*t.target,id,0,events_.now(),false,{}});
    else schedule(after(events_.now(),config_.media_timing.cache_access),EventPhase::Completion,
                  [this,id]{finish_hit(id);});
    return true;
}
void DeviceDriver::finish_hit(std::uint64_t id) {
    auto& tx=transactions_.at(id);
    const auto c=tx.read.value();
    reads_.serve_cached(c,std::move(*tx.cache_result)); tx.cache_result.reset();
    tx.cache_pending=false; clear_read_candidate(tx); notify_sense_order(tx);
    notify_cache(bank_of(*tx.target)); request_pump(c.channel);
}
void DeviceDriver::pump(ChannelId ch) {
    RuntimeScope timing(signals_.runtime_profile(),RuntimeRegion::DevicePump);
    // Bounded active-command/Ingress directories only; never scan NAND or historical
    // mappings. Sleeping records are not retried unless their indexed condition fires.
    {
        RuntimeScope ingress(signals_.runtime_profile(),RuntimeRegion::DeviceIngress);
        auto& ready=channels_[ch]->ingress_ready;
        const auto edge=!ready.empty() && config_.clock.enabled() && config_.clock.align_acceptance
            ?channels_[ch]->grid.at_or_after(events_.now()):events_.now();
        if(events_.now()<edge)
            wake_edge(ch,edge,true,ready.size());
        else while(!ready.empty()) {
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
    // Let an arrival-first expiry join this edge's arbitration. Its callback
    // requests a fresh pump, even when this edge sees no additional input.
    const auto& channel=*channels_[ch];
    if(!config_.clock.enabled() || !channel.timer || channel.window.next_wakeup()!=events_.now())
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
        const auto physical=capacity_.inspect(older.input.command.address);
        if(protected_miss(older,physical)) continue;
        const auto b=bank_of(physical);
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
            if(writes_.probe_erase(e.id).state!=ProbeState::Ready || !runtime_.available(bank_of(e.physical)) ||
               (fills_.count(bank_of(e.physical)) || retry_reads_.count(bank_of(e.physical)))) continue;
            const auto sequence=entry.second;
            choices.push_back({{choices.size()+1,sequence,MediaOperationKind::Erase,page_address(e.physical)},{},{},e.id,0});
        }
        auto& programs=channels_[ch]->programs;
        for(auto it=programs.begin();it!=programs.end();) {
            const auto c=writes_.program_candidate(it->first);
            if(!c) {it=programs.erase(it);continue;}
            const auto p=writes_.probe_program(*c);
            const auto a=writes_.program_target(*c);
            if(p.state==ProbeState::Ready && a && runtime_.available(bank_of(*a)) && !fills_.count(bank_of(*a)) && !retry_reads_.count(bank_of(*a)))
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
            if(protected_miss(t,*p.target)) { park_miss(t,*p.target); continue; }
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
            // A retry retains the issued read and its lease. No second admission
            // or window release. Keep later misses behind it on this Bank.
            if(retry_reads_.count(bank)) {
                wait(t,{bank_wait(WaitReason::CacheSpace,bank)});
                continue;
            }
            if(read_resource_blocked(t,*p.target)) continue;
            choices.push_back({{choices.size()+1,t.accepted_sequence,MediaOperationKind::Read,*p.target},t.read,{},{},t.id.value});
        }
        for(const auto& entry:retry_reads_) {
            const auto bank=entry.first;
            if(bank.channel!=ch || !runtime_.available(bank) ||
               (config_.raw_pages_per_bank && raw_count(bank)>=config_.raw_pages_per_bank) ||
               (!config_.late_slot() && !cache_.can_fill(bank))) continue;
            // Among retained reads, prefer the earliest accepted eligible one.
            const Transaction* winner=nullptr;
            for(const auto& retry:entry.second) {
                if(events_.now()<retry.second.eligible) continue;
                const auto& tx=transactions_.at(retry.first);
                if(!winner || tx.accepted_sequence<winner->accepted_sequence) winner=&tx;
            }
            if(winner) choices.push_back({{choices.size()+1,winner->accepted_sequence,MediaOperationKind::Read,
                *winner->target},{},{},{},winner->id.value});
        }
        // Off-edge probes still resolve hits and register dependencies. Do not
        // offer commands to a shared wire until issue is legal. Data may flow.
        if(!choices.empty() && config_.clock.enabled() && config_.clock.align_nand_issue) {
            const auto edge=channels_[ch]->grid.at_or_after(events_.now());
            if(events_.now()<edge) {
                wake_edge(ch,edge,false,choices.size());
                choices.clear();
            }
        }
        auto& ready=channels_[ch]->command_ready;
        if(config_.core_command_link.mode==CoreLinkMode::SharedLink) {
            // Probe all dependencies and hits first. A blocked link must not suppress
            // ready-round assignment or hide work on an unrelated link.
            decltype(Channel::command_ready) current;
            auto& stamps=channels_[ch]->stamps;
            Stamps next;
            for(const auto& c:choices) {
                const auto id=std::make_pair(c.view.kind,c.view.sequence);
                const auto prev=ready.find(id);
                current.emplace(id,prev==ready.end()?events_.now():prev->second);
                if(config_.track_commands() && command_occupancy(c.view.kind).value) {
                    const auto key=command_key(c.view);
                    const auto old=stamps.find(id);
                    next.emplace(id,old==stamps.end()?CommandStamp{key,wire_clock(key)}:old->second);
                }
            }
            ready.swap(current);
            if(config_.track_commands()) {
                arbitrate_data(ch,next);
                stamps.swap(next);
            }
            choices.erase(std::remove_if(choices.begin(),choices.end(),[&](const Choice& c) {
                if(!command_occupancy(c.view.kind).value) return false;
                const auto key=command_key(c.view);
                return command_blocked(key);
            }),choices.end());
            for(std::size_t i=0;i<choices.size();++i) choices[i].view.identity=i+1;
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
        // Includes topology validation/routing before any Bank acquires the operation.
        (void)topology_.core_channel(bank.die);
        const auto ticket=runtime_.acquire(bank,choice.view.kind,events_.now());
        const auto eligible=ready.empty()?events_.now():ready.at({choice.view.kind,choice.view.sequence});
        if(choice.erase) {
            const auto operation=writes_.issue_erase(*choice.erase);
            if(!operation) {runtime_.release(bank,ticket);throw std::logic_error("erase readiness changed during commit");}
            channels_[ch]->erases.erase(*choice.erase);
            send_command(choice.view,ticket,eligible,[this,ch,bank,ticket,operation,target=choice.view.target] {
                if(statistics_sink_)statistics_sink_->observe(StatBankOperationStarted{ticket,MediaOperationKind::Erase,target,events_.now()});
                ++stats_.erases; emit("erase-issue",ch,ticket,target);
                schedule(after(events_.now(),config_.media_timing.erase),EventPhase::Completion,[this,op=*operation,bank,ticket] {
                    clear_protections(ReadStage::ProtectionInvalidate,bank.channel,op.physical);
                    cache_.invalidate(op.physical); writes_.finish_erase(op.id);
                    runtime_.release(bank,ticket);
                    if(statistics_sink_)statistics_sink_->observe(StatBankOperationFinished{ticket,events_.now()});
                    notify_bank(bank); notify_cache(bank);
                    emit("erase-finish",bank.channel,ticket,page_address(op.physical)); request_pump(bank.channel);
                });
            });
        } else if(choice.program) {
            const auto operation=writes_.reserve_program(*choice.program);
            if(!operation) {runtime_.release(bank,ticket);throw std::logic_error("program readiness changed during commit");}
            send_command(choice.view,ticket,eligible,[this,ticket,operation] {
                program_data_ready(ticket,*operation);
            });
        } else {
            if(choice.read) {
                const auto operation=start_read(*choice.read,bank,ticket);
                if(!operation) {runtime_.release(bank,ticket);continue;}
                auto& tx=transactions_.at(choice.transaction);
                // The actual fill now owns duplicate suppression until fill or failure.
                if(!protections_.empty()) {
                    const auto key=page_key(operation->physical);
                    const auto g=protections_.find(key);
                    if(g!=protections_.end()) {
                        const bool match=tx.retry_stage==g->second.expected &&
                            operation->physical.byte_offset==g->second.page.byte_offset;
                        close_protection(key,match?ReadStage::ProtectionHandoff:ReadStage::ProtectionBypass,tx.id);
                    }
                }
                remove_window(tx); clear_read_candidate(tx); notify_sense_order(tx);
            } else {
                auto& retries=retry_reads_.at(bank);
                queue_fill(retries.at(choice.transaction).operation,bank,ticket);
                retries.erase(choice.transaction);
                if(retries.empty()) retry_reads_.erase(bank);
                notify_cache(bank);
            }
            send_command(choice.view,ticket,eligible,[this,bank,ticket,id=choice.transaction] {
                start_sense(bank,ticket,id);
            });
        }
    }
}
void DeviceDriver::program_media_start(std::uint64_t ticket,ProgramOperation operation) {
    const auto bank=bank_of(operation.physical);
    const auto ch=bank.channel;
    writes_.start_program(operation.id);
    if(statistics_sink_)statistics_sink_->observe(StatBankOperationStarted{ticket,MediaOperationKind::Program,operation.physical,events_.now()});
    ++stats_.programs; emit("program-issue",ch,ticket,operation.physical);
    schedule(after(events_.now(),config_.media_timing.program),EventPhase::Completion,[this,op=operation,bank,ticket] {
        const auto outcome=outcome_(op);
        clear_protections(ReadStage::ProtectionInvalidate,bank.channel,block_of(op.physical));
        // Actual media update invalidates tags, never protected response bytes.
        if(outcome==ProgramOutcome::Success) cache_.invalidate_page(op.physical);
        else cache_.invalidate(block_of(op.physical));
        writes_.finish_program(op.id,outcome);
        // Only a full successful physical rewrite after observation heals
        // the scripted block. Initial preload and partial rewrites do not.
        if(config_.ecc_fault.refresh_effect=="until_refresh") {
            const auto k=block_of(op.physical);
            if(outcome!=ProgramOutcome::Success)fault_rewriting_.erase(k);
            else {
                if(!op.physical.page && fault_seen_.count(k))fault_rewriting_.insert(k);
                if(op.physical.page+1==description_.geometry().pages_per_block && fault_rewriting_.erase(k)) {
                    fault_seen_.erase(k);
                    auto p=op.physical;
                    for(p.page=0;p.page<description_.geometry().pages_per_block;++p.page)
                        for(unsigned stage=0;stage<=7;++stage)fault_script_.erase({page_key(p),stage});
                }
            }
        }
        runtime_.release(bank,ticket);
        if(statistics_sink_)statistics_sink_->observe(StatBankOperationFinished{ticket,events_.now()});
        notify_bank(bank); notify_cache(bank);
        emit("program-finish",bank.channel,ticket,op.physical); request_pump(bank.channel);
    });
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
        statistics_sink_->observe(StatAttemptDelivered{t.id,events_.now(),cmd.op,static_cast<std::uint8_t>(response.status),response.additional_info});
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
    a.command_serializing=command_busy_.size();
    a.command_propagating=command_propagating_;
    a.command_slot_waiters=command_slot_waiters_;
    a.propagating=propagating_;
    a.pending_program_data=pending_program_data_.size();
    for(const auto& entry:stats_.ecc_buffers) {
        a.ecc_reserved+=entry.second.reserved;
        a.ecc_occupied+=entry.second.occupied;
    }
    for(const auto& e:retry_reads_) a.retry_reads+=e.second.size();
    a.sram_pending=sram_pending_; a.sram_busy=sram_busy_; a.sram_tail=sram_tail_;
    a.ecc_waiting=ecc_waiting_;
    a.ecc_decoding=ecc_decoding_;
    a.active_fills=active_fills_;
    for(const auto& entry:core_links_) {
        a.queued_transfers+=entry.second.pending();
        a.serializing+=entry.second.busy;
    }
    for(const auto& bank:fills_) {
        a.pending_fills+=bank.second.size();
        if(config_.raw_pages_per_bank) {
            for(const auto& e:bank.second) if(e.second.raw_held) {
                ++a.raw_reserved;
                a.raw_occupied+=e.second.sensed;
            }
        }
    }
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
    const auto result=capacity_.commit_swap(ch,a,b,[this]{
        clear_protections(ReadStage::ProtectionInvalidate);
        cache_.invalidate_all();
        for(auto& bank:fills_) for(auto& entry:bank.second) entry.second.invalidated=true;
    });
    if(result==RemapResult::Applied) { request_pump(ch); emit("zone-swap",ch,0); }
    return result;
}
} // namespace hbf_eventlab

