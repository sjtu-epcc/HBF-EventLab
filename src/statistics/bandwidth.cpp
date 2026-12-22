#include "hbf_eventlab/statistics/collector.hpp"
#include "hbf_eventlab/configuration/simulation_configuration.hpp"
#include <algorithm>
#include <set>

namespace hbf_eventlab {
BandwidthSummary StatisticsCollector::bandwidth(Tick begin,Tick end,const ResolvedSimulationConfiguration* config) const {
    if(end<begin)throw std::invalid_argument("bandwidth: reversed window");
    BandwidthSummary b;
    b.begin=begin;
    b.end=end;
    auto& bytes=b.bytes;
    for(auto key:{"host_read","host_write","ucie_read_payload","ucie_write_payload","sense",
                  "core_data","tsv_data","ecc_decode","sram_read","sram_fill","program","program_data"})
        bytes[key]=0;
    auto inside=[&](Tick t){return begin<t && !(end<t);};
    auto add=[&](const char* k,std::uint64_t n){bytes[k]=checked_add(bytes[k],n);};
    auto span=[&](Tick a,Tick z)->double {
        const auto left=std::max(a.value,begin.value),right=std::min(z.value,end.value);
        return right>left?double(right-left):0.;
    };
    for(const auto& item:globals_) {
        const auto& g=item.second;
        if(g.finished && inside(*g.finished) && g.result==LogicalResult::Success)
            add(g.op==Op::Read?"host_read":"host_write",g.bytes);
    }
    for(const auto& item:attempts_) {
        const auto& a=item.second;
        if(a.command.op==Op::Write && a.rx_arrival && inside(*a.rx_arrival))
            add("ucie_write_payload",a.command.size_bytes);
        if(a.command.op==Op::Read && a.delivered && inside(*a.delivered) && a.status &&
           valid_read_data(static_cast<ReadStatus>(*a.status)))add("ucie_read_payload",host_unit_bytes);
    }
    double bank_busy=0,tsv_busy=0,command_busy=0,read_busy=0,fill_busy=0;
    for(const auto& item:bank_operations_) {
        const auto& op=item.second;
        bank_busy+=span(op.issued_at,op.completed_at.value_or(end));
        if(op.kind==MediaOperationKind::Program && op.completed_at && inside(*op.completed_at))
            add("program",dlu_bytes);
    }
    std::set<std::tuple<ChannelId,std::uint32_t,std::uint32_t,std::uint64_t,PageId>> sensed;
    for(const auto& e:read_stages_) {
        if(!inside(e.at))continue;
        if(e.stage==ReadStage::SenseFinish) {
            add("sense",dlu_bytes);
            const auto& p=bank_operations_.at(e.ticket).target;
            sensed.emplace(p.channel,p.die,p.bank,p.block,p.page);
        } else if(e.stage==ReadStage::TransferFinish)add("core_data",dlu_bytes);
        else if(e.stage==ReadStage::EccFinish)add("ecc_decode",dlu_bytes);
    }
    for(const auto& e:program_data_)
        if(e.stage==ProgramDataStage::Arrived && inside(e.at))add("program_data",dlu_bytes);
    for(const auto& e:tsv_grants_) {
        const Tick done{checked_add(e.at.value,e.wire_ps)};
        (e.command?command_busy:tsv_busy)+=span(e.at,done);
        if(!e.command && inside(done))add("tsv_data",dlu_bytes);
    }
    for(const auto& e:sram_grants_) {
        const Tick done{checked_add(e.at.value,e.busy_ps)};
        (e.write?fill_busy:read_busy)+=span(e.at,done);
        if(inside(done))add(e.write?"sram_fill":"sram_read",e.bytes);
    }
    b.distinct_sensed_pages=sensed.size();
    if(bytes["host_read"])b.sense_per_host_read=double(bytes["sense"])/bytes["host_read"];
    if(!sensed.empty())b.sense_per_unique_page=double(bytes["sense"])/dlu_bytes/sensed.size();
    const double duration=double(end.value-begin.value);
    if(!duration)return b;
    for(const auto& entry:bytes)b.GBps[entry.first]=double(entry.second)*1000./duration;
    if(!config)return b;
    const auto limits=bandwidth_limits(*config);
    const auto& c=config->values();
    const auto& g=c.device.geometry;
    const auto& t=c.device.topology;
    const auto& s=c.execution.sram;
    const double dies=double(g.host_channels)*g.dies_per_channel;
    const double banks=dies*g.banks_per_die;
    b.busy_fraction["bank"]=bank_busy/duration/banks;
    if(c.execution.grouped()) {
        const double available=double(duration)*g.host_channels*t.tsv_groups_per_ucie;
        if(c.execution.shared_wire())b.busy_fraction["tsv"]=(command_busy+tsv_busy)/available;
        else {
            b.busy_fraction["tsv_data"]=tsv_busy/available;
            if(c.execution.grouped_commands())b.busy_fraction["tsv_command"]=command_busy/available;
        }
    }
    if(s.enabled()) {
        const double pools=s.scope=="bank"?banks:s.scope=="die"?dies:
            s.scope=="core_channel"?double(g.host_channels)*t.core_channels_per_ucie:g.host_channels;
        if(s.mode=="shared")b.busy_fraction["sram_shared"]=(read_busy+fill_busy)/duration/pools/s.shared_ports;
        else {
            b.busy_fraction["sram_read"]=read_busy/duration/pools/s.read_ports;
            b.busy_fraction["sram_fill"]=fill_busy/duration/pools/s.write_ports;
        }
    }
    for(const auto& item:b.GBps) {
        if(item.first=="tsv_data" && !c.execution.grouped())continue;
        const auto peak=limits.per_channel.find(item.first=="tsv_data"?"core_data_after_tsv":item.first);
        if(peak!=limits.per_channel.end() && peak->second)
            b.rate_over_peak[item.first]=item.second/(*peak->second*g.host_channels);
    }
    return b;
}
} // namespace hbf_eventlab
