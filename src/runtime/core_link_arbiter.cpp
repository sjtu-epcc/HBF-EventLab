#include "hbf_eventlab/runtime/device_driver.hpp"
#include <algorithm>

namespace hbf_eventlab {
WireClock DeviceDriver::wire_clock(CoreLinkKey key,WireClass kind) const {
    const auto& pool=kind==WireClass::Data && !config_.shared_wire()?data_wires_:wires_;
    const auto it=pool.find(physical_key(key));
    if(it==pool.end()) return {};
    const auto& w=it->second;
    auto clock=w.completed;
    const auto own=w.service.find(key.second);
    clock.own_command=own==w.service.end()?0:own->second.command;
    clock.own_data=own==w.service.end()?0:own->second.data;
    if(w.owner) {
        const auto elapsed=events_.now().value-w.start.value;
        const bool cmd=w.last==WireClass::Command;
        auto& busy=cmd?clock.command:clock.data;
        busy=checked_add(busy,elapsed);
        if(w.program) clock.program=checked_add(clock.program,elapsed);
        if(key.second==w.source) (cmd?clock.own_command:clock.own_data)+=elapsed;
    }
    return clock;
}

bool DeviceDriver::command_blocked(CoreLinkKey key) const {
    if(!config_.track_commands()) return command_busy_.count(key)!=0;
    const auto& w=wires_.at(physical_key(key));
    return w.owner || w.selected_command!=key.second;
}

// One snapshot per Device pump iteration. Data winners commit here. Command
// winners still pass through the NAND policy before reserving a Bank or wire.
void DeviceDriver::arbitrate_data(ChannelId ch,const Stamps& next) {
    for(const auto& [id,old]:channels_[ch]->stamps) {
        if(!config_.shared_wire() || next.count(id)) continue;
        // Lost eligibility (e.g. a cache hit or another winner on this Bank).
        const auto now=wire_clock(old.key);
        auto& s=stats_.shared_wires[old.key];
        ++s.interrupted;
        s.interrupted_command_ps=checked_add(s.interrupted_command_ps,now.command-old.clock.command);
        s.interrupted_data_ps=checked_add(s.interrupted_data_ps,now.data-old.clock.data);
    }
    std::map<TsvGroupKey,Sources> candidates;
    for(auto it=wires_.lower_bound({ch,0});it!=wires_.end() && it->first.first==ch;++it) {
        auto& w=it->second;
        w.commands=w.command_sources=w.pages=w.data_sources=0;
        w.selected_command.reset();
    }
    for(const auto& [id,stamp]:next) {
        const auto physical=physical_key(stamp.key);
        ++wires_[physical].commands;
        auto& sources=candidates[physical];
        const auto t=channels_[ch]->command_ready.at(id);
        const auto pos=sources.emplace(stamp.key.second,t).first;
        if(t<pos->second) pos->second=t;
    }
    for(const auto& [key,sources]:candidates) {
        auto& w=wires_.at(key);
        w.command_sources=sources.size();
        if(!w.owner) w.selected_command=choose_source(sources,w.last_command);
    }
    if(!config_.shared_wire()) return;
    // Preserve the original logical-key order of simultaneous independent links.
    for(auto it=core_links_.lower_bound({ch,0});it!=core_links_.end() && it->first.first==ch;++it) {
        if(!it->second.pending()) continue;
        const auto key=physical_key(it->first);
        auto& w=wires_[key];
        if(!w.owner && !w.data_sources) select_tsv_data(key,w);
    }
}

void DeviceDriver::take_wire(CoreLinkKey key,WireClass kind,std::uint64_t ticket,
                             Tick ready,WireClock clock,std::uint64_t duration,bool program) {
    const bool combined=config_.shared_wire();
    auto& w=(kind==WireClass::Data && !combined?data_wires_:wires_)[physical_key(key)];
    if(!ticket || w.owner || !duration) throw std::logic_error("invalid shared wire grant");
    const bool cmd=kind==WireClass::Command;
    const auto pages=w.pages;
    const auto wc=w.completed.command-clock.command,wd=w.completed.data-clock.data;
    const auto wait=events_.now().value-ready.value;
    if(checked_add(wc,wd)!=wait) throw std::logic_error("shared wire idle during eligible wait");
    if(config_.grouped()) record_tsv(key,w,kind,ticket,clock,duration);
    if(combined) {
        auto& totals=stats_.shared_wires[key];
        auto& s=cmd?totals.command:totals.data;
        ++s.grants;
        if(w.commands && pages) ++s.mixed_wins;
        s.wait_command_ps=checked_add(s.wait_command_ps,wc);
        s.wait_data_ps=checked_add(s.wait_data_ps,wd);
        s.max_wait_ps=std::max(s.max_wait_ps,wait);
        w.consecutive=w.last==kind?w.consecutive+1:1;
        s.max_consecutive=std::max(s.max_consecutive,w.consecutive);
        if(statistics_sink_) {
            const auto policy=config_.core_link.arbitration;
            statistics_sink_->observe(StatCoreLinkGrant{events_.now(),key.first,key.second,ticket,
                cmd?"command":"data",w.last==WireClass::None?"none":w.last==WireClass::Command?"command":"data",
                policy==CoreArbitration::CommandFirst?"command_first":
                policy==CoreArbitration::DataFirst?"data_first":"round_robin",
                w.commands,pages,duration,wc,wd});
        }
    }
    w.source=key.second;
    w.last=kind;
    w.program=program;
    w.owner=ticket;
    w.start=events_.now();
}

void DeviceDriver::release_wire(CoreLinkKey key,WireClass kind,std::uint64_t ticket) {
    auto& w=(kind==WireClass::Data && !config_.shared_wire()?data_wires_:wires_).at(physical_key(key));
    if(w.owner!=ticket || w.last!=kind || w.source!=key.second)
        throw std::logic_error("stale shared wire completion");
    const auto duration=events_.now().value-w.start.value;
    const bool cmd=kind==WireClass::Command;
    auto& busy=cmd?w.completed.command:w.completed.data;
    busy=checked_add(busy,duration);
    if(config_.grouped()) {
        auto& own=w.service[key.second];
        (cmd?own.command:own.data)+=duration;
        auto& totals=stats_.tsv_groups.at(physical_key(key));
        (cmd?totals.command:totals.data).busy_ps=busy;
    }
    if(config_.shared_wire()) {
        auto& totals=stats_.shared_wires.at(key);
        (cmd?totals.command:totals.data).busy_ps+=duration;
    }
    if(w.program) w.completed.program=checked_add(w.completed.program,duration);
    w.owner=0;
}
} // namespace hbf_eventlab
