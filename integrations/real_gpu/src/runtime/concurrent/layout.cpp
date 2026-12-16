#include "layout.hpp"
#include "../session.hpp"
#include <chrono>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>
#include <algorithm>

namespace gpu_ra::layout {
using Json=nlohmann::json;
using U64=RuntimeSession::U64;
using Bytes=RuntimeSession::Bytes;
static void need(bool ok,const char* why) { if(!ok)throw std::runtime_error(why); }
static void gpu(cudaError_t error) { need(error==cudaSuccess,cudaGetErrorString(error)); }
static U clock_host() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}
static unsigned acquire(unsigned& word) {return __atomic_load_n(&word,__ATOMIC_ACQUIRE);}
static void release(unsigned& word,unsigned value) {__atomic_store_n(&word,value,__ATOMIC_RELEASE);}

struct Storage {
    Mail* host=nullptr;
    Mail* slots=nullptr;
    unsigned char *input=nullptr,*local=nullptr,*staging=nullptr;
    cudaStream_t work=nullptr,copy=nullptr;
    unsigned count=0;
    void init(unsigned n,unsigned image_size) {
        count=n;
        gpu(cudaStreamCreateWithFlags(&work,cudaStreamNonBlocking));
        gpu(cudaStreamCreateWithFlags(&copy,cudaStreamNonBlocking));
        gpu(cudaHostAlloc(&host,n*sizeof(Mail),cudaHostAllocMapped));
        std::memset(host,0,n*sizeof(Mail));
        gpu(cudaHostGetDevicePointer(&slots,host,0));
        gpu(cudaMalloc(&input,image_size));
        gpu(cudaMalloc(&local,image_size));
        gpu(cudaHostAlloc(&staging,image_size,cudaHostAllocDefault));
    }
    ~Storage(){
        // Never leave a spinning warp behind if the Host rejects a request.
        if(host)for(unsigned k=0;k<count;++k)
            if(!acquire(host[k].ready))release(host[k].ready,~0u);
        if(work)cudaStreamSynchronize(work);
        if(copy)cudaStreamSynchronize(copy);
        if(input)cudaFree(input);
        if(local)cudaFree(local);
        if(staging)cudaFreeHost(staging);
        if(host)cudaFreeHost(host);
        if(work)cudaStreamDestroy(work);
        if(copy)cudaStreamDestroy(copy);
    }
};
struct Recorder final: ReadTelemetry {
    struct Link{U parent=0,child=0,backend=0,address=0,bytes=0,issue=0,end=0; bool merged=false,ok=false;};
    struct Device{const char* action; U t,ch,token,mocs,die,bank;};
    std::vector<Link> links;
    std::vector<Device> device_events;
    bool lost=false;
    explicit Recorder(U total){links.resize(1+total+16384);device_events.reserve(8*total+64);}
    void mapped(U p,U c,U b,U a,U bytes,bool merged) noexcept override {
        if(c>=links.size()||links[c].child){lost=true;return;}
        links[c]={p,c,b,a,bytes,0,0,merged,false};
    }
    void completed(U c,U t,U end,bool ok) noexcept override {
        if(c>=links.size()||!links[c].child||links[c].end){lost=true;return;}
        auto& l=links[c];l.issue=t;l.end=end;l.ok=ok;
    }
    void device(const hbf_eventlab::DeviceTrace& e,U mocs) noexcept override {
        std::string_view a(e.action);
        if(a!="read-accepted" && a!="sense-issue" && a!="sense-finish" && a!="cache-hit"
             && a!="delivered" && a!="response-issue")return;
        if(device_events.size()>=device_events.capacity()){lost=true;return;}
        device_events.push_back({e.action,e.at.value,e.channel,e.identity,mocs,
                    e.target?U(e.target->die):0,e.target?U(e.target->bank):0});
    }
    void dump(Json& j)const {
        need(!lost,"invalid or missing telemetry");
        for(const auto& l:links)if(l.child){
            need(l.ok&&l.end>=l.issue,"invalid sector");
            j["sectors"].push_back({l.parent,l.child,l.backend,l.address,l.bytes,l.issue,l.end,l.merged});
        }
        for(auto d:device_events)j["device_events"].push_back({d.action,d.t,d.ch,d.token,d.mocs,d.die,d.bank});
    }
};
struct Parent {
    U visible=0,admitted=0,ticket=0,arrival=0,completed=0,payload=0,copy=0,ready=0;
    U eligible=0,wait_begin=0;
    unsigned active=0,rank=0;
};

