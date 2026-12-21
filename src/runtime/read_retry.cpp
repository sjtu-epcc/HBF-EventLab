#include "hbf_eventlab/runtime/device_driver.hpp"

namespace hbf_eventlab {
void DeviceDriver::discard_fill(BankKey bank,std::uint64_t ticket) {
    auto& queue=fills_.at(bank);
    auto& f=queue.at(ticket);
    const auto op=f.operation;
    auto& active=reads_.reads_.at(op.id);
    // Early eviction can already have bound the initiating fragment to a
    // filling slot. Drop that reference before cancelling its unpublished tag.
    active.data.reset();
    if(f.slot) {
        if(config_.evict_at_issue()) cache_.cancel_fill(*f.slot);
        else if(cache_.cancel_reservation(*f.slot)) ++stats_.preserved_victims;
        ++stats_.failed_fill_cancellations;
    }
    if(config_.buffered_ecc()) release_buffer(bank,ticket);
    if(config_.bank_release==BankRelease::FillComplete) release_read_bank(bank,ticket);
    queue.erase(ticket);
    if(queue.empty()) fills_.erase(bank);
}
void DeviceDriver::fail_decode(BankKey bank,std::uint64_t ticket,EccDecision decision) {
    const auto& f=fills_.at(bank).at(ticket);
    const auto op=f.operation;
    auto& tx=transactions_.at(f.transaction);
    auto& active=reads_.reads_.at(op.id);
    discard_fill(bank,ticket);
    const auto& policy=config_.read_retry;
    const bool retry=decision.outcome==EccOutcome::RetryRequired;
    if(retry && policy.mode=="device_managed" && tx.device_retries<policy.max_device_retries) {
        ++tx.device_retries;
        tx.retry_stage=decision.info;
        const Tick at{checked_add(events_.now().value,policy.retry_setup.value)};
        retry_reads_[bank].emplace(tx.id.value,RetryRead{op,at});
        if(events_.now()<at)
            schedule(at,EventPhase::Arrival,[this,bank]{request_pump(bank.channel);});
        emit("device-read-retry",bank.channel,ticket,op.physical);
    } else {
        const bool exhausted=retry && policy.mode=="device_managed";
        if(exhausted) ++stats_.device_retry_exhausted;
        active.result.status=retry && !exhausted?ReadStatus::RetryRequired:ReadStatus::RefreshRequired;
        // Exhaustion is a modelled health failure, not a measured read-count limit.
        active.result.info=exhausted?2:decision.info;
        if(retry && !exhausted && policy.page_protection=="bounded_wait")
            open_protection(tx,op.physical,ticket,decision.info);
        reads_.finish_read(op.id);
    }
    notify_cache(bank);
    request_pump(bank.channel);
}
} // namespace hbf_eventlab
