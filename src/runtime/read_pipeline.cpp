#include "hbf_eventlab/runtime/device_driver.hpp"

namespace hbf_eventlab {
void DeviceDriver::sense_done(BankKey bank,std::uint64_t ticket) {
    auto& pending=fills_.at(bank).at(ticket);
    if(config_.cache_allocation==CacheAllocation::EarlyReservation) {
        cache_.close_victim(pending.slot);
        emit("sense-finish",bank.channel,ticket,pending.operation.physical);
    }
    try_fill(bank,ticket);
}

void DeviceDriver::try_fill(BankKey bank,std::uint64_t ticket) {
    auto& queue=fills_.at(bank);
    auto& pending=queue.at(ticket);
    const auto op=pending.operation;
    if(config_.cache_allocation==CacheAllocation::EarlyReservation) {
        const auto slot=cache_.replace_reserved(pending.slot,op.physical,pending.snapshot.get());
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
        reads_.bind_fill(op.id,cache_.pin_fill(*slot,op.physical.byte_offset));
        if(pending.invalidated) cache_.invalidate_page(op.physical);
    }
    if(pending.blocked_at)
        stats_.fill_wait_ps=checked_add(stats_.fill_wait_ps,events_.now().value-pending.blocked_at->value);
    cache_.finish_fill(pending.slot);
    reads_.finish_read(op.id);
    ++stats_.fills_completed;
    queue.erase(ticket);
    if(queue.empty()) fills_.erase(bank);
    runtime_.release(bank,ticket);
    if(statistics_sink_) statistics_sink_->observe(StatBankOperationFinished{ticket,events_.now()});
    notify_bank(bank); notify_cache(bank);
    emit(config_.cache_allocation==CacheAllocation::EarlyEviction?"sense-finish":"cache-fill",bank.channel,ticket,op.physical);
    request_pump(bank.channel);
}
} // namespace hbf_eventlab
