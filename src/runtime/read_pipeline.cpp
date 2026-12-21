#include "hbf_eventlab/runtime/device_driver.hpp"
#include <algorithm>

namespace hbf_eventlab {
// Deterministic page-local stream independent of ECC, command IDs and queue order.
Tick DeviceDriver::sample_sense(PhysicalNandAddress p,std::uint64_t& ordinal) {
    const auto& v=config_.media_variation;
    const auto center=config_.media_timing.sense.value, half=v.sense_half_range.value;
    ordinal=0;
    if(!half) return Tick{center};
    if(v.sense_scope=="per_operation") {
        auto& count=sense_ordinals_[page_key(p)];
        ordinal=count=checked_add(count,1);
    }
    // SplitMix64 finalizer. All unsigned wrap below is intentional.
    const auto scramble=[](std::uint64_t x) {
        x=(x^(x>>30))*0xbf58476d1ce4e5b9ULL;
        x=(x^(x>>27))*0x94d049bb133111ebULL;
        return x^(x>>31);
    };
    constexpr std::uint64_t step=0x9e3779b97f4a7c15ULL;
    std::uint64_t state=scramble(v.seed^0x53454e53455f3544ULL);
    const auto mix=[&](std::uint64_t key){state=scramble(state+step+key);};
    mix(p.channel);mix(p.die);mix(p.bank);mix(p.block);mix(p.page);mix(ordinal);
    // Positive lower and representable upper bounds guarantee a nonzero width.
    const auto width=2*half+1;
    const auto reject=(std::uint64_t{0}-width)%width;
    for(;;) {
        state+=step;
        const auto x=scramble(state);
        if(x>=reject) return Tick{center-half+x%width};
    }
}

std::size_t DeviceDriver::raw_count(BankKey bank) const {
    const auto it=fills_.find(bank);
    if(it==fills_.end()) return 0;
    if(!config_.buffered_ecc()) return it->second.size();
    return std::count_if(it->second.begin(),it->second.end(),[](const auto& item){return item.second.raw_held;});
}

bool DeviceDriver::read_resource_blocked(Transaction& t,PhysicalNandAddress target) {
    const auto bank=bank_of(target);
    // With early handoff a previous fill can complete while another sense owns
    // the Bank. A duplicate miss must wake on that fill, not the later sense.
    if(config_.bank_release!=BankRelease::FillComplete) {
        const auto it=fills_.find(bank);
        if(it!=fills_.end()) {
            for(const auto& entry:it->second) {
                const auto& p=entry.second.operation.physical;
                if(p.block==target.block && p.page==target.page) {
                    wait(t,{bank_wait(WaitReason::CacheSpace,bank)});
                    return true;
                }
            }
        }
    }
    if(!runtime_.available(bank)) {
        wait(t,{bank_wait(WaitReason::Bank,bank)});
        return true;
    }
    if(config_.raw_pages_per_bank && raw_count(bank)>=config_.raw_pages_per_bank) {
        ++stats_.raw_full_checks;
        wait(t,{bank_wait(WaitReason::CacheSpace,bank)});
        return true;
    }
    if(!config_.late_slot() && !cache_.can_fill(bank)) {
        ++stats_.cache_blocked;
        wait(t,{bank_wait(WaitReason::CacheSpace,bank)});
        return true;
    }
    return false;
}

std::optional<ReadOperation> DeviceDriver::start_read(ReadCandidate candidate,BankKey bank,std::uint64_t ticket) {
    // Admission, physical resolution and ownership commit are one event.
    const auto op=reads_.issue_deferred(candidate);
    if(!op) return {};
    queue_fill(*op,bank,ticket);
    return op;
}
void DeviceDriver::queue_fill(ReadOperation op,BankKey bank,std::uint64_t ticket) {
    auto& queue=fills_[bank];
    const bool raw=config_.raw_pages_per_bank!=0;
    const auto used=raw?raw_count(bank):0;
    if((raw && used>=config_.raw_pages_per_bank) ||
       (!raw && config_.bank_release==BankRelease::FillComplete && !queue.empty()))
        throw std::logic_error("read pipeline overcommitted");
    queue.emplace(ticket,PendingFill{op,{},nullptr,{},{},false,false,raw});
    if(raw) stats_.peak_raw_reserved_per_bank=std::max<std::uint64_t>(stats_.peak_raw_reserved_per_bank,used+1);
}

void DeviceDriver::start_sense(BankKey bank,std::uint64_t ticket,std::uint64_t id) {
    auto& pending=fills_.at(bank).at(ticket);
    // A hit may have pinned the last victim during command flight. Keep the
    // physical lease and Bank, but never retain the shared command wire.
    if(!config_.late_slot() && !cache_.can_fill(bank)) {
        ++command_slot_waiters_;
        const auto key=bank_wait(WaitReason::CacheSpace,bank);
        pending.wait=signals_.subscribe({signals_.observe(key)},[this,bank,ticket,id] {
            --command_slot_waiters_;
            fills_.at(bank).at(ticket).wait.reset();
            start_sense(bank,ticket,id);
        });
        return;
    }
    const auto& op=pending.operation;
    const auto* page=reads_.sample_deferred(op.id);
    if(config_.evict_at_issue()) {
        pending.slot=cache_.begin_fill(op.physical,page);
        if(!pending.slot) throw std::logic_error("Cache readiness changed during commit");
        reads_.bind_fill(op.id,cache_.pin_fill(*pending.slot,op.physical.byte_offset));
    } else {
        if(!config_.late_slot()) {
            pending.slot=cache_.reserve_victim(bank);
            if(!pending.slot) throw std::logic_error("Cache reservation unavailable");
        }
        // Snapshot at Sense start. Storage follows the Bank/Raw -> ECC -> Cache handoffs.
        if(page) pending.snapshot=std::make_unique<PageData>(*page);
    }
    auto& tx=transactions_.at(id);
    pending.transaction=id;
    if(page) pending.decision=ecc_decision(op.physical,tx.retry_stage);
    if(tx.device_retries || tx.input.command.retry_stage) ++stats_.retry_senses;
    std::uint64_t ordinal=0;
    const auto service=sample_sense(op.physical,ordinal);
    const Tick finish{checked_add(events_.now().value,service.value)};
    stats_.sense_service_ps=checked_add(stats_.sense_service_ps,service.value);
    if(!stats_.senses || service.value<stats_.sense_min_ps) stats_.sense_min_ps=service.value;
    stats_.sense_max_ps=std::max(stats_.sense_max_ps,service.value);
    if(statistics_sink_) statistics_sink_->observe(StatBankOperationStarted{
        ticket,MediaOperationKind::Read,op.physical,events_.now(),
        config_.media_variation.sense_half_range.value ? service.value : 0,ordinal});
    observe_served_page(tx,op.physical);
    if(statistics_sink_ && !tx.device_retries) statistics_sink_->observe(StatReadServed{tx.id,ReadServiceKind::Sense,ticket,events_.now()});
    ++stats_.senses;
    emit("sense-issue",bank.channel,ticket,op.physical);
    schedule(finish,EventPhase::Completion,
             [this,bank,ticket]{sense_done(bank,ticket);});
}

void DeviceDriver::release_read_bank(BankKey bank,std::uint64_t ticket) {
    const auto elapsed=events_.now().value-fills_.at(bank).at(ticket).sense_end.value;
    stats_.downstream_hold_ps=checked_add(stats_.downstream_hold_ps,elapsed);
    runtime_.release(bank,ticket);
    if(statistics_sink_) statistics_sink_->observe(StatBankOperationFinished{ticket,events_.now()});
    notify_bank(bank);
}

void DeviceDriver::sense_done(BankKey bank,std::uint64_t ticket) {
    auto& pending=fills_.at(bank).at(ticket);
    pending.sensed=true;
    pending.sense_end=events_.now();
    ++stats_.sense_completions;
    if(config_.closure()==HitClosure::SenseComplete)
        cache_.close_victim(*pending.slot);
    if(config_.bank_release==BankRelease::RawBufferHandoff) {
        release_read_bank(bank,ticket);
        request_pump(bank.channel);
    }
    pipeline_event(bank,ticket,ReadStage::SenseFinish);
    transfer_ready(bank,ticket);
}

void DeviceDriver::data_ready(BankKey bank,std::uint64_t ticket) {
    ++stats_.data_ready;
    if(config_.sram.enabled()) {
        const auto id=fills_.at(bank).at(ticket).operation.id;
        if(!valid_read_data(reads_.reads_.at(id).result.status)) {
            // Unlike the ideal legacy placeholder, no invalid payload uses a port.
            pipeline_event(bank,ticket,ReadStage::DataReady);
            discard_fill(bank,ticket);
            reads_.finish_read(id);
            notify_cache(bank);
            request_pump(bank.channel);
            return;
        }
    }
    // With ideal ports the first grant coincides with DataReady.
    if(!config_.late_slot() && (config_.closure()==HitClosure::DataReady ||
                               (!config_.sram.enabled() && config_.closure()==HitClosure::FillStart)))
        cache_.close_victim(*fills_.at(bank).at(ticket).slot);
    pipeline_event(bank,ticket,ReadStage::DataReady);
    try_fill(bank,ticket);
}

void DeviceDriver::try_fill(BankKey bank,std::uint64_t ticket) {
    auto& f=fills_.at(bank).at(ticket);
    if(config_.sram.enabled()) {
        // For FillStart leave the old page readable up to arbitration. A retry
        // after closure waits for the old leases without occupying any port.
        if((config_.closure()!=HitClosure::FillStart || f.victim_closed) && !bind_slot(bank,ticket))return;
        enqueue_sram({f.operation.physical,f.transaction,ticket,events_.now(),true,{}});
        return;
    }
    if(!bind_slot(bank,ticket))return;
    begin_write(bank,ticket);
    write_tail(bank,ticket);
}
bool DeviceDriver::bind_slot(BankKey bank,std::uint64_t ticket) {
    auto& queue=fills_.at(bank);
    auto& pending=queue.at(ticket);
    if(pending.slot_bound)return true;
    const auto op=pending.operation;
    if(config_.sram.enabled() && config_.closure()==HitClosure::FillStart && !pending.victim_closed) {
        pending.victim_closed=true;
        if(!config_.late_slot())cache_.close_victim(*pending.slot);
    }
    if(!config_.evict_at_issue()) {
        const auto slot=config_.late_slot()
            ? cache_.begin_fill(op.physical,pending.snapshot.get())
            : cache_.replace_reserved(*pending.slot,op.physical,pending.snapshot.get());
        if(!slot) {
            if(!pending.blocked_at) {
                pending.blocked_at=events_.now();
                ++stats_.fill_waits;
                pipeline_event(bank,ticket,ReadStage::FillWait);
            }
            const auto key=bank_wait(WaitReason::CacheSpace,bank);
            pending.wait=signals_.subscribe({signals_.observe(key)},[this,bank,ticket] {
                fills_.at(bank).at(ticket).wait.reset();
                try_fill(bank,ticket);
            });
            return false;
        }
        pending.slot=slot;
        reads_.bind_fill(op.id,cache_.pin_fill(*slot,op.physical.byte_offset));
        if(pending.invalidated) cache_.invalidate_page(op.physical);
    }
    if(pending.blocked_at)
        stats_.fill_wait_ps=checked_add(stats_.fill_wait_ps,events_.now().value-pending.blocked_at->value);
    pending.slot_bound=true;
    return true;
}

void DeviceDriver::begin_write(BankKey bank,std::uint64_t ticket) {
    fills_.at(bank).at(ticket).fill_started=events_.now();
    ++active_fills_;
    pipeline_event(bank,ticket,ReadStage::FillStart);
    if(config_.buffered_ecc() && config_.ecc_buffer.release==EccBufferRelease::FillStart)
        release_buffer(bank,ticket);
}
void DeviceDriver::write_tail(BankKey bank,std::uint64_t ticket) {
    const auto delay=config_.cache_fill_latency.value;
    if(!delay) {fill_done(bank,ticket);return;}
    schedule(Tick{checked_add(events_.now().value,delay)},EventPhase::Completion,
             [this,bank,ticket]{fill_done(bank,ticket);});
}

void DeviceDriver::fill_done(BankKey bank,std::uint64_t ticket) {
    auto& queue=fills_.at(bank);
    auto& pending=queue.at(ticket);
    const auto op=pending.operation;
    --active_fills_;
    stats_.fill_service_ps=checked_add(stats_.fill_service_ps,events_.now().value-pending.fill_started.value);
    cache_.finish_fill(*pending.slot);
    // The triggering request already owns a pin. Readback keeps this lease
    // through port service even if the tag is invalidated in the meantime.
    if(config_.sram.miss_return=="readback" && reads_.reads_.at(op.id).data)
        enqueue_sram({op.physical,pending.transaction,ticket,events_.now(),false,op.id});
    else reads_.finish_read(op.id);
    ++stats_.fills_completed;
    pipeline_event(bank,ticket,ReadStage::FillComplete);
    if(config_.buffered_ecc() && config_.ecc_buffer.release==EccBufferRelease::FillComplete)
        release_buffer(bank,ticket);
    if(config_.bank_release==BankRelease::FillComplete) release_read_bank(bank,ticket);
    queue.erase(ticket);
    if(queue.empty()) fills_.erase(bank);
    notify_cache(bank);
    if(!config_.separate_read_stages()) emit("sense-finish",bank.channel,ticket,op.physical);
    request_pump(bank.channel);
}
} // namespace hbf_eventlab
