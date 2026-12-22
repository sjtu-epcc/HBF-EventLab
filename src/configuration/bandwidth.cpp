#include "hbf_eventlab/configuration/simulation_configuration.hpp"
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>

namespace hbf_eventlab {
BandwidthLimits bandwidth_limits(const ResolvedSimulationConfiguration& r) {
    const auto& c=r.values();
    const auto& e=c.execution;
    const auto& g=c.device.geometry;
    const auto& t=c.device.topology;
    // Count routed resources, not unconnected links or empty TSV groups.
    std::set<std::uint32_t> cores(t.die_to_core_channel.begin(),t.die_to_core_channel.end()), groups;
    for(auto k:cores) groups.insert(t.core_channel_to_tsv_group.at(k));
    const auto wires=e.grouped()?groups.size():cores.size();
    const double banks=double(g.banks_per_die)*g.dies_per_channel;
    BandwidthLimits b{};
    b.channels=g.host_channels;
    b.streaming_read_GBps=std::numeric_limits<double>::infinity();
    auto limit=[&](const std::string& name,auto count,auto ps,std::uint64_t bytes=dlu_bytes,bool constrain=true) {
        auto& rate=b.per_channel[name];
        if(!ps)return;
        rate=double(count)*double(bytes)*1000./double(ps);
        if(constrain && *rate<b.streaming_read_GBps) {
            b.read_bottleneck=name;
            b.streaming_read_GBps=*rate;
        }
    };
    const auto& u=e.ucie;
    b.per_channel["ucie_grade"]=double(u.effective_gbytes_per_second());
    b.read_request_ps=u.serialization(u.service_bytes(false,0));
    b.read_response_ps=u.serialization(u.service_bytes(true,host_unit_bytes));
    limit("ucie_read_request_equivalent",1,b.read_request_ps.value,host_unit_bytes);
    limit("ucie_read_payload",1,b.read_response_ps.value,host_unit_bytes);
    const auto write=c.host.writes==WriteCommandMode::Burst4096?dlu_bytes:host_unit_bytes;
    limit("ucie_write_payload",1,u.serialization(u.service_bytes(false,write)).value,write,false);
    limit("ucie_write_ack_equivalent",1,u.serialization(u.service_bytes(true,0)).value,write,false);
    limit("sense",banks,e.media_timing.sense.value);
    limit("program",banks,e.media_timing.program.value,dlu_bytes,false);
    const double command=double(e.core_command_link.sense_occupancy.value);
    const double data=e.link_mode()==CoreLinkMode::SharedLink?double(e.core_data_link.serialization().value):0;
    limit("sense_command_equivalent",e.grouped_commands()?groups.size():cores.size(),command);
    limit("core_data",cores.size(),data);
    limit("core_data_after_tsv",wires,data);
    if(e.shared_wire())limit("command_plus_data",wires,command+data);
    const auto& ecc=e.ecc;
    const auto pools=ecc.scope==EccScope::HostChannel?1:
        ecc.scope==EccScope::CoreChannel?cores.size():groups.size();
    limit("ecc_decode",double(pools)*ecc.engines,ecc.mode==EccMode::EnginePool?ecc.initiation_interval.value:0);
    const auto& s=e.sram;
    const double units=s.scope=="bank"?banks:s.scope=="die"?g.dies_per_channel:
                       s.scope=="core_channel"?double(cores.size()):1;
    const bool shared=s.mode=="shared";
    const double fill=s.enabled()?double(s.serialization(true).value)*(dlu_bytes/s.fill_quantum_bytes):0;
    const double read=s.enabled()?double(s.serialization(false).value):0;
    // One miss forwarded per page, other fragments consume read ports.
    const double reads=dlu_bytes/host_unit_bytes-(s.miss_return=="forward"?1:0);
    limit("sram_read",units*(shared?s.shared_ports:s.read_ports),read,host_unit_bytes,false);
    limit("sram_fill",units*(shared?s.shared_ports:s.write_ports),fill);
    if(shared)limit("sram_combined",units*s.shared_ports,fill+reads*read);
    else limit("sram_stream_read_equivalent",units*s.read_ports,reads*read);
    b.mocs_at_nominal_sense=b.streaming_read_GBps*double(e.media_timing.sense.value)/(1000.*host_unit_bytes);
    b.streaming_read_GBps*=b.channels;
    return b;
}

void write_bandwidth_report(std::ostream& out,const ResolvedSimulationConfiguration& r,const std::string& prefix) {
    const auto b=bandwidth_limits(r);
    std::ostringstream s;
    s.imbue(std::locale::classic());
    s<<std::setprecision(12)<<prefix<<"ucie_accounting="<<r.values().execution.ucie.accounting
     <<" read_request_ps="<<b.read_request_ps.value<<" read_response_ps="<<b.read_response_ps.value<<"\n"
     <<prefix<<"Resource rates (GB/s) per_channel aggregate\n";
    for(const auto& item:b.per_channel) {
        s<<prefix<<item.first<<" ";
        if(item.second)s<<*item.second<<" "<<*item.second*b.channels;
        else s<<"unbounded";
        s<<"\n";
    }
    s<<prefix<<"Streaming read ceiling (nominal, 64 B commands, one Sense per 4 KiB, balanced) GB/s = "
     <<b.streaming_read_GBps<<" limiting_resource="<<b.read_bottleneck<<"\n"
     <<prefix<<"MOCS/channel at nominal Sense lifetime = "<<b.mocs_at_nominal_sense
     <<" selected="<<r.values().device.selected.mocs_selected<<"\n";
    out<<s.str();
}
} // namespace hbf_eventlab
