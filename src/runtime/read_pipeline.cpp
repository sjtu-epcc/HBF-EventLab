#include "hbf_eventlab/runtime/device_driver.hpp"
#include <algorithm>

namespace hbf_eventlab {
bool DeviceDriver::read_resource_blocked(Transaction& t,PhysicalNandAddress target) {
    const auto bank=bank_of(target);
    // With early handoff a previous fill can complete while another sense owns
    // the Bank. A duplicate miss must wake on that fill, not the later sense.
    if(config_.bank_release==BankRelease::RawBufferHandoff) {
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
    const auto it=fills_.find(bank);
    if(config_.raw_pages_per_bank && it!=fills_.end() && it->second.size()>=config_.raw_pages_per_bank) {
        ++stats_.raw_full_checks;
        wait(t,{bank_wait(WaitReason::CacheSpace,bank)});
        return true;
    }
    if(config_.cache_allocation!=CacheAllocation::LateAllocation && !cache_.can_fill(bank)) {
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
    auto& queue=fills_[bank];
    if(queue.size()>=std::max(1u,config_.raw_pages_per_bank))
        throw std::logic_error("read pipeline overcommitted");
    const auto* page=media_.read(op->physical);
    PendingFill pending{*op,{},nullptr,{},{},false,false};
    if(config_.cache_allocation==CacheAllocation::EarlyEviction) {
        pending.slot=cache_.begin_fill(op->physical,page);
        if(!pending.slot) throw std::logic_error("Cache readiness changed during commit");
        reads_.bind_fill(op->id,cache_.pin_fill(*pending.slot,op->physical.byte_offset));
    } else {
        if(config_.cache_allocation==CacheAllocation::EarlyReservation) {
            pending.slot=cache_.reserve_victim(bank);
            if(!pending.slot) throw std::logic_error("Cache reservation unavailable");
        }
        // Same issue-time sampling as the reference path. A snapshot is backed
        // by the held Bank or one reserved Raw Buffer entry until installation.
        if(page) pending.snapshot=std::make_unique<PageData>(*page);
    }
    queue.emplace(ticket,std::move(pending));
    if(config_.raw_pages_per_bank)
        stats_.peak_raw_reserved_per_bank=std::max<std::uint64_t>(stats_.peak_raw_reserved_per_bank,queue.size());
    return op;
}

void DeviceDriver::release_read_bank(BankKey bank,std::uint64_t ticket) {
    runtime_.release(bank,ticket);
    if(statistics_sink_) statistics_sink_->observe(StatBankOperationFinished{ticket,events_.now()});
    notify_bank(bank);
}

void DeviceDriver::sense_done(BankKey bank,std::uint64_t ticket) {
    auto& pending=fills_.at(bank).at(ticket);
    pending.sensed=true;
    ++stats_.sense_completions;
    if(config_.cache_allocation==CacheAllocation::EarlyReservation)
        cache_.close_victim(*pending.slot);
    if(config_.bank_release==BankRelease::RawBufferHandoff) {
        release_read_bank(bank,ticket);
        request_pump(bank.channel);
    }
    // The reference profile emits just its original sense-finish after commit.
    if(config_.separate_read_stages())
        emit("sense-finish",bank.channel,ticket,pending.operation.physical);
    if(!config_.read_transfer.value) {
        data_ready(bank,ticket);
        return;
    }
    const auto ready=Tick{checked_add(events_.now().value,config_.read_transfer.value)};
    schedule(ready,EventPhase::Completion,[this,bank,ticket] {data_ready(bank,ticket);});
}

void DeviceDriver::data_ready(BankKey bank,std::uint64_t ticket) {
    ++stats_.data_ready;
    if(config_.separate_read_stages())
        emit("data-ready",bank.channel,ticket,fills_.at(bank).at(ticket).operation.physical);
    try_fill(bank,ticket);
}

void DeviceDriver::try_fill(BankKey bank,std::uint64_t ticket) {
    auto& queue=fills_.at(bank);
    auto& pending=queue.at(ticket);
    const auto op=pending.operation;
    if(config_.cache_allocation!=CacheAllocation::EarlyEviction) {
        const auto slot=config_.cache_allocation==CacheAllocation::LateAllocation
            ? cache_.begin_fill(op.physical,pending.snapshot.get())
            : cache_.replace_reserved(*pending.slot,op.physical,pending.snapshot.get());
        if(!slot) {
            if(!pending.blocked_at) {
                pending.blocked_at=events_.now();
                ++stats_.fill_waits;
                emit("fill-wait",bank.channel,ticket,op.physical);
            }
            const auto key=bank_wait(WaitReason::CacheSpace,bank);
            pending.wait=signals_.subscribe({signals_.observe(key)},[this,bank,ticket] {
                fills_.at(bank).at(ticket).wait.reset();
                try_fill(bank,ticket);
            });
            return;
        }
        pending.slot=slot;
        reads_.bind_fill(op.id,cache_.pin_fill(*slot,op.physical.byte_offset));
        if(pending.invalidated) cache_.invalidate_page(op.physical);
    }
    if(pending.blocked_at)
        stats_.fill_wait_ps=checked_add(stats_.fill_wait_ps,events_.now().value-pending.blocked_at->value);
    cache_.finish_fill(*pending.slot);
    reads_.finish_read(op.id);
    ++stats_.fills_completed;
    queue.erase(ticket);
    if(queue.empty()) fills_.erase(bank);
    if(config_.bank_release==BankRelease::FillComplete) release_read_bank(bank,ticket);
    notify_cache(bank);
    emit(config_.separate_read_stages()?"cache-fill":"sense-finish",bank.channel,ticket,op.physical);
    request_pump(bank.channel);
}
} // namespace hbf_eventlab
