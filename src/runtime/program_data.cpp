#include "hbf_eventlab/runtime/device_driver.hpp"

namespace hbf_eventlab {
void DeviceDriver::program_event(std::uint64_t ticket,ProgramDataStage stage,
                                 std::uint64_t wait,std::uint64_t busy,std::uint64_t opposite) {
    const auto target=pending_program_data_.at(ticket).physical;
    emit(program_data_name(stage),target.channel,ticket,target);
    if(statistics_sink_) statistics_sink_->observe(StatProgramData{events_.now(),ticket,target,
        topology_.core_channel(target.die),stage,wait,busy,opposite});
}

// The DLU still owns its assembly slot and mapping. Only the operation identity
// crosses this link. Neither a fresh Host command nor a decoder entry is needed.
void DeviceDriver::program_data_ready(std::uint64_t ticket,ProgramOperation op) {
    const auto& config=config_.program_data_link;
    if(config.mode==CoreLinkMode::Ideal) { program_media_start(ticket,op); return; }
    if(!pending_program_data_.emplace(ticket,op).second)
        throw std::logic_error("duplicate program payload");
    program_event(ticket,ProgramDataStage::Ready);
    const auto bank=bank_of(op.physical);
    const CoreLinkKey key{bank.channel,topology_.core_channel(bank.die)};
    if(config_.shared_program_data()) {
        TransferRequest r{bank,ticket,events_.now(),wire_clock(key,WireClass::Data)};
        r.program=true;
        enqueue_transfer(key,r);
        return;
    }
    // A fixed delay models arrival only, with no wire grant or busy time.
    if(!config.transfer.value) { program_data_arrived(ticket); return; }
    ++propagating_;
    schedule(Tick{checked_add(events_.now().value,config.transfer.value)},EventPhase::Completion,[this,ticket] {
        --propagating_;
        program_data_arrived(ticket);
    });
}

void DeviceDriver::program_data_arrived(std::uint64_t ticket) {
    program_event(ticket,ProgramDataStage::Arrived);
    const auto op=pending_program_data_.at(ticket);
    pending_program_data_.erase(ticket);
    auto& s=stats_.program_links[{op.physical.channel,topology_.core_channel(op.physical.die)}];
    ++s.pages;
    s.bytes=checked_add(s.bytes,dlu_bytes);
    program_media_start(ticket,op);
}
} // namespace hbf_eventlab
