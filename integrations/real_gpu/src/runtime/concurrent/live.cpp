#include "layout.hpp"
#include "read_audit.hpp"
#include "../session.hpp"
#include <chrono>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>
#include <algorithm>

namespace gpu_ra::online {
using namespace gpu_ra::layout;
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
    void init(unsigned n,unsigned image_size,bool resident) {
        count=n;
        gpu(cudaStreamCreateWithFlags(&work,cudaStreamNonBlocking));
        gpu(cudaStreamCreateWithFlags(&copy,cudaStreamNonBlocking));
        gpu(cudaHostAlloc(&host,n*sizeof(Mail),cudaHostAllocMapped));
        std::memset(host,0,n*sizeof(Mail));
        gpu(cudaHostGetDevicePointer(&slots,host,0));
        if(!resident)gpu(cudaMalloc(&input,image_size));
        gpu(cudaMalloc(&local,image_size));
        if(!resident)gpu(cudaHostAlloc(&staging,image_size,cudaHostAllocDefault));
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
struct Parent {
    U visible=0,admitted=0,ticket=0,arrival=0,completed=0,payload=0,copy=0,ready=0;
    U eligible=0,wait_begin=0;
    unsigned active=0,rank=0;
};


struct Live {
    Bytes bytes;
    U64 base;
    unsigned w,d,tickets,capacity;
    std::string trace;
    bool failed=false;
    void* binding=nullptr;
    unsigned phase=0;
    bool resident;
    RuntimeSession session;
    Live(const unsigned char* data,size_t n,const Json& cfg):
       bytes(data,data+n),base(cfg.at("workload").at("global_base")),w(cfg.value("warps",8u)),d(cfg.value("depth",4u)),
       tickets(cfg.value("parents",32u)),capacity(cfg.value("fragment_limit",2048u)),
       resident(cfg.at("data_mode")=="timing_only"),session(read_media_settings(cfg),base,bytes,tickets,capacity,false,true) {
        trace=cfg.value("event_directory",cfg.value("p18_events",std::string{}));
        need(!cfg.contains("p18_fault"),"no fault hooks");
        need(w&&w<=32&&d&&d<=8&&tickets&&tickets<=256&&capacity>=16&&n&&n<=16*1024*1024&&n%64==0,"bad live layout");
        if(cfg.contains("protocol")) {
            need(cfg.at("protocol")=="live19","unexpected online protocol");
            need(cfg.at("gpu_mshrs")>=2 && cfg.at("gpu_mshrs")<=4096 &&
                 cfg.at("gpu_max_outstanding")>=1 && cfg.at("gpu_max_outstanding")<=4096 &&
                 cfg.at("gpu_issue_width")<=32,"invalid online controller limits");
        }
    }
    Json read(void* dest) {
    need(!failed,"online session failed previously");
    failed=true;
    need(dest!=nullptr,"missing destination");
    if(resident) {
        cudaPointerAttributes attr{};
        gpu(cudaPointerGetAttributes(&attr,dest));
        int device=-1;
        gpu(cudaGetDevice(&device));
        need(attr.type==cudaMemoryTypeDevice && attr.device==device,"expected resident GPU data");
        need(!binding||binding==dest,"resident allocation changed");
        binding=dest;
    }
    const auto* image=bytes.data();
    const unsigned size=bytes.size(),width=1024,count=(size+width-1)/width,span=w*d;
    Plan plan{size,count,width,w,d,Linear,1,0,1,0,0};
    auto begin=session.now();
    const bool capture=!trace.empty();
    std::unique_ptr<ReadAudit> record;
    need(!active_read_audit,"nested online audit");
    struct ResetTrace {
        ~ResetTrace() { active_read_audit=nullptr; }
    } reset_trace;
    if(capture){
        need(size==6291456&&w==8&&d==4&&tickets==32&&capacity==2048&&base==0,"audit requires the 6 MiB projection profile");
        record=std::make_unique<ReadAudit>();active_read_audit=record.get();
        session.observe_reads(record.get());
    }

    Storage mem;mem.init(count,count*width,resident);
    if(!resident)gpu(cudaMemsetAsync(mem.input,0x5a,count*width,mem.copy));
    gpu(cudaMemsetAsync(mem.local,0xa5,count*width,mem.copy));
    gpu(cudaStreamSynchronize(mem.copy));
    std::vector<Parent> parents(count);
    std::vector<unsigned> todo;
    std::map<U64,unsigned> pending;
    unsigned peak=0,finished=0,blocked=0,partBlocked=0,creditBlocked=0;
    auto wake=[&](unsigned k){
        if(k<count){
            todo.push_back(k);
            parents[k].eligible=session.now()+1;
        }
    };
    for(unsigned k=0;k<span;k++)wake(k);
    const U start=clock_host();
    launch(mem.slots,resident?static_cast<unsigned char*>(dest):mem.input,mem.local,plan,mem.work);
    gpu(cudaPeekAtLastError());
    while(finished<count){
        // Wait for the whole newly eligible cohort before admitting reads.
        // A refused head remains first in the credit FIFO until a release.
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
        need(session.advance_until(UINT64_MAX),"no event");
        auto done=session.poll_completed();
        need(!done.empty()&&session.now()>=*next,"no completion");
        for(auto ticket:done){
            auto k=pending.at(ticket);auto& s=mem.host[k];auto& p=parents[k];
            auto reply=session.resolve(ticket);
            need(reply.success&&!reply.cancelled&&reply.issued==p.arrival&&reply.completed==session.now()
                &&(resident?reply.payload.empty():(reply.payload.size()==s.n&&!std::memcmp(reply.payload.data(),image+s.pos,s.n))),"invalid return");
            p.payload=clock_host();p.completed=reply.completed;p.rank=++finished;
            const unsigned off=k*width;
            if(!resident){
                std::memcpy(mem.staging+off,reply.payload.data(),s.n);
                gpu(cudaMemcpyAsync(mem.input+off,mem.staging+off,s.n,cudaMemcpyHostToDevice,mem.copy));
                gpu(cudaStreamSynchronize(mem.copy));
            }
            p.copy=clock_host();p.ready=clock_host();release(s.ready,k+1);
            pending.erase(ticket);
            wake(k+span);
        }
    }
    session.drain();
    need(!session.next_event_time()&&pending.empty()&&todo.empty(),"incomplete drain");
    gpu(cudaStreamSynchronize(mem.work));
    const U elapsed=clock_host()-start;
    Bytes check(count*width);
    gpu(cudaMemcpy(check.data(),mem.local,check.size(),cudaMemcpyDeviceToHost));

    for(unsigned k=0;k<count;++k){
        auto& s=mem.host[k];
        need(!acquire(s.error)&&s.consume==k+1&&s.ready==k+1&&s.pos==k*width&&s.n==std::min(width,size-k*width),"bad generation");
    }
    need(!std::memcmp(check.data(),image,size),"GPU output differs");
    if(!resident)gpu(cudaMemcpy(dest,mem.local,size,cudaMemcpyDeviceToDevice));
    gpu(cudaDeviceSynchronize());
    auto j=session.snapshot();
    need(j.at("pending_parents")==0&&j.at("pending_dlus")==0,"missing completion");
    Json res={{"peak",peak},{"blocked",blocked},{"count",count},{"bytes",size},{"begin_ps",begin},
              {"end_ps",session.now()},{"time_ps",session.now()-begin},{"data",j["data"]}};
    for(auto name:{"senses","max_mshrs","cache_hits","mshr_hits","issued","per_channel_reads","failed"})
        if(j.contains(name))res[name]=j[name];
    std::size_t free_gpu=0,capacity_gpu=0;
    gpu(cudaMemGetInfo(&free_gpu,&capacity_gpu));
    res["used_device_snapshot_B"]=capacity_gpu-free_gpu;
    res["host_elapsed_ns"]=elapsed;
    U signature=14695981039346656037ull;
    res["delay_ns"]=0;
    res["delivered"]=size;res["h2d"]=resident?0:size;res["resident"]=resident;
    res["header"]=j["effective_ini"];
    for(auto name:{"requested_read_bytes","unique_accessed_pages","unique_sensed_page_versions","repeated_senses","cache_hit_rate","read_amplification","effective_read_GBps","total_banks","pages_per_bank","total_cache_bytes","issue_stalls","input_backpressure","completed","max_outstanding","per_channel_mocs_peak","media_read_bytes","completed_ps","origin_ps","gpu_mshrs","gpu_remap","gpu_max_outstanding","gpu_merge_reads","gpu_read_window_ps","gpu_issue_width","gpu_cycle_ps","sector_requests","time","write_buffers","write_deadline_ps","gpu_request_bytes","data_mode","pending_parents","pending_dlus"})
        if(j.contains(name))res[name]=j.at(name);
    for(unsigned k=0;k<count;k++){
        auto&s=mem.host[k];auto&p=parents[k];
        need((capture?p.eligible==p.arrival:p.eligible<=p.arrival)&&p.completed>=p.arrival&&p.visible<=p.admitted&&p.admitted<=p.payload&&p.payload<=p.copy&&p.copy<=p.ready,"visibility");
        need(s.access<=s.published&&s.published<=s.visible&&s.visible<=s.finished,"device order");
        if(k>=span)need(mem.host[k-span].finished<=s.access,"successor ahead of consume");
        for(U v:std::array<U,10>{k,k%w,s.pos,s.n,p.ticket,p.eligible,p.arrival,p.completed,p.rank,k<span?0:k-span+1})signature=(signature^v)*1099511628211ull;
        if(capture){
            record->parents[k]={k,k%w,s.pos,s.n,p.ticket,p.eligible,p.arrival,p.completed,p.rank,k<span?0:k-span+1};
            record->publication.push_back({k,p.visible,p.admitted,p.payload,p.copy,p.ready,s.access,s.published,s.visible,s.finished});
        }
    }
    res["parent_signature"]=signature;
    if(capture){
        record->output(std::filesystem::path(trace)/std::to_string(phase));active_read_audit=nullptr;session.observe_reads(nullptr);
    }
    phase++;
    failed=false;
    return res;
    }
};
static thread_local std::string value;
}
using gpu_ra::online::Live;
extern "C" void* ra_live19_open(const unsigned char* data,size_t n,const char* config){
    try{
        if(!data||!config||!n||n>16*1024*1024||n%64)throw std::invalid_argument("invalid online buffer");
        const auto cfg=nlohmann::json::parse(config);
        const auto& work=cfg.at("workload");
        if(work.at("bytes")!=n || work.value("semantics",std::string("immutable_image_v1"))!="immutable_image_v1")
            throw std::invalid_argument("online read requires an immutable image with the declared size");
        const auto mode=cfg.at("data_mode").get<std::string>();
        if(mode=="timing_only" && (work.at("semantics")!="immutable_image_v1" ||
            work.at("object").get<std::string>().empty() || cfg.contains("store_path")))
            throw std::invalid_argument("resident reads require a named immutable object without a byte store");
        return new Live(data,n,cfg);
    }
    catch(const std::exception& e){gpu_ra::online::value=e.what();return nullptr;}
}
extern "C" const char* ra_live19_read(void* ctx,void* dest){
    auto& text=gpu_ra::online::value;
    if(!ctx)return text.c_str();
    try{text=static_cast<Live*>(ctx)->read(dest).dump();}
    catch(const std::exception& e){text=nlohmann::json{{"error",e.what()}}.dump();}
    return text.c_str();
}
extern "C" void ra_live19_close(void* ctx){delete static_cast<Live*>(ctx);}

// The original API and the recorded delivery profile share the same implementation.
extern "C" void* ra_live_open(const unsigned char* data,size_t n,const char* cfg) {
    return ra_live19_open(data,n,cfg);
}
extern "C" const char* ra_live_read(void* ctx,void* dest) {return ra_live19_read(ctx,dest);}
extern "C" void ra_live_close(void* ctx) {ra_live19_close(ctx);}
