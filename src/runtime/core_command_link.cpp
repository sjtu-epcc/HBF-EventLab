#include "hbf_eventlab/runtime/device_driver.hpp"
#include <algorithm>

namespace hbf_eventlab {
CoreLinkKey DeviceDriver::command_key(const MediaCandidateView& v) const {
    return {v.target.channel,topology_.core_channel(v.target.die)};
}

Tick DeviceDriver::command_occupancy(MediaOperationKind kind) const {
    const auto& c=config_.core_command_link;
    switch(kind) {
    case MediaOperationKind::Read: return c.sense_occupancy;
    case MediaOperationKind::Program: return c.program_occupancy;
    case MediaOperationKind::Erase: return c.erase_occupancy;
    }
    throw std::logic_error("invalid core command");
}

// NAND selection commits a Bank reservation. No additional Host transaction,
// credit or response is created, including for automatic Page-0 erase.
void DeviceDriver::send_command(MediaCandidateView v,std::uint64_t ticket,Tick eligible,
                                std::function<void()> start) {
    const auto& c=config_.core_command_link;
    if(c.mode==CoreLinkMode::Ideal) {start();return;}
    const auto key=command_key(v);
    const auto wire=command_occupancy(v.kind).value;
    const Tick tail=c.mode==CoreLinkMode::SharedLink ? c.pipeline_latency :
        v.kind==MediaOperationKind::Read ? c.sense_latency :
        v.kind==MediaOperationKind::Program ? c.program_latency : c.erase_latency;
    const auto stage=[this,key,v,ticket,eligible](CommandStage s) {
        emit(command_stage_name(s),key.first,ticket,v.target);
        if(statistics_sink_) statistics_sink_->observe(StatCoreCommand{
            ticket,events_.now(),eligible,v.kind,v.target,key.second,s});
    };
    auto& stats=stats_.command_links[key][v.kind];
    ++stats.grants;
    const auto wait=events_.now().value-eligible.value;
    stats.wait_ps=checked_add(stats.wait_ps,wait);
    stats.max_wait_ps=std::max(stats.max_wait_ps,wait);
    if(wire && !command_busy_.emplace(key,ticket).second)
        throw std::logic_error("overlapping command serialization");
    if(wire && config_.track_commands()) {
        auto& stamps=channels_[key.first]->stamps;
        const CommandIdKey id{v.kind,v.sequence};
        take_wire(key,WireClass::Command,ticket,eligible,stamps.at(id).clock,wire);
        stamps.erase(id);
    }
    stage(CommandStage::Grant);
    const auto arrive=[this,key,kind=v.kind,stage,start=std::move(start)] {
        --command_propagating_;
        ++stats_.command_links.at(key).at(kind).arrivals;
        stage(CommandStage::Arrived);
        start();
    };
    const auto serialized=[this,key,kind=v.kind,ticket,stage,wire,tail,arrive] {
        if(wire) {
            if(command_busy_.at(key)!=ticket) throw std::logic_error("stale command ticket");
            if(config_.track_commands()) release_wire(key,WireClass::Command,ticket);
            command_busy_.erase(key);
            auto& s=stats_.command_links.at(key).at(kind);
            s.busy_ps=checked_add(s.busy_ps,wire);
            request_pump(key.first);
        }
        ++command_propagating_;
        stage(CommandStage::Serialized);
        if(!tail.value) {arrive();return;}
        schedule(Tick{checked_add(events_.now().value,tail.value)},EventPhase::Completion,arrive);
    };
    if(!wire) {serialized();return;}
    schedule(Tick{checked_add(events_.now().value,wire)},EventPhase::Completion,serialized);
}
} // namespace hbf_eventlab
