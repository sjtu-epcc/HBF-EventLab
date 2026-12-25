#include "hbf_eventlab/gpu/page_controller.hpp"
#include "hbf_eventlab/gpu/page_interleaver.hpp"
#include "hbf_eventlab/runtime/device_driver.hpp"
#include <iostream>
using namespace hbf_eventlab;
void check(bool value,const char* message){if(!value)throw std::runtime_error(message);}
GpuTraceRequest request(std::uint64_t id,Op op,std::uint64_t address,std::uint64_t bytes=4096){
    GpuTraceRequest r;r.request={GlobalRequestId{id},op,GlobalByteAddress{address},bytes,1};
    if(op==Op::Read)r.request.expected_content=1;
    return r;
}
struct Fixture {
    EventQueue events;
    Geometry geometry{2,1,1,1,8,1};
    DeviceDriver device{{geometry,{256,8,false,true},{256,Tick{10000000},geometry.block_group_dlus()}},{},events};
    GpuPageInterleaver inter{2,geometry.channel_bytes()};
    HostDriver host;
    static HostConfiguration config(std::size_t budget,bool burst){HostConfiguration c;c.max_resident_fragments=budget;c.max_logical_fragments=0;if(burst)c.writes=WriteCommandMode::Burst4096;return c;}
    explicit Fixture(std::size_t budget=128,bool burst=false):host(device,events,inter,config(budget,burst)){}
    void start(GpuPageController& gpu){host.start_incremental();gpu.start();}
    void drain(GpuPageController& gpu){events.run();check(gpu.drained()&&host.activity().drained()&&device.activity().drained(),"actors did not drain");}
};
int main(int argc,char** argv){try{
    GpuControllerConfiguration grid;grid.issue_hz=1410000000;
    check(grid.issue_edge(Tick{710})==Tick{710} && grid.issue_edge(Tick{7092198})==Tick{7092199}
          && grid.issue_edge(Tick{1000000000001ULL})==Tick{1000000000710ULL},"absolute rational grid");
    std::string mode=argc==2?argv[1]:"";
    const bool burst=mode.rfind("burst_",0)==0;
    if(burst)mode=mode.substr(6);
    Fixture f(mode=="too_large"?63:64,burst);
    GpuControllerConfiguration config;config.issue_width=8;config.issue_limit=64;config.sector_requests=true;
    if (mode == "layout") {
        // Two stacks, two lanes each, four pages per lane.
        const GpuChannelLayout striped(16*4096, 2, 2, 0, 0);
        const GpuChannelLayout split(16*4096, 2, 2, 1, 1);
        const GpuChannelLayout mixed(16*4096, 2, 2, 0, 1);
        const GpuPageInterleaver contiguous(4, 4*4096, GpuPagePlacement::Contiguous);
        for (unsigned page = 0; page < 16; ++page) {
            check(striped.channel(page) == 2*(page%2) + (page/2)%2, "striped channel");
            check(split.channel(page) == page/4, "contiguous channel");
            check(mixed.channel(page) == 2*(page%2) + page/8, "mixed channel");
            const auto addr = contiguous.map(GlobalByteAddress{page*4096+7});
            check(addr.channel == page/4 && addr.local.value == (page%4)*4096+7, "local address");
        }
        check(split.channel(17, true) == 2, "route-all stripe");
        bool rejected = false;
        try { split.channel(16); } catch (const std::out_of_range&) { rejected = true; }
        check(rejected, "outside aperture");
        return 0;
    }
    if (mode == "masked_write") {
        auto masked = request(2, Op::Write, 4064, 32);
        for (unsigned bit = 96; bit < 128; ++bit) masked.byte_mask.set(bit);
        auto repeat = masked;
        repeat.request.id = GlobalRequestId{3};
        GpuPageController gpu(f.host, f.events, {
            request(1, Op::Write, 0, 4032), masked, repeat, request(4, Op::Write, 4032, 32)
        }, config);
        f.start(gpu);
        f.drain(gpu);
        check(gpu.success() && gpu.statistics().completed == 4 &&
              gpu.statistics().unique_write_bytes == 4096 && gpu.statistics().page_writes == 1,
              "overlapping masks must complete exactly one page");
        return 0;
    }
    if(mode=="recovery")f.device.set_program_outcome([failed=false](const ProgramOperation&)mutable{
        if(!failed){failed=true;return ProgramOutcome::FailedReusable;}return ProgramOutcome::Success;
    });
    std::vector<GpuTraceRequest> input;
    if(mode=="partial")input.push_back(request(1,Op::Write,0,32));
    else {input.push_back(request(1,Op::Write,0));input.push_back(request(2,Op::Write,4096));}
    GpuPageController gpu(f.host,f.events,input,config);f.start(gpu);
    if(mode=="too_large"){
        bool caught=false;try{f.events.run();}catch(const std::invalid_argument&){caught=true;}
        check(caught,"oversized page not rejected");check(f.host.results().empty(),"rejected page registered");
    }else{
        f.drain(gpu);
        if(mode=="partial")check(gpu.statistics().failed==1&&f.device.statistics().programs==0,"incomplete write fabricated");
        else{
            check(gpu.statistics().completed==2&&gpu.statistics().input_backpressure>0,"capacity rejection/retry not exercised");
            check(f.host.input_capacity().resident==0,"completed fragments not reclaimed");
            for(unsigned i=0;i<16;++i){auto r=request(3+i,Op::Read,i*32,32);r.request.not_before=f.events.now();gpu.enqueue(r);}
            f.drain(gpu);
            check(gpu.success()&&gpu.results().size()==18,"lost/duplicate GPU completion");
            check(gpu.statistics().page_reads==8&&gpu.statistics().mshr_hits==8&&
                  gpu.statistics().media_read_bytes==512,"32B sectors were not paired into 64B Host reads");
            check(f.host.results().size()==10,"backpressured input duplicated");
            if(mode=="cross_unit"){
                auto r=request(50,Op::Read,48,32);r.request.not_before=f.events.now();gpu.enqueue(r);
                f.drain(gpu);
                check(gpu.statistics().completed==19&&gpu.statistics().page_reads==10&&
                      gpu.statistics().media_read_bytes==640,"cross-unit read did not wait for both 64B results");
            }
            if(mode=="recovery")check(f.host.statistics().replay_passes==1,"recovery bypassed");
            if(mode=="streaming"){
                for(unsigned i=0;i<64;++i){auto r=request(100+i,Op::Read,32,32);r.request.not_before=f.events.now();gpu.enqueue(r);f.drain(gpu);}
                check(gpu.statistics().completed==82&&f.host.input_capacity().resident==0,"streaming did not reclaim");
            }
            if(mode=="retire_history"){
                auto r=request(50,Op::Read,0,32);r.request.not_before=f.events.now();gpu.enqueue(r);
                bool rejected=false;try{gpu.retire_completed_history();}catch(const std::logic_error&){rejected=true;}
                check(rejected,"in-flight history retired");
                f.drain(gpu);gpu.retire_completed_history();
                check(gpu.drained()&&gpu.results().empty()&&gpu.statistics().completed==19,
                      "drained history was not released with cumulative statistics");
                auto next=request(51,Op::Read,32,32);next.request.not_before=f.events.now();gpu.enqueue(next);
                f.drain(gpu);
                check(gpu.success()&&gpu.results().size()==1&&gpu.statistics().completed==20,
                      "new request after retirement lost completion");
            }
        }
    }
    std::cout<<"PASS gpu_incremental_"<<mode<<"\n";return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<"\n";return 1;}}
