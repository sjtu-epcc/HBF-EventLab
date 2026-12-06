#include "hbf_eventlab/runtime/simulation_session.hpp"
#include <chrono>
#include <iostream>
#include <string>

using namespace hbf_eventlab;
namespace {
constexpr std::uint64_t group_bytes=16*dlu_bytes;
void require(bool condition,const char* reason) {
    if(!condition) throw std::runtime_error(reason);
}
struct Completions final:IStatisticsSink {
    std::map<GlobalRequestId,Tick> times;
    void observe(const StatisticsEvent& event) override {
        if(const auto* row=std::get_if<StatGlobalFinished>(&event)) {
            require(row->success,"detailed request failed");
            require(times.emplace(row->id,row->at).second,"duplicate detailed completion");
        }
    }
};
struct Outcome {
    std::map<GlobalRequestId,Tick> times;
    std::uint64_t wall_ns=0, events=0, fragments=0, segments=0, probe_senses=0, fallbacks=0;
    Tick end;
};
Outcome run(bool fast,bool observe,std::uint64_t rounds,bool one_bank) {
    SimulationConfiguration config;
    config.device.geometry={16,one_bank?1u:2u,one_bank?1u:2u,8,8,1};
    config.execution.ucie.speed_grade=UcieSpeedGrade::Grade2;
    config.host.writes=WriteCommandMode::Burst4096;
    config.host.max_resident_fragments=8*group_bytes/host_unit_bytes;
    Completions completed;
    SimulationSession session(resolve_configuration(config),observe?&completed:nullptr);
    Outcome out;
    const auto idle=[&] {
        const auto state=session.advance_until_yield();
        require(state.run.status==RunStatus::WaitingForInput && state.run.workload_success &&
                state.run.host.drained() && state.run.device.drained(),"session did not drain");
        session.advance_before(Tick{session.now().value+1});
    };
    const auto read=[&](std::uint64_t id,std::uint64_t address,std::uint64_t bytes) {
        GlobalRequest cmd{GlobalRequestId{id},Op::Read,GlobalByteAddress{address},bytes};
        cmd.not_before=session.now();
        cmd.expected_content=7;
        return cmd;
    };
    session.submit(GlobalRequest{GlobalRequestId{1},Op::Write,GlobalByteAddress{},8*group_bytes,7});
    if(fast) {
        require(!session.try_run_read_wave({read(2,0,1024),read(3,1024,1024)}),"busy device accepted fast read");
        require(session.host().results().size()==1,"rejected wave changed Host results");
    }
    idle();
    if(fast) {
        auto wrong=read(3,1024,1024);
        wrong.expected_content=8;
        const auto before=session.now();
        require(!session.try_run_read_wave({read(2,0,1024),wrong}),"wrong content accepted");
        require(session.now()==before && session.host().results().size()==1,"rejected plan modified the session");
    }
    const auto before=session.advance_before(session.now()).run.events;
    const auto wall=std::chrono::steady_clock::now();
    for(std::uint64_t i=0;i<rounds;++i) {
        std::vector<GlobalRequest> reads;
        for(std::uint64_t j=0;j<4;++j)
            reads.push_back(read(i*4+j+2,j*group_bytes,i%2?16384:group_bytes));
        if(fast) {
            const auto report=session.try_run_read_wave(reads);
            if(report) {
                for(const auto& member:report->reads)
                    require(out.times.emplace(member.result.id,member.at).second,"duplicate fast completion");
                out.fragments+=report->fragments;
                out.segments+=report->response_segments;
            } else {
                ++out.fallbacks;
                session.submit(reads);
            }
        } else {
            session.submit(reads);
        }
        idle();
    }
    out.wall_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now()-wall).count();
    const auto drained=session.advance_before(session.now());
    out.events=drained.run.events-before;
    // Next read must observe the mutated cache, and resolves its fast predecessor
    // through the normal Host dependency table.
    auto probe=read(rounds*4+2,3*group_bytes,1024);
    probe.after.push_back(GlobalRequestId{rounds*4+1});
    const auto senses=session.device().statistics().senses;
    session.submit(probe);
    idle();
    out.probe_senses=session.device().statistics().senses-senses;
    if(fast) require(session.host().results().size()==rounds*4+2,"missing native Host result after handoff");
    out.end=session.now();
    if(observe) {
        completed.times.erase(GlobalRequestId{1});
        completed.times.erase(probe.id);
        out.times=std::move(completed.times);
    }
    return out;
}
}
int main(int argc,char** argv) {
    try {
        const auto count=argc>1 ? std::stoull(argv[1]) : 4;
        const auto one_bank=argc==3 && std::string(argv[2])=="single-bank";
        require((argc<=2 || one_bank) && count && count<=128,
                "usage: hbf_eventlab_read_wave_bench [READ_ROUNDS, 1..128] [single-bank]");
        const auto detailed=run(false,true,count,one_bank);
        const auto fast=run(true,false,count,one_bank);
        require(fast.times.size()==(count-fast.fallbacks)*4 && detailed.end==fast.end,"native read-wave timing differs");
        for(const auto& [id,at]:fast.times)
            require(detailed.times.at(id)==at,"native read completion differs");
        require(one_bank || !fast.fallbacks,"validated multi-bank waves should all use the fast path");
        require(detailed.probe_senses==fast.probe_senses,"native follow-up cache behavior differs");
        require(fast.events<detailed.events,"fast path did not skip native events");
        const auto baseline=run(false,false,count,one_bank);
        require(baseline.end==fast.end,"timing differs without observer");
        std::cout<<"{\"reads\":"<<fast.times.size()<<",\"final_tick\":"<<fast.end.value
                 <<",\"detailed_wall_ns\":"<<baseline.wall_ns<<",\"fast_wall_ns\":"<<fast.wall_ns
                 <<",\"detailed_events\":"<<baseline.events<<",\"fast_events\":"<<fast.events
                 <<",\"fast_fragments\":"<<fast.fragments<<",\"response_segments\":"<<fast.segments
                 <<",\"followup_senses\":"<<fast.probe_senses<<",\"fallback_waves\":"<<fast.fallbacks<<"}\n";
        return 0;
    } catch(const std::exception& e) {
        std::cerr<<e.what()<<'\n';
        return 1;
    }
}
