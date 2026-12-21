#include "hbf_eventlab/runtime/device_driver.hpp"
#include <algorithm>

namespace hbf_eventlab {
// Source selection is a probe. Only actual grants advance a cursor.
std::uint32_t DeviceDriver::choose_source(const Sources& sources,std::optional<std::uint32_t> last) const {
    if(sources.empty()) throw std::logic_error("empty TSV arbitration");
    if(config_.tsv.scheduler==TransferScheduler::Fcfs)
        return std::min_element(sources.begin(),sources.end(),
            [](const auto& a,const auto& b){return a.second<b.second;})->first;
    const auto next=last?sources.upper_bound(*last):sources.begin();
    return (next==sources.end()?sources.begin():next)->first;
}

// Separate data wires retain the 3D Arrival-phase callback. An idle source
// completing the last packet must also wake any other source in its group.
void DeviceDriver::request_tsv_data(CoreLinkKey source) {
    const auto key=physical_key(source);
    auto& w=data_wires_[key];
    if(w.owner || w.scheduled) return;
    for(auto it=core_links_.lower_bound({key.first,0});it!=core_links_.end() && it->first.first==key.first;++it) {
        if(physical_key(it->first)!=key || !it->second.eligible()) continue;
        w.scheduled=true;
        schedule(events_.now(),EventPhase::Arrival,[this,key] {
            auto& wire=data_wires_.at(key);
            wire.scheduled=false;
            select_tsv_data(key,wire);
        });
        break;
    }
}

void DeviceDriver::select_tsv_data(TsvGroupKey key,Wire& w) {
    Sources sources;
    w.pages=0;
    for(auto it=core_links_.lower_bound({key.first,0});it!=core_links_.end() && it->first.first==key.first;++it) {
        if(physical_key(it->first)!=key || !it->second.eligible()) continue;
        sources.emplace(it->first.second,it->second.oldest());
        w.pages+=it->second.eligible();
    }
    w.data_sources=sources.size();
    if(sources.empty()) return;
    const auto policy=config_.core_link.arbitration;
    if(!w.commands || policy==CoreArbitration::DataFirst ||
       (policy==CoreArbitration::RoundRobin && w.last==WireClass::Command))
        grant_transfer({key.first,choose_source(sources,w.last_data)});
}

void DeviceDriver::record_tsv(CoreLinkKey key,Wire& w,WireClass kind,std::uint64_t ticket,
                              WireClock clock,std::uint64_t duration) {
    const bool cmd=kind==WireClass::Command;
    auto& cursor=cmd?w.last_command:w.last_data;
    auto& run=cmd?w.command_run:w.data_run;
    run=cursor==key.second?run+1:1;
    cursor=key.second;
    const auto n=cmd?w.command_sources:w.data_sources;
    const auto now=wire_clock(key,kind);
    const auto sc=now.own_command-clock.own_command,sd=now.own_data-clock.own_data;
    const auto xc=now.command-clock.command-sc,xd=now.data-clock.data-sd;
    const auto group=physical_key(key);
    auto& totals=stats_.tsv_groups[group];
    auto& s=cmd?totals.command:totals.data;
    ++s.grants;
    s.contested+=n>1;
    s.peak_channels=std::max(s.peak_channels,n);
    s.max_consecutive=std::max(s.max_consecutive,run);
    s.max_wait_ps=std::max(s.max_wait_ps,sc+sd+xc+xd);
    s.own_command_ps=checked_add(s.own_command_ps,sc);
    s.own_data_ps=checked_add(s.own_data_ps,sd);
    s.other_command_ps=checked_add(s.other_command_ps,xc);
    s.other_data_ps=checked_add(s.other_data_ps,xd);
    if(!cmd) {
        auto& bytes=totals.data_bytes[key.second];
        bytes=checked_add(bytes,dlu_bytes);
    }
    if(statistics_sink_) statistics_sink_->observe(StatTsvGrant{
        events_.now(),key.first,key.second,group.second,ticket,cmd,config_.shared_wire(),
        config_.tsv.scheduler==TransferScheduler::RoundRobin,n,duration,sc,sd,xc,xd});
}
} // namespace hbf_eventlab