static unsigned number(const Json& j,const char* field,unsigned lo,unsigned hi){
    const auto& x=j.at(field);
    need(x.is_number_unsigned()&&x>=lo&&x<=hi,field);
    return x.get<unsigned>();
}
static Json drive(const unsigned char* image,std::size_t size,const Json& cfg,bool capacity_probe=false){
    need(cfg.at("clock_profile")=="gpu_ra_immutable_t3_v2"&&cfg.at("stage")==0,"wrong clock");
    auto settings=read_media_settings(cfg);
    need(settings.data_mode=="ram_store"||settings.data_mode=="ssd_store","require payload");
    // With sub-page striping, a complete DLU can require a whole channel group.
    // A short issue stops the pump until a completion. Keep write batches no
    // wider than the write buffer, avoiding a circular wait on partial DLUs.
    const auto resolved=resolved_media(settings);
    const auto& device=resolved.values();
    if(device.address.interleave_bytes<4096 &&
        device.device.geometry.host_channels>settings.controller.write_buffers)
        settings.preload_width=std::min(settings.controller.issue_width,settings.controller.write_buffers);
    const auto& region=cfg.at("workload");
    const U64 base=region.at("global_base");
    need(base%4096==0 && base<=UINT64_MAX-size && region.at("bytes")==size,"bad region");
    need(settings.controller.issue_limit>=1&&settings.controller.issue_limit<=1024&&
         settings.controller.issue_width>=1&&settings.controller.issue_width<=32&&
         settings.controller.mshrs>=2&&
         (capacity_probe ? settings.controller.mshrs==1024 : settings.controller.mshrs<=512),"invalid resources");
    if(capacity_probe){
        need(size==65536&&cfg.at("experiment")=="gpu-hbf-architecture-001"&&
             cfg.at("parent_bytes")==256&&cfg.at("warps")==32&&cfg.at("depth")==8&&
             cfg.at("pattern")==0&&cfg.at("passes")==1&&cfg.at("parents")==256&&
             cfg.at("fragment_limit")==4096&&!cfg.contains("sample_requests")&&
             settings.controller.issue_limit==1024&&settings.controller.issue_width==32,"bad demand sentinel");
    }
    const unsigned width=number(cfg,"parent_bytes",32,1024);
    need(!(width&(width-1)),"unsupported width");
    const unsigned reps=number(cfg,"passes",1,256);
    const unsigned w=number(cfg,"warps",1,32), d=number(cfg,"depth",1,8);
    const unsigned tickets=number(cfg,"parents",1,256);
    const unsigned capacity=number(cfg,"fragment_limit",1,8192);
    const unsigned pattern=number(cfg,"pattern",0,6);
    const unsigned hold=number(cfg,"perturb",0,4);
    const unsigned step=number(cfg,"step",1,1048576);
    const unsigned share=number(cfg,"share",1,32);
    const unsigned hot=number(cfg,"hot",0,100);
    const unsigned group=number(cfg,"group",0,1);
    need(capacity>=(width+63)/64 && (pattern!=Chain||d==1),"impossible window");
    need(pattern!=Legacy||(w==4&&d==1&&width==128&&size==16384&&reps==1),"invalid legacy");
    need(pattern==Linear||size%width==0,"nonlinear tail");
    need(!group||pattern!=Chain,"chain cannot wait on a sibling");
    const U64 blocks=(size+width-1)/width;
    // A bounded prefix for inexpensive coverage of sparse and long address spaces.
    const U64 requested=cfg.contains("sample_requests")?number(cfg,"sample_requests",1,262144):blocks*reps;
    need(requested<=blocks*reps&&requested*width<=8*1024*1024,"run budget");
    const unsigned count=requested,span=w*d;
    Plan plan{unsigned(size),count,width,w,d,pattern,step,number(cfg,"seed",0,0xffffffffu),share,hot,group};
    const U total=U(count)*((width+63)/64);
    Recorder rec(total);
    RuntimeSession session(settings,base,Bytes(image,image+size),tickets,capacity,true,true);
    session.observe_reads(&rec);
    Storage mem;mem.init(count,count*width);
    gpu(cudaMemsetAsync(mem.input,0x5a,count*width,mem.copy));
    gpu(cudaMemsetAsync(mem.local,0xa5,count*width,mem.copy));
    gpu(cudaStreamSynchronize(mem.copy));
    std::vector<Parent> parents(count);
    std::vector<unsigned> todo;
    std::vector<unsigned> remaining(w);
    std::map<U64,unsigned> pending;
    std::vector<std::array<U,3>> clocks;
    unsigned peak=0,finished=0,blocked=0,partBlocked=0,creditBlocked=0;
    auto wake=[&](unsigned k){
        if(k<count){
            todo.push_back(k);
            parents[k].eligible=session.now()+1;
            ++remaining[k%w];
        }
    };
    for(unsigned k=0;k<span;k++)wake(k);
    const U start=clock_host();
    launch(mem.slots,mem.input,mem.local,plan,mem.work);
    gpu(cudaPeekAtLastError());
    while(finished<count){
        // Wait for the whole newly eligible cohort before admitting reads.
        // A refused head remains first in the credit FIFO until a release.
        if(hold==1&&!finished)std::this_thread::sleep_for(std::chrono::milliseconds(3));
        for(unsigned k:todo){
            auto& s=mem.host[k];
            const U deadline=clock_host()+2000000000ULL;
            while(!acquire(s.post)){
                need(clock_host()<deadline,"missing post");
                std::this_thread::yield();
            }
            need(s.post==k+1&&s.warp==k%w&&s.n&&s.n<=width&&U(s.pos)+s.n<=size,"invalid GPU post");
            if(!parents[k].visible)parents[k].visible=clock_host();
        }
        unsigned taken=0;
        unsigned units=0;
        for(const auto& it:pending)units+=(mem.host[it.second].n+63)/64;
        for(unsigned k:todo){
            auto& s=mem.host[k];auto& p=parents[k];
            auto ticket=session.try_submit(base+s.pos,s.n,session.now()+1);
            if(!ticket){
                ++blocked;
                if(pending.size()>=tickets)++creditBlocked;
                else if(units+(s.n+63)/64>capacity)++partBlocked;
                else need(false,"unexpected refusal");
                break;
            }
            ++taken;units+=(s.n+63)/64;
            p.ticket=*ticket;p.arrival=session.now()+1;p.admitted=clock_host();
            need(p.eligible<=p.arrival&&pending.emplace(*ticket,k).second,"ticket conflict");
        }
        todo.erase(todo.begin(),todo.begin()+taken);
        peak=std::max(peak,unsigned(pending.size()));
        need(!pending.empty(),"session stalled");
        const auto before=session.now();
        auto next=session.next_event_time();
        need(next&&!session.advance_until(*next)&&session.now()==before,"bad exclusive boundary");
        if(hold==4)std::this_thread::yield();
        need(session.advance_until(UINT64_MAX),"no event");
        auto done=session.poll_completed();
        need(!done.empty()&&session.now()>=*next,"no completion");
        clocks.push_back({before,session.now(),done.size()});
        for(auto ticket:done){
            auto k=pending.at(ticket);auto& s=mem.host[k];auto& p=parents[k];
            if(hold==2&&!finished)std::this_thread::sleep_for(std::chrono::milliseconds(3));
            auto reply=session.resolve(ticket);
            need(reply.success&&!reply.cancelled&&reply.issued==p.arrival&&reply.completed==session.now()
                &&reply.payload.size()==s.n&&!std::memcmp(reply.payload.data(),image+s.pos,s.n),"invalid return");
            p.payload=clock_host();p.completed=reply.completed;p.rank=++finished;
            const unsigned off=k*width;
            std::memcpy(mem.staging+off,reply.payload.data(),s.n);
            if(hold==3&&finished==1)gpu(cudaLaunchHostFunc(mem.copy,[](void*){std::this_thread::sleep_for(std::chrono::milliseconds(3));},nullptr));
            gpu(cudaMemcpyAsync(mem.input+off,mem.staging+off,s.n,cudaMemcpyHostToDevice,mem.copy));
            gpu(cudaStreamSynchronize(mem.copy));
            p.copy=clock_host();p.ready=clock_host();release(s.ready,k+1);
            pending.erase(ticket);
            --remaining[k%w];
            if(!group)wake(k+span);
            else if(!remaining[k%w]){
                unsigned first=(k/span+1)*span+k%w;
                for(unsigned u=0;u<d;u++)wake(first+u*w);
            }
        }
    }
    session.drain();
    need(!session.next_event_time()&&pending.empty()&&todo.empty(),"incomplete drain");
    gpu(cudaStreamSynchronize(mem.work));
    const U elapsed=clock_host()-start;
    Bytes check(count*width);
    gpu(cudaMemcpy(check.data(),mem.local,check.size(),cudaMemcpyDeviceToHost));
    auto j=session.snapshot();j.erase("media_statistics");
    rec.dump(j);
    j["preload_issue_width"]=settings.preload_width?settings.preload_width:settings.controller.issue_width;
    j["frontiers"]=clocks;j["peak"]=peak;j["terminal_ps"]=session.now();j["wall_ns"]=elapsed;
    j["blocked"]=blocked;j["ticket_blocks"]=creditBlocked;j["fragment_blocks"]=partBlocked;
    for(unsigned k=0;k<count;k++){
        auto& s=mem.host[k];auto& p=parents[k];
        need(!acquire(s.error)&&s.consume==k+1&&s.ready==k+1,"bad generation");
        need(!std::memcmp(check.data()+k*width,image+s.pos,s.n),"GPU output differs");
        j["parents_v2"].push_back({k,s.warp,base+s.pos,s.n,p.ticket,p.eligible,p.arrival,p.completed,p.rank,
            s.access,s.published,s.visible,s.finished,p.visible,p.admitted,p.payload,p.copy,p.ready});
    }
    j["verified_bytes"]=true;j["dropped"]=0;
    return j;
}
}
extern "C" const char* ra_layout_read(const unsigned char* image,std::size_t size,const char* cfg){
    static thread_local std::string out;
    try{
        if(!image||!cfg||size<16384||size>4194304)throw std::invalid_argument("unsupported image size");
        out=gpu_ra::layout::drive(image,size,nlohmann::json::parse(cfg)).dump();
    }catch(const std::exception& e){out=nlohmann::json{{"error",e.what()}}.dump();}
    return out.c_str();
}

// P14 has a separate, fixed-workload observation point beyond the qualified range.
// Keep ra_layout_read's P10 capacity checks unchanged.
extern "C" const char* ra_demand_sentinel(const unsigned char* image,std::size_t size,const char* cfg){
    static thread_local std::string out;
    try{
        if(!image||!cfg||size!=65536)throw std::invalid_argument("invalid demand fixture");
        out=gpu_ra::layout::drive(image,size,nlohmann::json::parse(cfg),true).dump();
    }catch(const std::exception& e){out=nlohmann::json{{"error",e.what()}}.dump();}
    return out.c_str();
}
