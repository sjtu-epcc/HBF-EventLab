#include "hbf_eventlab/runtime/device_driver.hpp"

namespace hbf_eventlab {
DeviceDriver::FaultPage DeviceDriver::page_key(PhysicalNandAddress p) {
    return {p.channel,p.die,p.bank,p.block,p.page};
}

void DeviceDriver::protection_event(const PageProtection& g,ReadStage stage,TransferAttemptId id) {
    emit(read_stage_name(stage),g.page.channel,id.value,g.page);
    if(statistics_sink_) statistics_sink_->observe(StatReadStage{g.ticket,events_.now(),
        g.page.channel,topology_.core_channel(g.page.die),stage,g.waiters.size(),{},{},{},
        ProtectionObservation{id,g.expected,events_.now().value-g.opened.value}});
}

void DeviceDriver::open_protection(const Transaction& tx,PhysicalNandAddress p,
                                   std::uint64_t ticket,std::uint8_t expected) {
    // Only independent reads participate. An ordered group head must never
    // wait for a retry that is itself behind that head.
    if(tx.input.command.read_group) { ++stats_.protection_group_skips; return; }
    const auto key=page_key(p);
    const auto deadline=Tick{checked_add(events_.now().value,config_.read_retry.protection_timeout.value)};
    const auto timer=schedule(deadline,EventPhase::Arrival,[this,key,ticket] {
        const auto it=protections_.find(key);
        if(it!=protections_.end() && it->second.ticket==ticket)
            close_protection(key,ReadStage::ProtectionTimeout);
    });
    const auto inserted=protections_.emplace(key,PageProtection{p,ticket,tx.id,expected,events_.now(),timer,{}});
    if(!inserted.second) throw std::logic_error("duplicate page retry protection");
    ++stats_.protection_opens;
    protection_event(inserted.first->second,ReadStage::ProtectionOpen,tx.id);
    signals_.notify(bank_wait(WaitReason::SenseOrder,bank_of(p)));
}

bool DeviceDriver::protected_miss(const Transaction& t,PhysicalNandAddress p) const {
    if(protections_.empty() || t.input.command.read_group || t.retry_stage) return false;
    return protections_.count(page_key(p))!=0;
}

void DeviceDriver::park_miss(Transaction& t,PhysicalNandAddress p) {
    auto& g=protections_.at(page_key(p));
    if(g.waiters.insert(t.id.value).second) {
        ++stats_.protection_waiters;
        protection_event(g,ReadStage::ProtectionWait,t.id);
    }
    // A protected miss has no physical issue rank. On release it rechecks
    // Cache, dependencies and eligibility before receiving a fresh round.
    t.sense_round=0;
    wait(t,{bank_wait(WaitReason::CacheSpace,bank_of(p))});
}

void DeviceDriver::close_protection(FaultPage key,ReadStage why,std::optional<TransferAttemptId> id) {
    const auto it=protections_.find(key);
    if(it==protections_.end()) return;
    const auto& g=it->second;
    switch(why) {
    case ReadStage::ProtectionTimeout: ++stats_.protection_timeouts; break;
    case ReadStage::ProtectionCredit: ++stats_.protection_credit_exits; break;
    case ReadStage::ProtectionHandoff: ++stats_.protection_handoffs; break;
    case ReadStage::ProtectionBypass: ++stats_.protection_bypasses; break;
    case ReadStage::ProtectionInvalidate: ++stats_.protection_invalidations; break;
    default: throw std::logic_error("unexpected protection close reason");
    }
    if(events_owned_.erase(g.expiry)) events_.cancel(g.expiry);
    stats_.protection_duration_ps=checked_add(stats_.protection_duration_ps,events_.now().value-g.opened.value);
    protection_event(g,why,id.value_or(g.origin));
    const auto bank=bank_of(g.page);
    protections_.erase(it);
    notify_cache(bank);
    signals_.notify(bank_wait(WaitReason::SenseOrder,bank));
    request_pump(bank.channel);
}

void DeviceDriver::clear_protections(ReadStage why,std::optional<ChannelId> ch,
                                     std::optional<PhysicalBlockKey> block) {
    for(auto it=protections_.begin();it!=protections_.end();) {
        const auto& g=(it++)->second;
        if((!ch || *ch==g.page.channel) && (!block || *block==block_of(g.page)))
            close_protection(page_key(g.page),why);
    }
}
} // namespace hbf_eventlab
