#include "hbf_eventlab/runtime/device_driver.hpp"
#include <algorithm>

namespace hbf_eventlab {
// Only a ticket is queued. Storage is charged to the Bank, Raw or ECC buffer.
void DeviceDriver::ecc_ready(BankKey bank,std::uint64_t ticket) {
    const auto& c=config_.ecc;
    if(config_.buffered_ecc()) arrive_buffer(bank,ticket);
    if(c.mode==EccMode::Ideal) {
        if(config_.ecc_fault.mode=="none") {data_ready(bank,ticket);return;}
        ++ecc_decoding_;
        finish_ecc(bank,ticket,fills_.at(bank).at(ticket).decision);
        return;
    }
    pipeline_event(bank,ticket,ReadStage::EccReady);
    if(c.mode==EccMode::FixedDelay) {start_ecc(bank,ticket,0,{});return;}
    const auto core=topology_.core_channel(bank.die);
    const EccPoolKey key{bank.channel,c.scope==EccScope::HostChannel ? 0u :
        c.scope==EccScope::TsvGroup ? topology_.group(core) : core};
    auto& pool=ecc_pools_[key];
    pool.queue.enqueue({bank,ticket,events_.now()});
    ++ecc_waiting_;
    auto& s=stats_.ecc_pools[key];
    s.peak_pending=std::max<std::uint64_t>(s.peak_pending,pool.queue.pending());
    request_ecc(key);
}

void DeviceDriver::request_ecc(EccPoolKey key) {
    auto& p=ecc_pools_.at(key);
    if(p.scheduled || !p.queue.pending()) return;
    auto at=events_.now();
    if(p.next.size()==config_.ecc.engines)
        at=std::max(at,*std::min_element(p.next.begin(),p.next.end()));
    // Let all completions in this round enqueue before arbitrating. No idle timers.
    p.scheduled=true;
    schedule(at,EventPhase::Arrival,[this,key]{grant_ecc(key);});
}

void DeviceDriver::grant_ecc(EccPoolKey key) {
    auto& p=ecc_pools_.at(key);
    p.scheduled=false;
    const auto now=events_.now().value;
    const auto& c=config_.ecc;
    auto& s=stats_.ecc_pools.at(key);
    for(std::uint32_t engine=0;engine<c.engines && p.queue.pending();++engine) {
        if(engine==p.next.size()) p.next.push_back(Tick{0});
        if(p.next[engine].value>now) continue;
        const auto count=p.queue.pending();
        const auto r=p.queue.select(c.scheduler);
        --ecc_waiting_;
        p.next[engine]=Tick{checked_add(now,c.initiation_interval.value)};
        const auto wait=now-r.ready.value;
        s.wait_ps=checked_add(s.wait_ps,wait);
        s.max_wait_ps=std::max(s.max_wait_ps,wait);
        s.contested+=count>1;
        s.issue_busy_ps=checked_add(s.issue_busy_ps,c.initiation_interval.value);
        ++s.starts;
        s.peak_inflight=std::max(s.peak_inflight,s.starts-s.completed);
        start_ecc(r.bank,r.ticket,count,EccGrant{key.second,engine,wait,c.latency.value,c.initiation_interval.value});
    }
    request_ecc(key);
}

void DeviceDriver::start_ecc(BankKey bank,std::uint64_t ticket,std::size_t count,std::optional<EccGrant> grant) {
    ++ecc_decoding_;
    pipeline_event(bank,ticket,ReadStage::EccStart,count,grant);
    schedule(Tick{checked_add(events_.now().value,config_.ecc.latency.value)},EventPhase::Completion,
             [this,bank,ticket,grant] {
        if(grant) {
            auto& s=stats_.ecc_pools.at({bank.channel,grant->pool});
            ++s.completed;
            s.service_ps=checked_add(s.service_ps,grant->latency_ps);
        }
        finish_ecc(bank,ticket,fills_.at(bank).at(ticket).decision);
    });
}

void DeviceDriver::finish_ecc(BankKey bank,std::uint64_t ticket,EccDecision decision) {
    --ecc_decoding_;
    ++stats_.ecc_decodes;
    stats_.ecc_service_ps=checked_add(stats_.ecc_service_ps,config_.ecc.latency.value);
    pipeline_event(bank,ticket,ReadStage::EccFinish);
    // Only validated data can close a data-ready victim or start a fill.
    const auto& f=fills_.at(bank).at(ticket);
    const auto& tx=transactions_.at(f.transaction);
    if(tx.device_retries || tx.input.command.retry_stage) {
        stats_.retry_transfer_bytes=checked_add(stats_.retry_transfer_bytes,dlu_bytes);
        stats_.retry_ecc_service_ps=checked_add(stats_.retry_ecc_service_ps,config_.ecc.latency.value);
    }
    auto& result=reads_.reads_.at(f.operation.id).result;
    switch(decision.outcome) {
    case EccOutcome::Clean:
        if(result.status==ReadStatus::Success) ++stats_.ecc_clean;
        data_ready(bank,ticket);return;
    case EccOutcome::CorrectedWarning:
        ++stats_.ecc_corrected_warnings;
        result.status=ReadStatus::CorrectedWarning;
        result.info=decision.info;
        data_ready(bank,ticket);return;
    case EccOutcome::RetryRequired:
        ++stats_.ecc_retry_required;
        fail_decode(bank,ticket,decision);return;
    case EccOutcome::RefreshRequired:
        ++stats_.ecc_refresh_required;
        fail_decode(bank,ticket,decision);return;
    }
    throw std::logic_error("unhandled ECC outcome");
}
} // namespace hbf_eventlab
