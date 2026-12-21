#include "hbf_eventlab/configuration/simulation_configuration.hpp"
#include "hbf_eventlab/policies/round_robin_interleaver.hpp"
#include <iostream>
#include <sstream>
using namespace hbf_eventlab;
namespace {
std::size_t checks=0;
void check(bool b,const char* why){++checks;if(!b)throw std::runtime_error(why);}
template<class F> void rejects(F f,const std::string& text="") {
    bool bad=false;try{f();}catch(const std::exception& e){bad=text.empty()||std::string(e.what()).find(text)!=std::string::npos;}
    check(bad,"expected configuration diagnostic");
}
SimulationConfiguration parse(const std::string& text) {std::istringstream in(text);return read_configuration(in,"test.ini");}
GlobalRequest write(std::uint64_t bytes=4096){return {GlobalRequestId{1},Op::Write,GlobalByteAddress{},bytes,1};}
GlobalRequest read(){return {GlobalRequestId{1},Op::Read,GlobalByteAddress{},64};}
struct Result {RunReport report;HostStatistics host;DeviceStatistics device;};
Result run(SimulationConfiguration c,const std::vector<GlobalRequest>& input) {
    const auto resolved=resolve_configuration(std::move(c));const auto& v=resolved.values();
    EventQueue events;DeviceDriver device(resolved.description(),v.execution,events);
    RoundRobinInterleaver inter(v.address.global_base,v.device.geometry.host_channels,v.device.geometry.channel_bytes(),v.address.interleave_bytes);
    HostDriver host(device,events,inter,v.host);device.set_program_outcome(make_program_outcome(v.faults));
    host.load(input);host.start();SimulationRunner runner(events,host,device);
    return {runner.run(v.run),host.statistics(),device.statistics()};
}
SimulationConfiguration one_channel() {SimulationConfiguration c;c.device.geometry.host_channels=1;return c;}
void defaults(){
    const auto r=resolve_configuration({});const auto& c=r.values();
    check(c.host.send_policy=="fcfs","FCFS is the default Host policy");
    check(c.device.selected.zone_size_dlus==8&&c.device.topology.die_to_core_channel==std::vector<std::uint32_t>{0},"automatic values resolved");
    check(c.execution.ucie.effective_gbytes_per_second()==48&&c.device.capabilities.mocs_supported==256,"baseline retained");
    check(r.description().geometry().channel_bytes()==131072,"derived channel capacity");
    check(c.execution.bank_cache_pages_per_bank==2,"default OCP BankCache capacity");
}
void parse_override(){
    auto c=parse("# comment\n[device.capabilities]\nmocs_supported=1024\n[device.selected]\nmocs_selected=512\n[host]\nmax_open_dlus_per_channel=7\n");
    apply_configuration_override(c,"device.selected.mocs_selected","0x100");
    const auto r=resolve_configuration(c);
    check(r.description().configuration().mocs_selected==256&&r.values().host.max_open_dlus_per_channel==7,"explicit override preserves other file values");
}
void bank_cache_configuration(){
    auto c=parse("[execution.bank_cache]\npages_per_bank=4\n");
    check(resolve_configuration(c).values().execution.bank_cache_pages_per_bank==4,"configured BankCache page count");
    check(c.execution.cache_allocation==CacheAllocation::EarlyEviction,"default early eviction");
    rejects([&]{apply_configuration_override(c,"execution.bank_cache.allocation","guess");},"allocation");
    apply_configuration_override(c,"execution.bank_cache.allocation","early_reservation");
    apply_configuration_override(c,"execution.bank_cache.pages_per_bank","8");
    std::ostringstream effective;
    write_effective_configuration(effective,resolve_configuration(c));
    check(resolve_configuration(parse(effective.str())).values().execution.bank_cache_pages_per_bank==8,
          "BankCache override survives effective config roundtrip");
    check(parse(effective.str()).execution.cache_allocation==CacheAllocation::EarlyReservation,"allocation roundtrip");
    check(!c.execution.raw_pages_per_bank && !c.execution.read_transfer.value &&
          c.execution.bank_release==BankRelease::FillComplete,"reference read pipeline");
    auto extended=parse("[execution.core_data_link]\nmode=shared_link\nbandwidth_bytes_per_second=16000000000\n"
                        "pipeline_latency_ps=20000\nscheduler=round_robin\n[execution.bank_cache]\n"
                        "allocation_timing=sense_start\nvictim_hit_closure=transfer_start\n[execution.cache_fill]\nlatency_ps=40000\n");
    std::ostringstream settings;
    write_effective_configuration(settings,resolve_configuration(extended));
    const auto e=parse(settings.str()).execution;
    check(e.core_data_link.serialization()==Tick{256000} && e.core_data_link.pipeline_latency==Tick{20000} &&
          e.core_data_link.scheduler==TransferScheduler::RoundRobin && e.cache_fill_latency==Tick{40000} &&
          e.closure()==HitClosure::TransferStart && e.link_mode()==CoreLinkMode::SharedLink,"shared link roundtrip");
    auto command=parse("[execution.core_command_link]\nmode=shared_link\nsense_occupancy_ps=16000\n"
                       "program_occupancy_ps=12000\nerase_occupancy_ps=8000\npipeline_latency_ps=20000\n");
    std::ostringstream saved;
    write_effective_configuration(saved,resolve_configuration(command));
    check(!command.execution.shared_wire(),"legacy command mode uses separate wires");
    for(auto both:{extended,command}) {
        apply_configuration_override(both,"execution.core_link.organization","shared");
        rejects([&]{resolve_configuration(both);},"execution.core_link");
    }
    auto shared=extended;
    shared.execution.core_command_link=command.execution.core_command_link;
    apply_configuration_override(shared,"execution.core_link.organization","shared");
    apply_configuration_override(shared,"execution.core_link.arbitration","data_first");
    std::ostringstream combined;
    write_effective_configuration(combined,resolve_configuration(shared));
    const auto restored=parse(combined.str()).execution;
    check(restored.shared_wire() && restored.core_link.arbitration==CoreArbitration::DataFirst,"shared wire roundtrip");
    auto payload=shared;
    apply_configuration_override(payload,"execution.program_data_link.mode","shared_link");
    std::ostringstream data;
    write_effective_configuration(data,resolve_configuration(payload));
    check(parse(data.str()).execution.shared_program_data(),"program link roundtrip");
    for(const auto* invalid:{"mode=auto","mode=ideal\ntransfer_ps=1","mode=shared_link",
                             "mode=fixed_delay\ntransfer_ps=18446744073709551615"})
        rejects([&]{resolve_configuration(parse(std::string("[execution.program_data_link]\n")+invalid+"\n"));},"execution.");
    auto ecc=shared;
    apply_configuration_override(ecc,"execution.ecc.mode","engine_pool");
    rejects([&]{resolve_configuration(ecc);},"execution.ecc");
    apply_configuration_override(ecc,"execution.ecc.latency_ps","80000");
    apply_configuration_override(ecc,"execution.ecc.initiation_interval_ps","80001");
    rejects([&]{resolve_configuration(ecc);},"execution.ecc");
    apply_configuration_override(ecc,"execution.ecc.initiation_interval_ps","20000");
    apply_configuration_override(ecc,"execution.ecc.scope","core_channel");
    apply_configuration_override(ecc,"execution.ecc.scheduler","round_robin");
    apply_configuration_override(ecc,"execution.ecc.engines","2");
    std::ostringstream ecc_saved;
    write_effective_configuration(ecc_saved,resolve_configuration(ecc));
    const auto decoder=parse(ecc_saved.str()).execution.ecc;
    check(decoder.mode==EccMode::EnginePool && decoder.engines==2 && decoder.latency.value==80000 &&
          decoder.initiation_interval.value==20000 && decoder.scope==EccScope::CoreChannel &&
          decoder.scheduler==TransferScheduler::RoundRobin,"ECC roundtrip");
    ecc.execution.ecc.scope=EccScope::TsvGroup;
    rejects([&]{resolve_configuration(ecc);},"execution.ecc");
    auto buffered=shared;
    apply_configuration_override(buffered,"execution.read_pipeline.bank_release","ecc_buffer_handoff");
    rejects([&]{resolve_configuration(buffered);},"execution.ecc_buffer");
    apply_configuration_override(buffered,"execution.ecc_buffer.mode","dedicated");
    rejects([&]{resolve_configuration(buffered);},"execution.ecc_buffer");
    apply_configuration_override(buffered,"execution.ecc_buffer.pages_per_pool","3");
    rejects([&]{resolve_configuration(buffered);},"execution.ecc_buffer");
    apply_configuration_override(buffered,"execution.ecc.mode","fixed_delay");
    apply_configuration_override(buffered,"execution.ecc.latency_ps","1000");
    apply_configuration_override(buffered,"execution.ecc_buffer.scope","core_channel");
    apply_configuration_override(buffered,"execution.ecc_buffer.release","fill_start");
    std::ostringstream buffer_saved;
    write_effective_configuration(buffer_saved,resolve_configuration(buffered));
    const auto parsed_buffer=parse(buffer_saved.str()).execution;
    check(parsed_buffer.bank_release==BankRelease::EccBufferHandoff &&
          parsed_buffer.ecc_buffer.mode==EccBufferMode::Dedicated && parsed_buffer.ecc_buffer.pages_per_pool==3 &&
          parsed_buffer.ecc_buffer.scope==EccScope::CoreChannel &&
          parsed_buffer.ecc_buffer.release==EccBufferRelease::FillStart,"ECC buffer roundtrip");
    buffered.execution.ecc_buffer.scope=EccScope::TsvGroup;
    rejects([&]{resolve_configuration(buffered);},"execution.ecc_buffer");
    buffered.execution.ecc_buffer.mode=EccBufferMode::Unlimited;
    rejects([&]{resolve_configuration(buffered);},"execution.ecc_buffer");
    auto grouped=shared;
    apply_configuration_override(grouped,"execution.tsv.mode","grouped");
    rejects([&]{resolve_configuration(grouped);},"execution.tsv");
    apply_configuration_override(grouped,"execution.tsv.scope","command_and_data");
    apply_configuration_override(grouped,"execution.tsv.scheduler","fcfs");
    apply_configuration_override(grouped,"device.topology.tsv_groups_per_ucie","1");
    apply_configuration_override(grouped,"device.topology.core_channel_to_tsv_group","[0]");
    std::ostringstream resolved;
    write_effective_configuration(resolved,resolve_configuration(grouped));
    const auto tsv=parse(resolved.str());
    check(tsv.execution.grouped_commands() && tsv.execution.tsv.scheduler==TransferScheduler::Fcfs &&
          tsv.device.topology.core_channel_to_tsv_group==std::vector<std::uint32_t>{0},"TSV roundtrip");
    for(auto routes:{"[1]","[0,0]"}) {
        auto bad=grouped;
        apply_configuration_override(bad,"device.topology.core_channel_to_tsv_group",routes);
        rejects([&]{resolve_configuration(bad);},"core_channel_to_tsv_group");
    }
    auto no_data=command;
    no_data.execution.tsv.mode=TsvMode::Grouped;
    rejects([&]{resolve_configuration(no_data);},"execution.tsv");
    auto no_cmd=extended;
    no_cmd.execution.tsv=grouped.execution.tsv;
    rejects([&]{resolve_configuration(no_cmd);},"execution.tsv");
    rejects([&]{apply_configuration_override(grouped,"execution.tsv.scheduler","unknown");},"scheduler");
    const Geometry four{1,4,2,8,4,1};
    CoreChannelTopologyConfiguration routes{4,{},2,{1,0,0,1}};
    const CoreChannelTopology mapped(four,routes);
    check(mapped.group(0)==1 && mapped.group(2)==0,"noncontiguous explicit groups");
    routes.core_channel_to_tsv_group={0,0,0,0};
    rejects([&]{routes.validate(four);},"unused");
    routes.core_channel_to_tsv_group.clear();
    check(routes.resolved_groups(four)==std::vector<std::uint32_t>{0,1,0,1},"modulo TSV routes");
    auto cmd=parse(saved.str()).execution.core_command_link;
    check(cmd.mode==CoreLinkMode::SharedLink && cmd.sense_occupancy==Tick{16000} &&
          cmd.program_occupancy==Tick{12000} && cmd.erase_occupancy==Tick{8000} &&
          cmd.pipeline_latency==Tick{20000},"command link roundtrip");
    for(auto mode:{"ideal","fixed_delay","auto"}) {
        auto bad=command;
        apply_configuration_override(bad,"execution.core_command_link.mode",mode);
        rejects([&]{resolve_configuration(bad);},"core_command_link");
    }
    apply_configuration_override(command,"execution.core_command_link.sense_occupancy_ps","18446744073709551615");
    rejects([&]{resolve_configuration(command);},"overflow");
    auto invalid=extended;
    apply_configuration_override(invalid,"execution.read_pipeline.transfer_ps","1");
    rejects([&]{resolve_configuration(invalid);},"transfer_ps");
    invalid=extended;
    apply_configuration_override(invalid,"execution.bank_cache.allocation_timing","data_ready");
    rejects([&]{resolve_configuration(invalid);},"victim_hit_closure");
    invalid=extended;
    apply_configuration_override(invalid,"execution.core_data_link.bandwidth_bytes_per_second","0");
    rejects([&]{resolve_configuration(invalid);},"bandwidth_bytes_per_second");
    invalid=extended;
    apply_configuration_override(invalid,"execution.cache_fill.latency_ps","18446744073709551615");
    rejects([&]{resolve_configuration(invalid);},"overflow");
    auto piped=c;
    apply_configuration_override(piped,"execution.bank_cache.allocation","late_allocation");
    rejects([&]{resolve_configuration(piped);},"raw_buffer.pages_per_bank");
    auto bad=c;
    apply_configuration_override(bad,"execution.read_pipeline.bank_release","raw_buffer_handoff");
    rejects([&]{resolve_configuration(bad);},"raw_buffer.pages_per_bank");
    rejects([&]{apply_configuration_override(bad,"execution.read_pipeline.bank_release","unknown");},"bank_release");
    rejects([&]{apply_configuration_override(bad,"execution.read_pipeline.transfer_ps","-1");},"transfer_ps");
    apply_configuration_override(piped,"execution.raw_buffer.pages_per_bank","2");
    apply_configuration_override(piped,"execution.read_pipeline.bank_release","raw_buffer_handoff");
    apply_configuration_override(piped,"execution.read_pipeline.transfer_ps","123");
    std::ostringstream out;
    write_effective_configuration(out,resolve_configuration(piped));
    const auto result=parse(out.str()).execution;
    check(result.cache_allocation==CacheAllocation::LateAllocation && result.raw_pages_per_bank==2 &&
          result.bank_release==BankRelease::RawBufferHandoff && result.read_transfer==Tick{123},"pipeline roundtrip");
    apply_configuration_override(c,"execution.bank_cache.pages_per_bank","0");
    rejects([&]{resolve_configuration(c);},"execution.bank_cache.pages_per_bank");
}
void parser_errors(){
    for(const auto& text:{"[host\n","[unknown]\n","[host]\nonsense=2\n","host.max_open_dlus_per_channel=2\n[host]\nmax_open_dlus_per_channel=3\n","[host]\nwrite_mode=\"unterminated\n","[host]\nwrite_mode=\"fragment64\" garbage\n","missing equals\n"})
        rejects([&]{parse(text);},"test.ini:");
}
void unknown_fields(){
    auto c=one_channel();
    for(const auto& key:{"execution.ucie.effective_gbytes_per_second","device.max_stack_height","host.typod_parameter","execution.read_dispatch.unused"})
        rejects([&]{apply_configuration_override(c,key,"48");},"unknown or derived-only");
}
void numeric(){
    auto c=one_channel();
    for(const auto& s:{"-1","+1","1.0","12oops","18446744073709551616",""})
        rejects([&]{apply_configuration_override(c,"address.interleave_bytes",s);},"address.interleave_bytes");
    rejects([&]{apply_configuration_override(c,"device.geometry.host_channels","4294967296");},"field range");
    rejects([&]{apply_configuration_override(c,"device.capabilities.write_burst","1");},"true or false");
    rejects([&]{apply_configuration_override(c,"device.topology.die_to_core_channel","[0,]");},"empty list");
    rejects([&]{apply_configuration_override(c,"device.topology.die_to_core_channel","[0,,1]");});
}
void grades(){
    for(unsigned n=1;n<=3;++n){
        auto c=one_channel();c.execution.ucie.speed_grade=static_cast<UcieSpeedGrade>(n);
        const auto& p=ucie_speed_profile(c.execution.ucie.speed_grade);
        c.device.geometry.host_channels=p.max_modules;c.device.geometry.dies_per_channel=p.max_stack_height;
        const auto r=resolve_configuration(c);
        const std::uint64_t expected[]={48,94,188};check(r.values().execution.ucie.effective_gbytes_per_second()==expected[n-1],"grade-derived rates");
        check(r.values().execution.ucie.serialization(64)==Tick{64000/expected[n-1]+(64000%expected[n-1]!=0)},"ceil service time");
    }
}
void grade_limits(){
    auto c=one_channel();c.device.geometry.host_channels=9;rejects([&]{resolve_configuration(c);},"module limit");
    c.device.geometry.host_channels=1;c.device.geometry.dies_per_channel=16;rejects([&]{resolve_configuration(c);},"stack limit");
    c.execution.ucie.speed_grade=UcieSpeedGrade::Grade2;(void)resolve_configuration(c);
    c.device.geometry.dies_per_channel=2;check(resolve_configuration(c).values().device.geometry.dies_per_channel==2,"grade does not force maximum population");
    c.execution.ucie.speed_grade=static_cast<UcieSpeedGrade>(4);rejects([&]{resolve_configuration(c);},"ucie_speed_grade");
}
void mocs_ranges(){
    for(auto n:{1u,256u,512u,1024u,16384u}){auto c=one_channel();c.device.capabilities.mocs_supported=n;c.device.selected.mocs_selected=n;(void)resolve_configuration(c);}
    for(auto n:{0u,2u,64u,255u,300u,32768u}){auto c=one_channel();c.device.selected.mocs_selected=n;rejects([&]{resolve_configuration(c);},"mocs");}
    auto c=one_channel();c.device.selected.mocs_selected=512;rejects([&]{resolve_configuration(c);},"mocs");
    c.device.capabilities.mocs_supported=1024;check(resolve_configuration(c).description().configuration().mocs_selected==512,"supported independent of selected");
}
void small_read(){
    auto c=one_channel();c.device.capabilities.write_burst=false;c.device.selected.mocs_selected=1;
    check(diagnose_workload(resolve_configuration(c),{read()}).empty(),"pure read has no write progress warning");
    const auto r=run(c,{read()});check(r.report.status==RunStatus::Completed&&r.host.responses==1,"single-credit read drains even without burst capability");
    check(r.device.senses==1&&r.report.device.drained(),"unwritten read executes and returns its normal status");
}
void small_write(){
    for(bool burst_cap:{false,true}){
        auto c=one_channel();c.device.capabilities.write_burst=burst_cap;c.device.selected.mocs_selected=1;c.host.max_timeout_retries=0;
        check(diagnose_workload(resolve_configuration(c),{write()}).size()==1,"actual mode determines warning, not capability");
        const auto r=run(c,{write()});check(r.report.status==RunStatus::Completed&&!r.report.workload_success,"legal overload reaches logical failure");
        check(r.host.assembly_timeout_errors>0&&r.device.programs==0&&r.report.device.drained(),"actual timeout, not input rejection or fake progress");
    }
}
void small_burst(){
    auto c=one_channel();c.device.selected.mocs_selected=1;c.host.writes=WriteCommandMode::Burst4096;
    check(diagnose_workload(resolve_configuration(c),{write()}).empty(),"one full burst needs one credit");
    const auto r=run(c,{write()});check(r.report.workload_success&&r.host.responses==1&&r.device.programs==1,"single-credit burst succeeds");
}
void capabilities(){
    auto c=one_channel();c.device.capabilities.read_burst=true;rejects([&]{resolve_configuration(c);},"read_burst");
    c.device.capabilities.read_burst=false;c.device.capabilities.write_burst=false;c.host.writes=WriteCommandMode::Burst4096;
    rejects([&]{resolve_configuration(c);},"requires");
}
void geometry(){
    auto c=one_channel();c.device.geometry.blocks_per_bank=0;rejects([&]{resolve_configuration(c);});
    c=one_channel();c.device.geometry.dies_per_channel=3;rejects([&]{resolve_configuration(c);});
    c=one_channel();c.device.geometry.blocks_per_bank=UINT64_MAX;rejects([&]{resolve_configuration(c);},"overflow");
    c=one_channel();c.device.selected.zone_size_dlus=3;rejects([&]{resolve_configuration(c);},"zone_size_dlus");
    rejects([&]{apply_configuration_override(c,"device.selected.zone_size_dlus","0");},"auto");
}
void topology(){
    auto c=one_channel();c.device.geometry.dies_per_channel=4;c.device.topology.core_channels_per_ucie=2;
    auto r=resolve_configuration(c);check(r.description().topology().die_to_core_channel==std::vector<std::uint32_t>({0,1,0,1}),"auto routing");
    c.device.topology.die_to_core_channel={1,1,0,0};r=resolve_configuration(c);
    EventQueue events;DeviceDriver d(r.description(),r.values().execution,events);
    check(d.topology().core_channel(0)==1&&d.topology().core_channel(3)==0,"configured route reaches actual device");
    c.device.topology.die_to_core_channel={0};rejects([&]{resolve_configuration(c);},"one entry per die");
    c.device.topology.die_to_core_channel={0,1,2,0};rejects([&]{resolve_configuration(c);},"index");
}
void capacity(){
    auto c=one_channel();c.device.geometry.blocks_per_bank=20;c.device.capacity_policy.max_hole_permille=100;
    const auto r=resolve_configuration(c);EventQueue events;DeviceDriver d(r.description(),r.values().execution,events);
    check(d.capacity_hole_limit(0)==2,"capacity policy reaches live coordinator");
    c.device.capacity_policy.max_hole_permille=1001;rejects([&]{resolve_configuration(c);},"permille");
}
void buffers(){
    auto c=one_channel();c.execution.buffers.ingress.payload_bytes=64;rejects([&]{resolve_configuration(c);},"largest advertised");
    c.device.capabilities.write_burst=false;(void)resolve_configuration(c);
    c.execution.buffers.egress.payload_bytes=63;rejects([&]{resolve_configuration(c);},"64B");
    c.execution.buffers.egress.payload_bytes=64;c.execution.buffers.ingress.entries=0;rejects([&]{resolve_configuration(c);},"ingress_entries");
}
void timing(){
    auto varied=parse("[execution.media_variation]\nsense_model=uniform\nsense_scope=per_operation\n"
                      "sense_half_range_ps=500\nseed=18446744073709551615\n");
    std::ostringstream out;write_effective_configuration(out,resolve_configuration(varied));
    const auto v=parse(out.str()).execution.media_variation;
    check(v.sense_model=="uniform" && v.sense_scope=="per_operation" &&
          v.sense_half_range.value==500 && v.seed==UINT64_MAX,"variation round trip");
    for(int i=0;i<5;++i) {
        auto bad=varied;
        auto& m=bad.execution.media_variation;
        if(i==0)m.sense_model="normal";
        if(i==1)m.sense_scope="per_bank";
        if(i==2)m.sense_model="fixed";
        if(i==3)m.sense_half_range=bad.execution.media_timing.sense;
        if(i==4)bad.execution.media_timing.sense=Tick{UINT64_MAX-499};
        rejects([&]{resolve_configuration(bad);},i==4?"overflow":"media_variation");
    }
    auto c=one_channel();c.host.writes=WriteCommandMode::Burst4096;c.execution.media_timing.program=Tick{100};
    const auto first=run(c,{write()});c.execution.media_timing.program=Tick{200};const auto second=run(c,{write()});
    check(second.report.at.value-first.report.at.value==100,"timing config changes actual completion time");
    c.execution.media_timing.program=Tick{};rejects([&]{resolve_configuration(c);},"program_ps");
    c.execution.media_timing.program=Tick{1};c.execution.ucie.overhead.request_control_bytes=0;rejects([&]{resolve_configuration(c);},"request_control_bytes");
    c.execution.ucie.overhead.request_control_bytes=UINT64_MAX;rejects([&]{resolve_configuration(c);},"overflow");
    c.execution.ucie.overhead.request_control_bytes=16;c.execution.ucie.overhead.request_fixed_latency=Tick{UINT64_MAX};
    rejects([&]{resolve_configuration(c);},"overflow");
}
void zeros(){
    auto c=one_channel();c.execution.read_dispatch.wait=Tick{};c.execution.read_dispatch.threshold=0;
    c.execution.ucie.overhead.request_fixed_latency=Tick{};c.execution.ucie.overhead.response_fixed_latency=Tick{};
    c.host.max_pending_retries=0;c.host.max_timeout_retries=0;c.host.max_replay_passes=0;c.host.pending_retry_delay=Tick{};c.host.retained_fragments=0;
    c.run.events={0,0,0};c.run.max_tick.reset();
    const auto r=run(c,{read()});check(r.report.status==RunStatus::Completed,"valid zero meanings retained");
    c.run.max_tick=Tick{};check(run(c,{read()}).report.status==RunStatus::LimitReached,"zero max Tick is not unlimited");
    c.host.max_pending_retries=1;rejects([&]{resolve_configuration(c);},"pending_delay_ps");
}
void policies(){
    auto config=one_channel();
    {
        auto cfg=config;
        apply_configuration_override(cfg,"execution.clock.mode","independent_phase");
        apply_configuration_override(cfg,"execution.clock.timer_resolution_ps","2000");
        const auto c=resolve_configuration(cfg).values().execution.clock;
        check(c.timer_wait(Tick{999000})==Tick{1000000} && c.timer_wait(Tick{1001000})==Tick{1002000},"timer resolution");
        cfg.execution.clock.period=Tick{};
        rejects([&]{resolve_configuration(cfg);},"clock");
        cfg.execution.clock.period=Tick{1000};cfg.execution.clock.same_edge="unknown";
        rejects([&]{resolve_configuration(cfg);},"clock");
    }
    check(config.execution.sense_order==SenseOrder::ReadyRound,"simulated GPU branch defaults to ready rounds");
    apply_configuration_override(config,"execution.nand_scheduler.sense_order","ready_round");
    check(resolve_configuration(config).values().execution.sense_order==SenseOrder::ReadyRound,"ready round selectable");
    rejects([&]{apply_configuration_override(config,"execution.nand_scheduler.sense_order","invalid");},"sense_order");
    for(const auto& name:{"fcfs","read_priority"}){
        auto c=one_channel();apply_configuration_override(c,"execution.nand_scheduler.policy",name);
        check(resolve_configuration(c).values().execution.nand_scheduler==name,"built-in NAND policies selectable");
    }
    for(const auto& name:{"fcfs","fill_open"}){
        auto c=one_channel();apply_configuration_override(c,"host.send_policy",name);
        check(resolve_configuration(c).values().host.send_policy==name,"built-in Host policies are selectable");
    }
    for(const auto& key:{"host.send_policy","execution.read_dispatch.policy","execution.nand_scheduler.policy","execution.ucie_scheduler.policy"}){
        auto c=one_channel();apply_configuration_override(c,key,"not_implemented");rejects([&]{resolve_configuration(c);},key);
    }
    auto c=one_channel();c.execution.read_dispatch.policy="custom";rejects([&]{resolve_configuration(c);},"unsupported policy");
}
void custom_policy(){
    auto c=resolve_configuration(one_channel());EventQueue events;
    DeviceDriver d(c.description(),c.values().execution,events,std::make_unique<FcfsNandPolicy>(),std::make_unique<FifoUciePolicy>(),std::make_unique<WindowDispatchPolicy>(Tick{7}));
    check(d.configuration().nand_scheduler=="custom"&&d.configuration().ucie_scheduler=="custom"&&d.configuration().read_dispatch.policy=="custom","injected implementations not mislabeled as configured defaults");
}
void address(){
    auto c=one_channel();c.address.global_base=GlobalByteAddress{4096};c.address.interleave_bytes=128;
    auto w=write();w.address=GlobalByteAddress{4096};check(run(c,{w}).report.workload_success,"global base removed once");
    c.address.global_base=GlobalByteAddress{1};rejects([&]{resolve_configuration(c);},"address");
    c.address.global_base={};c.address.interleave_bytes=0;rejects([&]{resolve_configuration(c);},"address");
    c.address.interleave_bytes=UINT64_MAX;rejects([&]{resolve_configuration(c);},"address");
}
void faults(){
    auto c=one_channel();c.faults.target.block=1;c.faults.fail_sequence={2,1};const auto r=resolve_configuration(c);
    auto f=make_program_outcome(r.values().faults);ProgramOperation op{};op.physical.page=2;
    check(f(op)==ProgramOutcome::Success,"other block does not consume fault sequence");
    op.logical.block=1;check(f(op)==ProgramOutcome::FailedReusable,"targeted root fault");op.physical.page=1;
    check(f(op)==ProgramOutcome::FailedReusable&&f(op)==ProgramOutcome::Success,"ordered one-shot sequence");
    c.faults.persistent_page=0;rejects([&]{resolve_configuration(c);},"OR");
    c.faults.fail_sequence={};c.faults.persistent_page=8;rejects([&]{resolve_configuration(c);},"outside geometry");
}
void roundtrip(){
    auto sc=parse("[execution.sram]\nmode=shared\nscope=core_channel\nshared_ports=2\n"
                  "shared_bandwidth_bytes_per_second=32000000000\nscheduler=round_robin\n"
                  "max_consecutive=8\nfill_quantum_bytes=256\nmiss_return=readback\n");
    std::ostringstream st;write_effective_configuration(st,resolve_configuration(sc));
    const auto sr=parse(st.str()).execution.sram;
    check(sr.mode=="shared" && sr.scope=="core_channel" && sr.shared_ports==2 && sr.max_consecutive==8 &&
          sr.scheduler=="round_robin" && sr.miss_return=="readback" && sr.serialization(true).value==8000,
          "finite SRAM roundtrip");
    for(auto field:{"mode=unknown","scheduler=bad","scope=bad","shared_ports=0","read_ports=2",
                    "fill_quantum_bytes=96","max_consecutive=0","shared_bandwidth_bytes_per_second=0","miss_return=bad"}) {
        auto invalid=sc;
        const std::string kv=field;
        apply_configuration_override(invalid,"execution.sram."+kv.substr(0,kv.find('=')),kv.substr(kv.find('=')+1));
        rejects([&]{resolve_configuration(invalid);},"sram");
    }
    auto refresh=parse("[host.refresh]\nmode=on_status\npolicy=deferred\nmax_active_tasks=2\nmax_defer_ps=123\n"
                       "[execution.ecc_fault]\nmode=scripted\nscript=ecc_faults.csv\nrefresh_effect=until_refresh\n");
    std::ostringstream refresh_ini;write_effective_configuration(refresh_ini,resolve_configuration(refresh));
    const auto round=parse(refresh_ini.str());
    check(round.host.refresh.mode=="on_status" && round.host.refresh.policy=="deferred" &&
          round.host.refresh.max_active_tasks==2 && round.host.refresh.max_defer.value==123 &&
          round.execution.ecc_fault.refresh_effect=="until_refresh","refresh roundtrip");
    for(int i=0;i<4;++i) {
        auto bad=refresh;
        if(i==0)bad.host.refresh.policy="unsafe";
        if(i==1)bad.host.refresh.mode="bad";
        if(i==2)bad.host.refresh.max_active_tasks=0;
        if(i==3)bad.execution.ecc_fault.refresh_effect="bad";
        rejects([&]{resolve_configuration(bad);},"refresh");
    }
    auto fault=parse("[execution.ecc_fault]\nmode=stable_random\nseed=7\nretry_ppm=123\n"
                     "[execution.read_retry]\nmode=host_managed\npage_protection=bounded_wait\nprotection_timeout_ps=456000\n[host.retry]\nmax_read_retries=8\n");
    std::ostringstream cfg;write_effective_configuration(cfg,resolve_configuration(fault));
    auto restored=parse(cfg.str());
    check(restored.execution.ecc_fault.retry_ppm==123 && restored.execution.ecc_fault.seed==7 &&
          restored.execution.read_retry.page_protection=="bounded_wait" &&
          restored.execution.read_retry.protection_timeout.value==456000 &&
          restored.host.max_read_retries==8 && restored.execution.read_retry.mode=="host_managed","fault roundtrip");
    for(int k=0;k<4;++k) {
        auto invalid=fault;
        if(k==0) invalid.execution.read_retry.mode="device_managed";
        if(k==1) invalid.execution.sense_order=SenseOrder::Accepted;
        if(k==2) invalid.execution.read_retry.protection_timeout=Tick{0};
        if(k==3) invalid.execution.read_retry.page_protection="unknown";
        rejects([&]{resolve_configuration(invalid);},"page_protection");
    }
    fault.execution.ecc_fault.cecc_ppm=1000000;
    rejects([&]{resolve_configuration(fault);},"ecc_fault");
    fault.execution.ecc_fault={};fault.execution.read_retry.page_protection="none";fault.execution.read_retry.mode="bad";
    rejects([&]{resolve_configuration(fault);},"read_retry");
    auto c=parse("\xEF\xBB\xBF[device]\nucie_speed_grade=2\n[device.geometry]\ndies_per_channel=4\n[host.retry]\nmax_pending_retries=7\n[output]\nstatistics_json=\"some folder/result.json\"\n[run]\nmax_tick_ps=none\n");
    std::ostringstream a;write_effective_configuration(a,resolve_configuration(c));
    std::ostringstream b;write_effective_configuration(b,resolve_configuration(parse(a.str())));
    check(a.str()==b.str(),"effective configuration roundtrip includes all fields and resolved values");
    check(a.str().find("effective_GBps_per_direction_per_module = 94")!=std::string::npos,"derived grade published");
}
void frozen(){
    auto c=one_channel();auto r=resolve_configuration(c);c.device.capabilities.max_pending_write_dlus=1;
    check(r.description().capabilities().max_pending_write_dlus==8,"resolved copy isolated from input mutations");
    check(r.values().device.selected.zone_size_dlus==8,"resolved geometry constants available");
}
void all_keys(){
    const auto c=resolve_configuration({});std::ostringstream exported;write_effective_configuration(exported,c);
    const auto p=parse(exported.str());
    std::ostringstream summary;write_configuration_summary(summary,resolve_configuration(p));
    check(summary.str().find("mocs_supported=256")!=std::string::npos&&summary.str().find("pending_limit=8")!=std::string::npos,"summary from actual values");
}
void default_equivalence(){
    auto a=one_channel();const auto r1=run(a,{write()});
    std::ostringstream out;write_effective_configuration(out,resolve_configuration(a));const auto r2=run(parse(out.str()),{write()});
    check(r1.report.at==r2.report.at&&r1.report.events==r2.report.events&&r1.host.responses==r2.host.responses,"configuration loading is observational");
}
}
int main(int argc,char**argv){
    const std::map<std::string,void(*)()> tests={{"defaults",defaults},{"parse_override",parse_override},{"parser_errors",parser_errors},{"bank_cache",bank_cache_configuration},
        {"unknown_fields",unknown_fields},{"numeric",numeric},{"grades",grades},{"grade_limits",grade_limits},{"mocs_ranges",mocs_ranges},
        {"small_read",small_read},{"small_write",small_write},{"small_burst",small_burst},{"capabilities",capabilities},{"geometry",geometry},
        {"topology",topology},{"capacity",capacity},{"buffers",buffers},{"timing",timing},{"zeros",zeros},{"policies",policies},
        {"custom_policy",custom_policy},{"address",address},{"faults",faults},{"roundtrip",roundtrip},{"frozen",frozen},
        {"all_keys",all_keys},{"default_equivalence",default_equivalence}};
    try{if(argc!=2||!tests.count(argv[1]))throw std::invalid_argument("unknown scenario");tests.at(argv[1])();std::cout<<"PASS configuration "<<argv[1]<<" checks="<<checks<<"\n";return 0;}
    catch(const std::exception& e){std::cerr<<"FAIL "<<(argc>1?argv[1]:"")<<": "<<e.what()<<"\n";return 1;}
}
