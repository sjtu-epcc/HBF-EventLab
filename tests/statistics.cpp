#include "hbf_eventlab/runtime/simulation_runner.hpp"
#include "hbf_eventlab/policies/round_robin_interleaver.hpp"
#include "hbf_eventlab/statistics/collector.hpp"
#include <iostream>
#include "hbf_eventlab/statistics/event_stream.hpp"
#include <sstream>
using namespace hbf_eventlab;
namespace {
std::size_t checks=0;
void check(bool value,const char* why) {++checks;if(!value)throw std::runtime_error(why);}
template<class F> void rejects(F f) {bool bad=false;try{f();}catch(const std::logic_error&){bad=true;}check(bad,"invalid statistics usage rejected");}
StaticDeviceDescription profile(unsigned channels=1,unsigned pending=8,Tick deadline=Tick{10000000},unsigned mocs=256) {
    Geometry g{channels,1,1,8,4,1};return {g,{256,pending,false,true},{mocs,deadline,g.block_group_dlus()}};
}
GlobalRequest wr(std::uint64_t id,std::uint64_t a,std::uint64_t bytes=4096,Tick release={}) {
    GlobalRequest r{GlobalRequestId{id},Op::Write,GlobalByteAddress{a},bytes,1};r.not_before=release;return r;
}
GlobalRequest rd(std::uint64_t id,std::uint64_t a,std::uint64_t bytes=64,std::vector<GlobalRequestId> after={}) {
    GlobalRequest r{GlobalRequestId{id},Op::Read,GlobalByteAddress{a},bytes};r.after=std::move(after);return r;
}
struct Fixture {
    StatisticsCollector stats;EventQueue events;DeviceDriver device;RoundRobinInterleaver inter;
    HostDriver host;SimulationRunner runner;
    Fixture(HostConfiguration hc={},ExecutionConfiguration ec={},unsigned channels=1,unsigned pending=8,
            Tick deadline=Tick{10000000},unsigned mocs=256,bool enabled=true)
      :device(profile(channels,pending,deadline,mocs),ec,events),
       inter({},channels,device.description().geometry().channel_bytes()),host(device,events,inter,hc),runner(events,host,device) {
        if(enabled){device.set_statistics_sink(stats);host.set_statistics_sink(stats);}
    }
    RunReport run(const std::vector<GlobalRequest>& input,bool success=true) {
        host.load(input);host.start();auto r=runner.run();
        if(r.status!=RunStatus::Completed)std::cerr<<r.explanation<<'\n';
        check(r.status==RunStatus::Completed && r.workload_success==success,"closed loop expected outcome");
        check(r.host.drained()&&r.device.drained(),"closed loop drained");return r;
    }
};
void clock_boundaries() {
    HostConfiguration hc;hc.hints=ReadHintMode::AllRegular;
    ExecutionConfiguration c;c.clock.mode="independent_phase";c.clock.period=Tick{1711};
    c.read_dispatch.threshold=0;
    Fixture f(hc,c),plain(hc,c,1,8,Tick{10000000},256,false);
    const std::vector<GlobalRequest> input{wr(1,0),rd(2,0,4096,{GlobalRequestId{1}})};
    const auto r=f.run(input);
    check(plain.run(input).at==r.at,"clock statistics are observational");
    const auto clk=f.stats.summarize(r.at).clock;
    check(clk.acceptance_edges && clk.timers && clk.timer_ps==266*clk.timers,"sampled expiry");
    check(clk.margins==63 && clk.within_100ps<=clk.within_500ps && clk.within_500ps<=clk.within_1ns
          && clk.within_1ns<=clk.within_5ns && clk.within_5ns<=clk.within_10ns,"cumulative boundary margins");
    std::ostringstream out;f.stats.write_json(out,r.at,"Completed");
    check(out.str().find("\"timer_wait_ps\"")!=std::string::npos,"clock summary");
}
void boundaries() {
    HostConfiguration hc;hc.writes=WriteCommandMode::Burst4096;
    Fixture f(hc);auto r=f.run({wr(1,0,4096,Tick{1000}),rd(2,0,64,{GlobalRequestId{1}})});
    const auto& a=f.stats.attempts().begin()->second;
    const auto& ec=f.device.configuration();
    check(a.handoff==Tick{1000} && f.stats.globals().at(GlobalRequestId{1}).released==Tick{1000},"release excludes initial idle time");
    check(a.rx_arrival->value-a.handoff.value==ec.ucie.serialization(4112).value+ec.ucie.overhead.request_fixed_latency.value,"request serialization plus propagation");
    check(a.accepted==a.rx_arrival,"available ingress accepted at arrival");
    check(a.delivered.has_value() && a.assessed==a.delivered,"delivery and later-round Host feedback share Tick");
    const auto s=f.stats.summarize(r.at);
    const auto& latency=s.latency.at("write.attempt.success.accepted_response");
    check(latency.count==1 && latency.min==a.delivered->value-a.accepted->value,"burst counts one accepted response");
    check(s.logical_work.at(Op::Write).success==64 && s.attempts.at(Op::Write).success==1,"logical and attempt units differ");
    const auto& g=f.stats.globals().at(GlobalRequestId{1});
    check(g.finished==a.delivered && !g.remaining,"Global complete after all children");
    check(s.latency.at("write.logical.success.end_to_end").count==64,"fragment end-to-end sample count");
    check(s.latency.at("read.logical.success.initial_host_wait").min>=g.finished->value,"dependency wait included in Host wait");
}
void cross_global_burst() {
    HostConfiguration hc;hc.writes=WriteCommandMode::Burst4096;Fixture f(hc);
    auto r=f.run({wr(1,0,2048),wr(2,2048,2048,Tick{20000})});
    check(f.stats.attempts().size()==1,"one command shared by two Globals");
    const auto& a=f.stats.attempts().begin()->second;
    check(a.work.size()==64 && a.handoff==Tick{20000},"shared burst waits for last contributor release");
    const auto& g1=f.stats.globals().at(GlobalRequestId{1});const auto& g2=f.stats.globals().at(GlobalRequestId{2});
    check(g1.finished==g2.finished && g1.released==Tick{} && g2.released==Tick{20000},"distinct release same shared completion");
    const auto s=f.stats.summarize(r.at);
    const auto& l=s.latency.at("write.global.success.end_to_end");
    check(l.count==2 && l.max-l.min==20000,"Global latency uses own release");
    check(s.responses.at({Op::Write,0})==1,"shared response not duplicated");
    const auto& context=f.stats.dlu_contexts().begin()->second;
    check(f.stats.dlu_contexts().size()==1&&context.members.size()==1&&
          context.members.begin()->second==a.id,"one assembly context links shared burst attempt and both Globals");
}
void multi_channel() {
    Fixture f({}, {},2);auto r=f.run({wr(1,0,8192)});
    const auto& g=f.stats.globals().at(GlobalRequestId{1});Tick latest{},earliest{UINT64_MAX};std::set<ChannelId> channels;
    for(const auto& entry:f.stats.logical_work()) {
        const auto& w=entry.second;channels.insert(w.address.channel);
        if(latest<*w.finished)latest=*w.finished;if(*w.finished<earliest)earliest=*w.finished;
    }
    check(channels.size()==2 && earliest<latest && g.finished==latest,"Global uses latest logical result across channels");
    check(f.stats.summarize(r.at).logical_work.at(Op::Write).success==128,"original total counted once");
}
void pending_retry() {
    HostConfiguration hc;hc.max_open_dlus_per_channel=3;hc.pending_retry_delay=Tick{10000000};
    ExecutionConfiguration ec;ec.media_timing.program=Tick{3000000};Fixture f(hc,ec,1,1);
    auto r=f.run({wr(1,0),wr(2,32768)});auto s=f.stats.summarize(r.at);
    check(s.responses.at({Op::Write,4})>0 && s.retried_unit_attempts>0,"Pending errors and retries separate");
    check(s.logical_work.at(Op::Write).success==128 && s.logical_work.at(Op::Write).failed==0,"failed attempts can finish logically successful");
    bool retry=false;
    for(const auto& entry:f.stats.attempts()) {
        const auto& a=entry.second;
        if(a.unit_attempt>1) {retry=true;check(a.queued_at->value>0,"retry enqueue time renewed");
            for(auto id:a.work)check(f.stats.globals().at(f.stats.logical_work().at(id).parent).released==Tick{},"logical release never reset");}
        check(a.accepted && a.delivered && a.assessed,"even error commands have formal acceptance and delivery");
    }
    check(retry,"real retry observed");
    check(s.latency.at("write.attempt.failed.accepted_response").count==s.attempts.at(Op::Write).failed,"error latencies not mixed into success");
    check(f.stats.dlu_contexts().size()==2,"0x4 rejections create no extra Pending contexts");
    for(const auto& entry:f.stats.dlu_contexts())for(const auto& member:entry.second.members)
        check(f.stats.attempts().at(*member.second).status==0,"rejected attempt excluded from assembly membership");
}
void timeout_retry() {
    Fixture f({}, {},1,8,Tick{300000});
    auto r=f.run({wr(1,0,1024),wr(2,1024,3072,Tick{1000000})});auto s=f.stats.summarize(r.at);
    check(s.responses.at({Op::Write,5})>0 && s.retried_unit_attempts>0,"timeout attempts included");
    check(s.logical_work.at(Op::Write).success==64 && s.globals.at(Op::Write).success==2,"whole DLU retry does not duplicate work");
    check(f.stats.globals().at(GlobalRequestId{1}).released==Tick{} && f.stats.globals().at(GlobalRequestId{2}).released==Tick{1000000},"later original fragment retains original release");
    std::size_t expired=0,succeeded=0;std::set<LogicalWorkId> timeout_work,retry_work;
    for(const auto& entry:f.stats.dlu_contexts()) {
        const auto& d=entry.second;const bool timeout=d.termination==DluTermination::AssemblyTimeout;
        expired+=timeout;succeeded+=d.termination==DluTermination::ProgramSuccess;
        for(const auto& member:d.members)for(auto id:f.stats.attempts().at(*member.second).work)
            (timeout?timeout_work:retry_work).insert(id);
    }
    check(expired>0&&succeeded==1&&!timeout_work.empty(),"real timeout has separate retired and successful context records");
    for(auto id:timeout_work)check(retry_work.count(id)==1,"new context retry still links original logical work");
}
void replay() {
    Fixture f;f.device.set_program_outcome([step=0](const auto& op)mutable {
        if((step==0&&op.physical.page==1)||(step==1&&op.physical.page==0)){++step;return ProgramOutcome::FailedReusable;}
        return ProgramOutcome::Success;
    });
    auto r=f.run({wr(1,0,8192)});const auto s=f.stats.summarize(r.at);
    check(s.responses.at({Op::Write,7})>0 && s.replay_attempts>0,"program failures and replay measured");
    check(f.host.statistics().replay_passes==2 && s.logical_work.at(Op::Write).success==128,"merged recovery retains original work count");
    std::set<std::uint64_t> passes;
    for(const auto& entry:f.stats.attempts())if(entry.second.replay) {
        const auto& a=entry.second;passes.insert(a.replay_pass);
        check(a.work.size()==a.command.size_bytes/64,"replay associated to full original footprint");
        for(auto id:a.work)check(f.stats.logical_work().count(id)==1 && id.value!=0,"replay has no fabricated zero-ID work");
    }
    check(passes.size()==2,"multiple passes remain one logical workload");
    check(s.latency.at("write.logical.success.end_to_end").count==128,"earlier successes not counted again by replay");
    std::size_t failed=0,replayed_contexts=0;
    for(const auto& entry:f.stats.dlu_contexts()) {
        const auto& d=entry.second;failed+=d.termination==DluTermination::ProgramFail;
        check(d.retired_at.has_value(),"recovery ends all contexts");
        bool replayed=false;for(const auto& member:d.members)replayed|=f.stats.attempts().at(*member.second).replay;
        replayed_contexts+=replayed;
    }
    check(failed==2&&replayed_contexts>0,"repeated program failures and replay contexts individually observable");
}
void unfinished_resume() {
    Fixture f;f.host.load({wr(1,0)});f.host.start();RunLimits limits;limits.max_tick=Tick{100};
    auto r=f.runner.run(limits);auto s=f.stats.summarize(r.at);
    check(r.status==RunStatus::LimitReached && s.globals.at(Op::Write).pending==1,"unfinished Global retained");
    check(s.attempts.at(Op::Write).pending==1 && !f.stats.attempts().begin()->second.rx_arrival,"link-only attempt retained");
    check(!s.latency.count("write.attempt.success.accepted_response")&&!s.latency.count("write.global.success.end_to_end"),"unfinished has no fabricated latency");
    r=f.runner.run();s=f.stats.summarize(r.at);
    check(r.workload_success && s.attempts.at(Op::Write).success==64 && s.globals.at(Op::Write).pending==0,"resume updates same records exactly once");
}
void ingress_wait() {
    HostConfiguration hc;hc.writes=WriteCommandMode::Burst4096;Fixture f(hc,{},1,8,Tick{10000000},1);
    auto r=f.run({wr(1,0),wr(2,32768)});bool blocked=false;
    for(const auto& entry:f.stats.attempts()) {const auto& a=entry.second;if(*a.rx_arrival<*a.accepted)blocked=true;}
    check(blocked && f.stats.summarize(r.at).latency.at("write.attempt.success.ingress_wait").max>0,"RX and MOCS acceptance are distinct");
}
void cancelled_future() {
    HostConfiguration hc;hc.max_timeout_retries=0;Fixture f(hc);
    auto read=rd(2,0,64,{GlobalRequestId{1}});read.not_before=Tick{2000000000000ULL};
    auto r=f.run({wr(1,0,64),read},false);const auto s=f.stats.summarize(r.at);
    const auto& g=f.stats.globals().at(GlobalRequestId{2});
    check(!g.released && g.finished && *g.finished<g.scheduled_release,"canceled-before-release explicit");
    check(s.globals.at(Op::Read).cancelled_before_release==1 && s.logical_work.at(Op::Read).cancelled_before_release==1,"canceled subset reported");
    check(!s.latency.count("read.global.failed.end_to_end"),"cancellation cannot create negative latency");
}
void mismatch() {
    Fixture f;auto read=rd(2,0,64,{GlobalRequestId{1}});read.expected_content=9;
    auto r=f.run({wr(1,0),read},false);auto s=f.stats.summarize(r.at);
    check(s.responses.at({Op::Read,0})==1 && s.attempts.at(Op::Read).success==1,"protocol result preserved");
    check(s.host_verification_failures==1 && s.logical_work.at(Op::Read).failed==1,"Host data mismatch separate");
}
void partial_future_cancel() {
    HostConfiguration hc;hc.max_timeout_retries=0;Fixture f(hc);
    // The later Global supplies the rest of block 0 AND page 0 of block 1.
    // Block 0 times out before that release; block 1 remains valid work.
    auto r=f.run({wr(1,0,64),wr(2,64,32768-64+4096,Tick{20000000})},false);
    const auto s=f.stats.summarize(r.at);const auto& g=f.stats.globals().at(GlobalRequestId{2});
    check(g.released==Tick{20000000} && g.finished && *g.released<*g.finished,"partially canceled Global still releases and completes remaining work");
    check(s.logical_work.at(Op::Write).cancelled_before_release==511 &&
          s.logical_work.at(Op::Write).success==64,"child cancellation not inferred from parent's final release state");
    check(s.latency.at("write.logical.failed.end_to_end").count==1,"only released failed fragment has a latency sample");
    check(s.latency.at("write.global.failed.end_to_end").count==2,"both released Globals have final failure times");
}
void backpressure() {
    StatisticsCollector stats;EventQueue events;DeviceDriver d(profile(),{},events);d.set_statistics_sink(stats);
    LocalTransaction tx{{CommandId{1},Op::Read,{0,LocalByteAddress{0}},64},{}};
    const auto first=d.try_submit(tx,[](const auto&){});tx.command.id=CommandId{2};
    const auto blocked=d.try_submit(tx,[](const auto&){});
    check(first.disposition==HandoffDisposition::Taken && blocked.disposition==HandoffDisposition::NotTaken,"link backpressure baseline");
    check(stats.attempts().size()==1,"NotTaken creates no physical attempt record");
    events.run();auto s=stats.summarize(events.now());
    check(s.attempts.at(Op::Read).failed==1 && s.responses.at({Op::Read,7})==1,"Device-only measurement supports standalone users");
}
void observational() {
    for(const auto& name:{"fcfs","fill_open"}) {
        HostConfiguration c;c.send_policy=name;
        Fixture on(c),off(c, {},1,8,Tick{10000000},256,false);
        auto read=rd(2,0,4096,{GlobalRequestId{1}});read.not_before=Tick{10000};
        const std::vector<GlobalRequest> input{wr(1,0,4096,Tick{5000}),read};
        const auto a=on.run(input),b=off.run(input);
        check(a.at==b.at && a.events==b.events,"statistics add no events or simulated latency");
        check(on.device.statistics().programs==off.device.statistics().programs &&
              on.device.statistics().cache_hits==off.device.statistics().cache_hits &&
              on.host.statistics().handed==off.host.statistics().handed,"no behavior changes with collection");
        check(off.stats.attempts().empty(),"disabled collection stores no history");
    }
}
void event_time() {
    StatisticsCollector s;
    s.observe(StatAttemptStarted{TransferAttemptId{1},{CommandId{1},Op::Read,{0,LocalByteAddress{}},64},Tick{10}});
    s.observe(StatAttemptAdvanced{TransferAttemptId{1},AttemptMilestone::RxArrival,Tick{15}});
    s.observe(StatAttemptAdvanced{TransferAttemptId{1},AttemptMilestone::Accepted,Tick{20}});
    s.observe(StatAttemptDelivered{TransferAttemptId{1},Tick{40},Op::Read,7});
    s.observe(StatAttemptAssessed{TransferAttemptId{1},Tick{100},false});
    const auto summary=s.summarize(Tick{1000});
    check(summary.latency.at("read.attempt.failed.accepted_response").mean==20,"delivery time not Host observation or snapshot time");
    check(summary.latency.at("read.attempt.failed.handoff_response").max==30,"transport time not callback execution time");
    rejects([&]{s.observe(StatAttemptAdvanced{TransferAttemptId{1},AttemptMilestone::Accepted,Tick{25}});});
    rejects([&]{s.summarize(Tick{99});});
}
void zero_and_status() {
    StatisticsCollector s;
    for(std::uint64_t i=1;i<=2;++i) {
        const auto op=i==1?Op::Read:Op::Write;const TransferAttemptId id{i};
        s.observe(StatAttemptStarted{id,{CommandId{i},op,{0,LocalByteAddress{}},64},Tick{}});
        s.observe(StatAttemptAdvanced{id,AttemptMilestone::RxArrival,Tick{}});
        s.observe(StatAttemptAdvanced{id,AttemptMilestone::Accepted,Tick{}});
        s.observe(StatAttemptDelivered{id,Tick{},op,2});
    }
    auto result=s.summarize(Tick{});
    check(result.responses.size()==2,"same numeric status separated by operation");
    check(result.latency.at("read.attempt.failed.accepted_response").count==1 &&
          result.latency.at("write.attempt.failed.accepted_response").max==0,"valid zero latency distinct from missing");
}
void guards_empty() {
    Fixture f;f.run({});auto summary=f.stats.summarize(f.events.now());
    check(summary.attempts.at(Op::Read).total==0 && summary.latency.empty(),"empty workload produces no artificial samples");
    rejects([&]{f.host.set_statistics_sink(f.stats);});rejects([&]{f.device.set_statistics_sink(f.stats);});
    std::ostringstream out;f.stats.write_json(out,f.events.now(),"a\"b\nc");
    check(out.str().find("a\\\"b\\nc")==std::string::npos && out.str().find("a\\\"b\\u000ac")!=std::string::npos,"JSON quotes and control characters escaped");
}
void bank_lifetime() {
    HostConfiguration hc;hc.writes=WriteCommandMode::Burst4096;Fixture f(hc);
    f.run({wr(1,0),rd(2,0,64,{GlobalRequestId{1}})});
    const auto& ops=f.stats.bank_operations();check(ops.size()==3,"erase, program and sense observed");
    std::map<MediaOperationKind,std::uint64_t> duration;
    Tick previous{};
    for(const auto& entry:ops) {
        const auto& op=entry.second;
        check(op.completed_at&&!(op.issued_at<previous),"one Bank serial and every operation completed");
        check(op.target.channel==0&&op.target.die==0&&op.target.bank==0,"physical Bank identity retained");
        duration[op.kind]+=op.completed_at->value-op.issued_at.value;previous=*op.completed_at;
    }
    const auto& t=f.device.configuration().media_timing;
    check(duration[MediaOperationKind::Erase]==t.erase.value&&duration[MediaOperationKind::Program]==t.program.value&&
          duration[MediaOperationKind::Read]==t.sense.value,"Bank service durations equal executed media operations");
    std::ostringstream json;f.stats.write_json(json,f.events.now(),"Completed");
    check(json.str().find("\"bank_operations\":[{")!=std::string::npos&&json.str().find("\"kind\":\"sense\"")!=std::string::npos,
          "bank lifecycle exported through unified JSON");
}
void bank_limit() {
    HostConfiguration hc;hc.writes=WriteCommandMode::Burst4096;Fixture f(hc);
    f.host.load({wr(1,0)});f.host.start();RunLimits limits;limits.max_tick=Tick{1000000};
    auto limited=f.runner.run(limits);
    check(limited.status==RunStatus::LimitReached&&f.stats.bank_operations().size()==1,"limit leaves real erase in flight");
    const auto first=f.stats.bank_operations().begin()->first;
    check(!f.stats.bank_operations().at(first).completed_at,"limit does not fabricate Bank completion");
    std::ostringstream a,b;f.stats.write_json(a,limited.at,"LimitReached");f.stats.write_json(b,limited.at,"LimitReached");
    check(a.str()==b.str()&&a.str().find("\"completed_at\":null")!=std::string::npos,"repeat snapshot is observational");
    const auto done=f.runner.run();
    check(done.workload_success&&f.stats.bank_operations().size()==2&&f.stats.bank_operations().at(first).completed_at,
          "resume completes same erase identity then program");
}
void program_data_events() {
    ExecutionConfiguration ec;
    ec.core_data_link.mode=ec.program_data_link.mode=CoreLinkMode::SharedLink;
    ec.core_data_link.bandwidth_bytes_per_second=8000000000ULL;
    Fixture f({},ec);
    f.run({wr(1,0)});
    std::ostringstream lines,json;
    StatisticsEventStream stream(lines,128);
    const auto& events=f.stats.program_data_events();
    check(events.size()==4 && events[3].at.value-events[0].at.value==512000,"payload stages");
    for(const auto& e:events)stream.observe(e);
    stream.finish(f.events.now(),"Completed");
    f.stats.write_json(json,f.events.now(),"Completed");
    const auto s=f.stats.summarize(f.events.now()).program_data;
    check(s.pages==1 && s.bytes==4096 && s.observed_busy_ps==512000 && s.program_queued_ps==512000 && s.grants==1 &&
          lines.str().find("program-data-arrived")!=std::string::npos &&
          json.str().find("program_data_events")!=std::string::npos,"payload event export");
}
void sram_events() {
    ExecutionConfiguration ec;
    ec.sram.mode="shared";
    ec.sram.shared_bandwidth_bytes_per_second=64000000000ULL;
    ec.sram.fill_quantum_bytes=256;
    ec.sram.miss_return="readback";
    Fixture f({},ec);
    f.run({wr(1,0),rd(2,0,64,{GlobalRequestId{1}}),rd(3,0,64,{GlobalRequestId{2}})});
    std::ostringstream lines,json;
    StatisticsEventStream stream(lines,128);
    std::uint64_t end=0;
    unsigned n=0;
    for(const auto& e:f.stats.sram_grants()) {
        stream.observe(e);
        check(end<=e.at.value && e.ready.value<=e.at.value,"non-overlapping SRAM grants");
        check(e.write==(n<16) && e.readback==(n==16) && e.bytes==(n<16?256:64) &&
              e.offset==(n<16?n*256:0) && e.busy_ps==e.bytes*1000ULL/64,"segment and readback fields");
        end=e.at.value+e.busy_ps;
        ++n;
    }
    check(n==18,"one page, one readback, one hit");
    stream.finish(f.events.now(),"Completed");
    f.stats.write_json(json,f.events.now(),"Completed");
    check(lines.str().find("SramGrant")!=std::string::npos &&
          json.str().find("sram_grants")!=std::string::npos,"SRAM event export");
}
void ecc_buffer_events() {
    ExecutionConfiguration ec;
    ec.core_data_link.mode=CoreLinkMode::SharedLink;
    ec.core_data_link.bandwidth_bytes_per_second=8000000000ULL;
    ec.ecc.mode=EccMode::FixedDelay;
    ec.ecc.latency=Tick{512000};
    ec.bank_release=BankRelease::EccBufferHandoff;
    ec.ecc_buffer={EccBufferMode::Dedicated,EccScope::HostChannel,1,EccBufferRelease::FillStart};
    Fixture f({},ec);
    f.run({wr(1,0),rd(2,0,64,{GlobalRequestId{1}})});
    std::ostringstream lines,json;
    StatisticsEventStream stream(lines,128);
    std::vector<ReadStage> seen;
    for(auto& e:f.stats.read_stages()) {
        stream.observe(e);
        if(!e.buffer) continue;
        seen.push_back(e.stage);
        const auto& b=*e.buffer;
        check(b.capacity==1 && b.pool==0 && b.reserved==(seen.size()!=3) &&
              b.occupied==(seen.size()==2),"post-transition occupancy");
        if(e.stage==ReadStage::EccBufferArrived)
            check(e.at==f.stats.bank_operations().at(e.ticket).completed_at,"Bank release at arrival");
    }
    check(seen==std::vector<ReadStage>{ReadStage::EccBufferReserved,ReadStage::EccBufferArrived,
                                      ReadStage::EccBufferReleased},"buffer lifecycle");
    stream.finish(f.events.now(),"Completed");
    f.stats.write_json(json,f.events.now(),"Completed");
    for(auto& text:{lines.str(),json.str()})
        check(text.find("\"buffer_pool\":0")!=std::string::npos &&
              text.find("\"buffer_occupied\":1")!=std::string::npos &&
              text.find("ecc-buffer-released")!=std::string::npos,"ECC buffer exports");
}
void ecc_stages() {
    ExecutionConfiguration ec;
    ec.ecc={EccMode::EnginePool,EccScope::HostChannel,1,Tick{80000},Tick{20000},TransferScheduler::Fcfs};
    Fixture f({},ec);
    f.run({wr(1,0),rd(2,0,64,{GlobalRequestId{1}})});
    const auto& stages=f.stats.read_stages();
    std::ostringstream lines,json;
    StatisticsEventStream stream(lines,128);
    for(const auto& stage:stages) stream.observe(stage);
    stream.finish(f.events.now(),"Completed");
    f.stats.write_json(json,f.events.now(),"Completed");
    check(stages.size()==10 && stages[4].stage==ReadStage::EccReady &&
          stages[5].stage==ReadStage::EccStart && stages[5].ecc &&
          stages[6].stage==ReadStage::EccFinish && stages[7].stage==ReadStage::DataReady &&
          stages[6].at.value-stages[5].at.value==80000,"ECC stage order");
    for(auto& text:{lines.str(),json.str()})
        check(text.find("\"ecc_pool\":0")!=std::string::npos &&
              text.find("\"initiation_interval_ps\":20000")!=std::string::npos,"ECC exports");
}
void core_stages() {
    ExecutionConfiguration ec;
    ec.core_link.organization=CoreOrganization::Shared;
    ec.tsv={TsvMode::Grouped,TsvScope::CommandAndData,TransferScheduler::RoundRobin};
    ec.core_command_link.mode=CoreLinkMode::SharedLink;
    ec.core_command_link.sense_occupancy=Tick{16000};
    ec.core_command_link.pipeline_latency=Tick{20000};
    ec.core_data_link.mode=CoreLinkMode::SharedLink;
    ec.core_data_link.bandwidth_bytes_per_second=16000000000ULL;
    ec.core_data_link.pipeline_latency=Tick{20000};
    ec.cache_fill_latency=Tick{40000};
    ec.raw_pages_per_bank=1;
    ec.bank_release=BankRelease::RawBufferHandoff;
    Fixture f({},ec);
    f.run({wr(1,0),rd(2,0,64,{GlobalRequestId{1}})});
    const auto& stages=f.stats.read_stages();
    const std::vector<ReadStage> order{ReadStage::SenseFinish,ReadStage::TransferReady,
        ReadStage::TransferStart,ReadStage::TransferFinish,ReadStage::DataReady,ReadStage::FillStart,
        ReadStage::FillComplete};
    check(stages.size()==order.size(),"one full transfer");
    std::ostringstream lines,json;
    StatisticsEventStream stream(lines,128);
    const auto& tsv=f.stats.tsv_grants();
    check(tsv.size()==2 && tsv.front().command && !tsv.back().command &&
          tsv.back().wire_ps==256000 && tsv.back().eligible_channels==1,"TSV event scope");
    for(const auto& e:tsv) stream.observe(e);
    const auto& grants=f.stats.core_link_grants();
    check(grants.size()==2 && grants[0].selected_class=="command" && grants[1].selected_class=="data" &&
          grants[1].previous_class=="command" && grants[1].ticket==grants[0].ticket,"zero occupancy bypass");
    for(const auto& e:grants) stream.observe(e);
    const auto& commands=f.stats.core_commands();
    check(commands.size()==9,"three command stages for each operation");
    check(commands[3].kind==MediaOperationKind::Program && commands[3].at<commands[5].at &&
          f.stats.dlu_contexts().begin()->second.program_started_at==commands[5].at,
          "programming excludes command flight");
    for(std::size_t i=0;i<commands.size();++i) {
        const auto& e=commands[i];
        check(unsigned(e.stage)==i%3 && commands[i-i%3].ticket==e.ticket,"command stage order");
        if(e.stage==CommandStage::Arrived)
            check(f.stats.bank_operations().at(e.ticket).issued_at==e.at,"media follows arrival");
        stream.observe(e);
    }
    for(std::size_t i=0;i<order.size();++i) {
        auto& e=stages[i];
        check(e.ticket==stages.front().ticket && e.stage==order[i] && !e.channel && !e.core_channel,
              "stable transfer identity");
        stream.observe(e);
    }
    stream.finish(f.events.now(),"Completed");
    check(stages[2].candidates==1 && stages.back().at.value-stages[0].at.value==316000 &&
          f.stats.bank_operations().at(stages[0].ticket).completed_at==stages[0].at,"handoff precedes fill");
    f.stats.write_json(json,f.events.now(),"Completed");
    check(json.str().find("\"tsv_grants\":[{")!=std::string::npos &&
          lines.str().find("\"type\":\"TSVGrant\"")!=std::string::npos,"TSV grant exports");
    check(json.str().find("\"core_link_grants\":[{")!=std::string::npos &&
          lines.str().find("\"type\":\"CoreLinkGrant\"")!=std::string::npos,"wire grant exports");
    check(json.str().find("\"core_commands\":[{")!=std::string::npos &&
          lines.str().find("\"type\":\"CoreCommand\"")!=std::string::npos,"command stage exports");
    check(json.str().find("\"read_stages\":[{")!=std::string::npos &&
          lines.str().find("\"type\":\"ReadStage\"")!=std::string::npos,"read stage exports");
    for(auto stage:order) {
        auto name=read_stage_name(stage);
        check(lines.str().find(name)!=std::string::npos && json.str().find(name)!=std::string::npos,
              "stream and JSON stage");
    }
}
void bank_guards() {
    StatisticsCollector s;const PhysicalNandAddress a{0,0,0,0,0,0},b{0,0,1,0,0,0};
    rejects([&]{s.observe(StatBankOperationStarted{0,MediaOperationKind::Erase,a,Tick{10}});});
    s.observe(StatBankOperationStarted{1,MediaOperationKind::Erase,a,Tick{10}});
    rejects([&]{s.observe(StatBankOperationStarted{1,MediaOperationKind::Program,b,Tick{10}});});
    rejects([&]{s.observe(StatBankOperationStarted{2,MediaOperationKind::Program,a,Tick{10}});});
    s.observe(StatBankOperationStarted{2,MediaOperationKind::Program,b,Tick{10}});
    rejects([&]{s.observe(StatBankOperationFinished{1,Tick{9}});});
    rejects([&]{s.observe(StatBankOperationFinished{99,Tick{20}});});
    s.observe(StatBankOperationFinished{1,Tick{20}});
    rejects([&]{s.observe(StatBankOperationFinished{1,Tick{20}});});
    s.observe(StatBankOperationFinished{2,Tick{25}});
    s.observe(StatBankOperationStarted{3,MediaOperationKind::Read,a,Tick{25}});
    s.observe(StatBankOperationFinished{3,Tick{25}});
    rejects([&]{s.observe(StatBankOperationStarted{4,static_cast<MediaOperationKind>(99),a,Tick{25}});});
    check(s.bank_operations().size()==3,"different Banks may overlap; invalid observations do not create history");
    check(s.bank_operations().at(3).completed_at==Tick{25},"zero duration distinct from unfinished");
}
void stalled() {
    Fixture f;f.host.load({wr(1,4096)});f.host.start();auto r=f.runner.run();auto s=f.stats.summarize(r.at);
    check(r.status==RunStatus::Stalled && s.globals.at(Op::Write).pending==1 && s.attempts.at(Op::Write).total==0,"stalled logical work not silently lost");
    std::ostringstream out;f.stats.write_json(out,r.at,to_string(r.status));
    check(out.str().find("\"finished\":null")!=std::string::npos && out.str().find("Stalled")!=std::string::npos,"JSON retains missing times and stop reason");
}
} // namespace
int main(int argc,char** argv) {
    const std::map<std::string,void(*)()> tests{{"clock_boundaries",clock_boundaries},{"boundaries",boundaries},{"cross_global_burst",cross_global_burst},
        {"multi_channel",multi_channel},{"pending_retry",pending_retry},{"timeout_retry",timeout_retry},{"replay",replay},
        {"unfinished_resume",unfinished_resume},{"ingress_wait",ingress_wait},{"cancelled_future",cancelled_future},
        {"mismatch",mismatch},{"partial_future_cancel",partial_future_cancel},{"backpressure",backpressure},{"observational",observational},{"event_time",event_time},
        {"zero_and_status",zero_and_status},{"guards_empty",guards_empty},{"stalled",stalled},{"bank_lifetime",bank_lifetime},{"bank_limit",bank_limit},{"program_data_events",program_data_events},{"sram_events",sram_events},{"ecc_buffer_events",ecc_buffer_events},{"ecc_stages",ecc_stages},{"core_stages",core_stages},{"bank_guards",bank_guards}};
    try {if(argc!=2||!tests.count(argv[1]))throw std::invalid_argument("unknown test");
        tests.at(argv[1])();std::cout<<"PASS "<<argv[1]<<" ("<<checks<<" checks)\n";return 0;
    } catch(const std::exception& e){std::cerr<<"FAIL "<<(argc>1?argv[1]:"")<<": "<<e.what()<<'\n';return 1;}
}
