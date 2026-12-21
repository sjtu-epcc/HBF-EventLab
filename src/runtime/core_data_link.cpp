#include "hbf_eventlab/runtime/device_driver.hpp"
#include <algorithm>

namespace hbf_eventlab {
void PageRequestQueue::enqueue(TransferRequest r) {
    // The completion phase precedes arbitration. Break simultaneous ties by issue ticket.
    auto it=queue_.end();
    while(it!=queue_.begin() && (it-1)->ready==r.ready && (it-1)->ticket>r.ticket) --it;
    queue_.insert(it,r);
    blocked_+=r.blocked.has_value();
}

TransferRequest PageRequestQueue::select(TransferScheduler policy) {
    if(queue_.empty()) throw std::logic_error("empty page request queue");
    auto selected=std::find_if(queue_.begin(),queue_.end(),[](const auto& r){return !r.blocked;});
    if(selected==queue_.end()) throw std::logic_error("no eligible page");
    if(policy==TransferScheduler::RoundRobin) {
        // Cyclic Bank order, preserving FCFS within each Bank.
        auto rank=[&](BankKey bank){return std::make_pair(last_ && !(*last_<bank),bank);};
        for(auto it=queue_.begin();it!=queue_.end();++it)
            if(!it->blocked && rank(it->bank)<rank(selected->bank)) selected=it;
    }
    auto result=*selected;
    last_=result.bank;
    queue_.erase(selected);
    return result;
}

void DeviceDriver::pipeline_event(BankKey bank,std::uint64_t ticket,ReadStage stage,std::size_t candidates,
                                  std::optional<EccGrant> ecc,std::optional<EccBufferObservation> buffer) {
    if(!config_.separate_read_stages()) return;
    const auto& target=fills_.at(bank).at(ticket).operation.physical;
    emit(read_stage_name(stage),bank.channel,ticket,target);
    std::optional<PhysicalReadObservation> decode;
    if(statistics_sink_ && stage==ReadStage::EccFinish && config_.ecc_fault.mode!="none") {
        const auto& f=fills_.at(bank).at(ticket);
        const auto& tx=transactions_.at(f.transaction);
        const auto status=f.decision.outcome==EccOutcome::Clean?reads_.reads_.at(f.operation.id).result.status:
            f.decision.outcome==EccOutcome::RetryRequired?ReadStatus::RetryRequired:
            f.decision.outcome==EccOutcome::CorrectedWarning?ReadStatus::CorrectedWarning:ReadStatus::RefreshRequired;
        decode=PhysicalReadObservation{tx.id,tx.device_retries,tx.retry_stage,
            static_cast<std::uint8_t>(status),f.decision.info};
    }
    if(statistics_sink_) statistics_sink_->observe(StatReadStage{ticket,events_.now(),
        bank.channel,topology_.core_channel(bank.die),stage,candidates,ecc,buffer,decode});
}

void DeviceDriver::transfer_ready(BankKey bank,std::uint64_t ticket) {
    pipeline_event(bank,ticket,ReadStage::TransferReady);
    if(config_.link_mode()!=CoreLinkMode::SharedLink) {
        transfer_start(bank,ticket,0);
        if(!config_.read_transfer.value) transfer_finish(bank,ticket);
        else schedule(Tick{checked_add(events_.now().value,config_.read_transfer.value)},
                      EventPhase::Completion,[this,bank,ticket]{transfer_finish(bank,ticket);});
        return;
    }
    const CoreLinkKey key{bank.channel,topology_.core_channel(bank.die)};
    TransferRequest r{bank,ticket,events_.now(),track_data()?wire_clock(key,WireClass::Data):WireClock{}};
    if(buffer_full(key)) block_buffer(key,r);
    enqueue_transfer(key,r);
}

void DeviceDriver::enqueue_transfer(CoreLinkKey key,TransferRequest r) {
    auto& link=core_links_[key];
    link.enqueue(r);
    auto& stats=(r.program?stats_.program_links:stats_.core_links)[key];
    stats.peak_pending=std::max<std::uint64_t>(stats.peak_pending,link.pending());
    request_grant(key);
}

void DeviceDriver::request_grant(CoreLinkKey key) {
    // Also wake waiting commands when the last data transfer frees a shared wire.
    if(config_.shared_wire()) { request_pump(key.first); return; }
    // The source that freed the TSV may be blocked while a peer is eligible.
    if(config_.grouped()) { request_tsv_data(key); return; }
    auto& link=core_links_.at(key);
    if(link.busy || link.arbitration_scheduled || !link.eligible()) return;
    link.arbitration_scheduled=true;
    schedule(events_.now(),EventPhase::Arrival,[this,key]{grant_transfer(key);});
}

void DeviceDriver::grant_transfer(CoreLinkKey key) {
    auto& link=core_links_.at(key);
    link.arbitration_scheduled=false;
    // A simultaneous grant on another wire may have consumed the last entry.
    const auto count=link.eligible();
    if(!count) return;
    const auto r=link.grant(config_.core_data_link.scheduler);
    const auto duration=config_.core_data_link.serialization().value;
    if(r.blocked) throw std::logic_error("ineligible ECC transfer");
    if(!r.program && config_.buffered_ecc()) reserve_buffer(key,r);
    const auto eligible=Tick{checked_add(r.ready.value,r.buffer_wait)};
    const auto wait=events_.now().value-r.ready.value;
    const auto wire_wait=wait-r.buffer_wait;
    auto& s=(r.program?stats_.program_links:stats_.core_links).at(key);
    s.wait_ps=checked_add(s.wait_ps,wire_wait);
    s.max_wait_ps=std::max(s.max_wait_ps,wire_wait);
    s.contested_grants+=count>1;
    if(track_data()) take_wire(key,WireClass::Data,r.ticket,eligible,r.clock,duration,r.program);
    // Clocks exclude time paused for ECC capacity, including partial packets.
    if(config_.shared_program_data()) {
        const auto now=wire_clock(key,WireClass::Data);
        const auto writes=now.program-r.clock.program;
        if(r.program) {
            const auto reads=now.data-r.clock.data-writes;
            stats_.write_wait_read_ps=checked_add(stats_.write_wait_read_ps,reads);
            program_event(r.ticket,ProgramDataStage::Grant,wire_wait,duration,reads);
        } else if(writes) {
            stats_.read_wait_write_ps=checked_add(stats_.read_wait_write_ps,writes);
            if(statistics_sink_) statistics_sink_->observe(StatProgramData{events_.now(),r.ticket,
                fills_.at(r.bank).at(r.ticket).operation.physical,key.second,
                ProgramDataStage::ReadInterference,wire_wait,0,writes});
        }
    }
    if(!r.program) transfer_start(r.bank,r.ticket,count);
    schedule(Tick{checked_add(events_.now().value,duration)},EventPhase::Completion,[this,key,r,duration] {
        auto& stats=(r.program?stats_.program_links:stats_.core_links).at(key);
        if(!r.program) {
            ++stats.pages;
            stats.bytes=checked_add(stats.bytes,dlu_bytes);
        }
        stats.busy_ps=checked_add(stats.busy_ps,duration);
        if(track_data()) release_wire(key,WireClass::Data,r.ticket);
        core_links_.at(key).busy=false;
        if(!r.program) transfer_finish(r.bank,r.ticket);
        else {
            program_event(r.ticket,ProgramDataStage::Serialized);
            const auto tail=config_.core_data_link.pipeline_latency.value;
            if(!tail) program_data_arrived(r.ticket);
            else {
                ++propagating_;
                schedule(Tick{checked_add(events_.now().value,tail)},EventPhase::Completion,[this,ticket=r.ticket] {
                    --propagating_;
                    program_data_arrived(ticket);
                });
            }
        }
        request_grant(key);
    });
}

void DeviceDriver::transfer_start(BankKey bank,std::uint64_t ticket,std::size_t count) {
    if(config_.closure()==HitClosure::TransferStart)
        cache_.close_victim(*fills_.at(bank).at(ticket).slot);
    pipeline_event(bank,ticket,ReadStage::TransferStart,count);
}

void DeviceDriver::transfer_finish(BankKey bank,std::uint64_t ticket) {
    pipeline_event(bank,ticket,ReadStage::TransferFinish);
    const auto delay=config_.core_data_link.pipeline_latency.value;
    if(!delay) {ecc_ready(bank,ticket);return;}
    ++propagating_;
    schedule(Tick{checked_add(events_.now().value,delay)},EventPhase::Completion,[this,bank,ticket] {
        --propagating_;
        ecc_ready(bank,ticket);
    });
}
} // namespace hbf_eventlab
