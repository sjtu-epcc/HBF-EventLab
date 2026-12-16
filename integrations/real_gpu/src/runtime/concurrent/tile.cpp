#include "tile.hpp"
#include "../session.hpp"
#include <chrono>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>
#include <algorithm>

namespace gpu_ra::tile {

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
struct Parent {
    U visible=0,admitted=0,ticket=0,arrival=0,completed=0,payload=0,copy=0,ready=0;
    U eligible=0,wait_begin=0;
    unsigned active=0,rank=0;
};



static Json drive(const unsigned char* image,std::size_t size,const Json& cfg,const float* input=nullptr,unsigned char* dst=nullptr){
    auto settings=read_media_settings(cfg);
    const unsigned op=cfg.at("op"),schedule=cfg.at("schedule"),logical=cfg.at("ctas");
    const U64 cost=cfg.at("cost_ps");
    const unsigned width=1024,tickets=128,capacity=2048,hold=0,group=0,d=1;
    const U64 base=0;
    const unsigned safe=gpu_ra::tile::capacity();
    const unsigned cap=std::min(16u,safe);
    need(size&&size<=8388608&&size%width==0&&safe&&logical>=1&&logical<=4096&&op<4&&schedule<3&&cost<=1000000000,"invalid tile launch");
    need(size/width>=4*logical && (schedule||logical<=cap),"need full barrier residency");
    need(cfg.at("workload").at("bytes")==size&&cfg.at("workload").at("global_base")==0,"identity");
    RuntimeSession session(settings,base,Bytes(image,image+size),tickets,capacity,false,true);
    Json rows=Json::array();
    U64 origin=session.now(),terminal=origin;
    unsigned waves=0,peakAll=0;
    for(unsigned startBlock=0;startBlock<logical;startBlock+=cap){
        unsigned ctas=std::min(cap,logical-startBlock),w=4*ctas,span=w;
        unsigned offset=unsigned(size/width)*startBlock/logical;
        unsigned count=unsigned(size/width)*(startBlock+ctas)/logical-offset;
        need(!(offset%2)&&!(count%2),"partial row across waves");
        Plan plan{unsigned(size),count,width,w,d,op,schedule,offset*width,ctas,0,0};
        plan.input=input;
        std::vector<U64> end(count),ready(w,terminal);
        ++waves;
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
            parents[k].eligible=std::max(session.now(),schedule==1?ready[k%w]:(schedule==2&&k>=2*w?end[k-2*w]:terminal))+1;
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
                if(clock_host()>=deadline)throw std::runtime_error("missing post "+std::to_string(k)+
                    " completed="+std::to_string(finished)+" first_error="+std::to_string(acquire(mem.host[0].error))+
                    " stream="+cudaGetErrorString(cudaStreamQuery(mem.work)));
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
            auto ticket=session.try_submit(base+s.pos,s.n,p.eligible);
            if(!ticket){
                ++blocked;
                if(pending.size()>=tickets)++creditBlocked;
                else if(units+(s.n+63)/64>capacity)++partBlocked;
                else need(false,"unexpected refusal");
                break;
            }
            ++taken;units+=(s.n+63)/64;
            p.ticket=*ticket;p.arrival=p.eligible;p.admitted=clock_host();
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
            end[k]=ready[k%w]=std::max(ready[k%w],U64(p.completed))+cost;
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
    const U64 last_completion=session.now();
    session.drain();
    need(!session.next_event_time()&&pending.empty()&&todo.empty(),"incomplete drain");
    gpu(cudaStreamSynchronize(mem.work));
    finalize(mem.slots,mem.local,plan,mem.work);
    gpu(cudaPeekAtLastError());
    gpu(cudaStreamSynchronize(mem.work));
    const U elapsed=clock_host()-start;
    Bytes check(count*width);
    gpu(cudaMemcpy(check.data(),mem.local,check.size(),cudaMemcpyDeviceToHost));


        if(!schedule)std::fill(ready.begin(),ready.end(),last_completion);
        for(unsigned k=0;k<count;++k){
            auto& s=mem.host[k];auto& p=parents[k];
            need(!acquire(s.error)&&s.consume==k+1&&s.ready==k+1&&s.pos==(offset+k)*width&&s.n==width,"bad generation");
            need(!std::memcmp(check.data()+k*width,image+s.pos,width),"incorrect delivery");
            need(s.access<=s.published&&s.published<=s.visible&&s.visible<=s.finished&&s.finished<=s.compute&&s.compute<=s.end,"GPU causality");
            if(!schedule){ready[k%w]+=cost;end[k]=ready[k%w];}
            rows.push_back({offset+k,waves,k%w,p.arrival-origin,p.completed-origin,end[k]-origin,
                            s.access,s.published,s.visible,s.finished,s.compute,s.end,{s.dot[0],s.dot[1],s.dot[2],s.dot[3]},{s.sum[0],s.sum[1],s.sum[2],s.sum[3]}});
        }
        terminal=*std::max_element(ready.begin(),ready.end());
        if(dst)gpu(cudaMemcpy(dst+offset*width,mem.local,count*width,cudaMemcpyDeviceToDevice));
        peakAll=std::max(peakAll,peak);
    }
    auto j=session.snapshot();
    need(j.at("pending_parents")==0&&j.at("pending_dlus")==0&&j.at("failed")==0,"missing completion");
    return {{"safe",safe},{"wave_cap",cap},{"waves",waves},{"peak",peakAll},{"mshrs",j["max_mshrs"]},
            {"elapsed_ps",terminal-origin},{"rows",std::move(rows)}};
}
}
extern "C" const char* ra_tile_read(const unsigned char* image,std::size_t size,const char* cfg){
    static thread_local std::string out;
    try{
        if(!image||!cfg||size<16384||size>8388608)throw std::invalid_argument("unsupported image size");
        out=gpu_ra::tile::drive(image,size,nlohmann::json::parse(cfg)).dump();
    }catch(const std::exception& e){out=nlohmann::json{{"error",e.what()}}.dump();}
    return out.c_str();
}

extern "C" const char* ra_tile_expert(const unsigned char* image,std::size_t size,const char* cfg,
                                       const float* input,unsigned char* view) {
    static thread_local std::string out;
    try{
        if(!image||!cfg||!input||!view||size!=262144)throw std::invalid_argument("invalid live W2 projection");
        out=gpu_ra::tile::drive(image,size,nlohmann::json::parse(cfg),input,view).dump();
    }catch(const std::exception& e){out=nlohmann::json{{"error",e.what()}}.dump();}
    return out.c_str();
}
