#include "warp.hpp"
#include "../session.hpp"
#include <chrono>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>
#include <algorithm>

namespace gpu_ra::warp {
using Json=nlohmann::json;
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
    Slot* host=nullptr;
    Slot* slots=nullptr;
    unsigned char *input=nullptr,*local=nullptr,*staging=nullptr;
    cudaStream_t work=nullptr,copy=nullptr;
    unsigned count=0;
    void init(unsigned n) {
        count=n;
        gpu(cudaStreamCreateWithFlags(&work,cudaStreamNonBlocking));
        gpu(cudaStreamCreateWithFlags(&copy,cudaStreamNonBlocking));
        gpu(cudaHostAlloc(&host,n*sizeof(Slot),cudaHostAllocMapped));
        std::memset(host,0,n*sizeof(Slot));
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
    Recorder(){ links.resize(1024);device_events.reserve(8192); }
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
static void artificial(Slot& s,unsigned k){
    s.worker=k%4;s.bytes=128;s.offset=s.destination=4096*(k%4)+128*(k/4);s.posted=k+1;
}
// A producer is either finished, known to have posted, or waiting for exactly
// one admitted request. A missing post freezes the model, never the other CTA
// slots. There is just one resident CTA and no scheduling-dependent grid barrier.
static void wait_post(Slot& s,unsigned k,U deadline){
    while(!acquire(s.posted)){
        need(clock_host()<deadline,"producer did not reach its progress point");
        std::this_thread::yield();
    }
    need(acquire(s.posted)==k+1&&!acquire(s.error)&&s.worker==k%4,"invalid producer generation");
}
static Json matched(const unsigned char* image,const Json& cfg){
    const unsigned width=cfg.at("live_loads"),iters=cfg.at("compute_iterations");
    if(cfg.at("flow")=="latency_grid_p13"){
        static const unsigned supported[]={0,2793,5585,6982,8192,8564,9775,11357,13033};
        need((width==1||width==4)&&std::find(std::begin(supported),std::end(supported),iters)!=std::end(supported),"unsupported grid point");
    }else need((width==1||width==4)&&(!iters||iters==8192),"unknown latency control");
    Recorder rec;
    RuntimeSession session(read_media_settings(cfg),0,Bytes(image,image+65536),16,64,true,true);
    session.observe_reads(&rec);
    Storage mem;mem.init(16);
    gpu(cudaMemsetAsync(mem.input,0xa5,2048,mem.copy));gpu(cudaStreamSynchronize(mem.copy));
    Json requests=Json::array();
    const U start=clock_host();
    latency(mem.slots,mem.input,reinterpret_cast<unsigned*>(mem.local),width,iters,mem.work);
    gpu(cudaPeekAtLastError());
    for(unsigned i=0;i<16;i+=width){
        std::map<U,unsigned> pending;
        U arrival=session.now()+1;
        for(unsigned k=i;k<i+width;++k){
            auto& s=mem.host[k];
            while(!acquire(s.posted))need(clock_host()-start<2000000000ULL,"missing page");
            need(s.posted==k+1&&s.offset==k*4096&&s.bytes==128,"unexpected GPU address");
            for(unsigned off=0;off<128;off+=32){
                auto t=session.try_submit(s.offset+off,32,arrival);
                need(bool(t),"refused sector");pending.emplace(*t,128*k+off);
            }
        }
        while(!pending.empty()){
            need(session.advance_until(UINT64_MAX),"incomplete latency trace");
            auto done=session.poll_completed();need(!done.empty(),"missing completion");
            for(auto ticket:done){
                auto reply=session.resolve(ticket);auto pos=pending.at(ticket);
                auto from=(pos/128)*4096+pos%128;
                need(reply.success&&!reply.cancelled&&reply.payload.size()==32&&
                     !std::memcmp(image+from,reply.payload.data(),32),"invalid node");
                std::memcpy(mem.staging+pos,reply.payload.data(),32);
                requests.push_back({ticket,from,arrival,reply.completed});pending.erase(ticket);
            }
        }
        gpu(cudaMemcpyAsync(mem.input+128*i,mem.staging+128*i,128*width,cudaMemcpyHostToDevice,mem.copy));
        gpu(cudaStreamSynchronize(mem.copy));
        for(unsigned k=i;k<i+width;++k)release(mem.host[k].ready,k+1);
    }
    gpu(cudaStreamSynchronize(mem.work));
    const U elapsed=clock_host()-start;
    session.drain();
    std::array<unsigned,128> output;
    gpu(cudaMemcpy(output.data(),mem.local,512,cudaMemcpyDeviceToHost));
    auto j=session.snapshot();rec.dump(j);
    for(unsigned k=0;k<16;k++){
        const auto& s=mem.host[k];
        need(!s.error&&s.consumed==k+1,"unobserved group");
        j["loads"].push_back({s.offset,s.access,s.publish_begin,s.publish_end,s.wait_end,s.consume});
        if(k>=1&&k<=3)j["compute_gpu_ns"].push_back({s.lane_end[0],s.lane_end[1]});
    }
    j["requested_parents"]=64;j["terminal_ps"]=session.now();j["wall_ns"]=elapsed;
    j["requests"]=requests;j["output"]=output;j["verified_bytes"]=true;j["dropped"]=0;
    j["h2d_bytes"]=2048;j["host_fixture"]=false;
    return j;
}
static Json run(const unsigned char* image,const Json& cfg,unsigned char* output){
    const std::string flow=cfg.at("flow");
    const bool host=flow=="artificial",fifo=flow=="fifo",serial=flow=="serial";
    const unsigned kind=flow=="native"?0:flow=="ready"?1:2;
    const unsigned level=cfg.at("level");
    const bool detail=level>=2;
    const unsigned work=cfg.value("work",0u);
    const std::string strategy=cfg.value("policy",std::string("legacy"));
    const bool timed=strategy!="legacy";
    const U base=cfg.contains("workload")?cfg.at("workload").value("global_base",U(0)):0;
    need(base%4096==0&&base<=UINT64_MAX-image_size,"invalid image placement");
    if(cfg.contains("clock_profile")){
        need(cfg.at("clock_profile")=="gpu_ra_immutable_t3_v1"&&strategy=="T3"&&detail&&
             cfg.at("parents")==4&&cfg.at("record_selections")==true&&!cfg.value("skew",false)&&
             cfg.at("gpu_request_bytes")==64&&cfg.at("gpu_issue_width")==4&&
             cfg.at("gpu_max_outstanding")==32&&cfg.value("hold",std::string()).empty(),"clock contract mismatch");
    }
    const U window=cfg.value("window_ps",U(0));
    const auto hold=cfg.value("hold",std::string());
    const Layout layout=cfg.value("skew",false)?Layout{3,1024}:Layout{work==8?16u:32u,128,work};
    need(!timed||(strategy=="T0"||strategy=="T1"||strategy=="T2"||strategy=="T3"),"unknown policy");
    need(!timed||(flow=="online"||fifo),"timed policy requires GPU gate");
    need(!timed||fifo==(strategy=="T0"),"FIFO clock mismatch");
    need(!work||(timed&&!layout.skew()&&(work==7||work==8)),"invalid compute stage");
    need((strategy=="T1")==bool(window) && window<=1000000000ULL,"invalid time window");
    need(hold.empty()||hold=="payload"||hold=="host"||hold=="h2d"||hold=="schedule","unknown hold");
    std::vector<U> costs;
    if(work){
        costs=cfg.at("compute_ps").get<std::vector<U>>();
        need(costs.size()==(work==8?16u:32u),"incomplete compute table");
        for(auto cost:costs)need(cost>0&&cost<=1000000000ULL,"invalid cost");
    }
    const unsigned count=layout.count(),limit=cfg.at("parents");
    need(level<=3 && limit && limit<=4 && (flow=="online"||fifo||serial||host||kind<2),"bad probe settings");
    need(!host||!layout.skew(),"unsupported artificial pattern");
    need(!fifo||limit==4,"FIFO requires a complete four-producer cohort");
    need(!output||(!layout.skew()&&work!=8&&flow=="online"),"invalid model selection");
    Recorder telemetry;
    std::unique_ptr<RuntimeSession> session;
    if(kind==2){
        auto options=read_media_settings(cfg);
        session=std::make_unique<RuntimeSession>(options,base,Bytes(image,image+image_size),limit,256,
                                                 timed&&detail&&cfg.value("record_selections",false),true);
        if(detail)session->observe_reads(&telemetry);
    }
    Storage mem;
    mem.init(count);
    auto* dst=output?output:mem.local;
    // Poison both staging and output. Only the selected-image path can satisfy a live read.
    gpu(cudaMemsetAsync(dst,0xa5,image_size,mem.copy));
    if(kind==2)gpu(cudaMemsetAsync(mem.input,0x5a,image_size,mem.copy));
    else gpu(cudaMemcpyAsync(mem.input,image,image_size,cudaMemcpyHostToDevice,mem.copy));
    gpu(cudaStreamSynchronize(mem.copy));
    std::vector<Parent> parents(count);
    std::vector<unsigned> todo;
    todo.reserve(4);
    std::map<U,unsigned> pending;
    std::vector<std::array<U,4>> clocks;
    std::vector<std::array<U,4>> bounds;
    bounds.reserve(2048);
    clocks.reserve(count+1);
    unsigned peak=0,finished=0,rerun=0,blocked=0;
    U total=0;
    const U start=clock_host();
    if(!host){
        launch(mem.slots,mem.input,dst,layout,kind,level,mem.work);
        gpu(cudaPeekAtLastError());
    }
    if(session) {
        for(unsigned w=0;w<producers;++w){todo.push_back(w);parents[w].eligible=session->now()+1;}
        while(finished<count) {
            if(hold=="host"&&!finished)std::this_thread::sleep_for(std::chrono::milliseconds(3));
            // At every closed boundary all previously unblocked producers
            // declare their next address. Never extrapolate from an empty FIFO.
            for(unsigned k:todo){
                Slot& s=mem.host[k];
                if(timed&&detail&&!parents[k].visible)parents[k].wait_begin=clock_host();
                if(host)artificial(s,k);
                else wait_post(s,k,start+2000000000ULL);
                need(s.bytes&&s.bytes<=layout.stride&&U(s.offset)+s.bytes<=image_size&&
                     U(s.destination)+s.bytes<=image_size,"invalid range");
                if(detail&&!parents[k].visible)parents[k].visible=clock_host();
            }
            std::stable_sort(todo.begin(),todo.end(),[&](unsigned a,unsigned b){
                return parents[a].eligible<parents[b].eligible;
            });
            bool credit_wait=false;
            if(!fifo||pending.empty()){
                const U arrival=session->now()+1;
                const unsigned survivors=pending.size();
                while(!todo.empty()&&(!serial||pending.empty())){
                    unsigned k=todo.front(); Slot& s=mem.host[k];
                    if(parents[k].eligible>arrival)break;
                    auto t=session->try_submit(base+s.offset,s.bytes,arrival);
                    if(!t){if(level)++blocked;credit_wait=true;break;}
                    Parent& p=parents[k];
                    p.ticket=*t;p.arrival=arrival;p.active=survivors;
                    if(detail)p.admitted=clock_host();
                    if(level&&k>=producers&&p.active)++rerun;
                    pending.emplace(*t,k);todo.erase(todo.begin());
                    if(level)peak=std::max<unsigned>(peak,pending.size());
                }
            }
            // Missing posts freeze the model. Each remaining producer is
            // blocked on a completion, a credit, a FIFO barrier or a known tick.
            const U earliest=todo.empty()||credit_wait||((fifo||serial)&&!pending.empty())
                              ?UINT64_MAX:parents[todo.front()].eligible;
            const U before=session->now();
            const U bound=window?std::min(earliest,before+window+1):earliest;
            need(bound>before && (!pending.empty()||bound!=UINT64_MAX),"admission made no progress");
            auto t=session->next_event_time();
            need(t.has_value()||pending.empty(),"missing HBF event");
            if(t)need(!session->advance_until(*t)&&session->now()==before,"exclusive endpoint consumed");
            if(hold=="schedule")std::this_thread::yield();
            session->advance_until(bound);
            auto done=session->poll_completed();
            if(done.empty()){
                need(bound!=UINT64_MAX&&bound-1>before,"stalled completion");
                session->advance(bound-1);
            }
            need(session->now()<bound,"unsafe advance");
            if(timed&&detail)bounds.push_back({before,earliest,bound,session->now()});
            if(done.empty())continue;
            need(t.has_value(),"completion without event");
            if(detail)clocks.push_back({before,*t,session->now(),done.size()});
            for(U ticket:done){
                const unsigned k=pending.at(ticket);
                Slot& s=mem.host[k];Parent& p=parents[k];
                if(hold=="payload"&&!finished)std::this_thread::sleep_for(std::chrono::milliseconds(3));
                auto reply=session->resolve(ticket);
                need(reply.success&&!reply.cancelled&&reply.issued==p.arrival&&reply.completed==session->now()
                     &&reply.payload.size()==s.bytes,"invalid completion");
                p.completed=reply.completed;p.rank=++finished;
                if(detail)p.payload=clock_host();
                need(!std::memcmp(image+s.offset,reply.payload.data(),s.bytes),"stale selected bytes");
                total+=s.bytes;
                if(host)std::memcpy(mem.staging+s.destination,reply.payload.data(),s.bytes);
                else {
                    const unsigned pos=k*layout.stride;
                    std::memcpy(mem.staging+pos,reply.payload.data(),s.bytes);
                    if(hold=="h2d"&&finished==1)
                        gpu(cudaLaunchHostFunc(mem.copy,[](void*){std::this_thread::sleep_for(std::chrono::milliseconds(3));},nullptr));
                    gpu(cudaMemcpyAsync(mem.input+pos,mem.staging+pos,s.bytes,cudaMemcpyHostToDevice,mem.copy));
                    gpu(cudaStreamSynchronize(mem.copy));
                    if(detail){p.copy=clock_host();p.ready=clock_host();}
                    release(s.ready,k+1);
                }
                pending.erase(ticket);
                if(k+producers<count){
                    U delay=1;
                    if(work&&strategy!="T0")delay=costs.at(work==8?(reply.payload.at(0)&15):k/producers);
                    parents[k+producers].eligible=p.completed+delay;
                    todo.push_back(k+producers);
                }
            }
        }
        session->drain();
        need(!session->next_event_time()&&session->poll_completed().empty()&&todo.empty(),"unfinished work");
    }
    if(!host)gpu(cudaStreamSynchronize(mem.work));
    const U elapsed=clock_host()-start;
    Bytes check(image_size);
    if(!host)gpu(cudaMemcpy(check.data(),dst,image_size,cudaMemcpyDeviceToHost));
    else std::memcpy(check.data(),mem.staging,image_size);
    Json j=session?session->snapshot():Json::object();
    j["flow"]=flow;j["level"]=level;j["wall_ns"]=elapsed;j["host_fixture"]=host;
    if(timed){j["policy"]=strategy;j["stage"]=work;j["bounds"]=bounds;j["window_ps"]=window;}
    if(cfg.contains("clock_profile")){
        j["clock_profile"]=cfg.at("clock_profile");j["cost_sha256"]=cfg.at("cost_sha256");
    }
    j["global_base"]=base;
    j["requested_parents"]=session?count:0;j["h2d_bytes"]=host?0:total;
    j["terminal_ps"]=session?session->now():0;
    if(level){j["peak"]=peak;j["feedback_with_pending"]=rerun;j["blocked"]=blocked;}
    if(kind&&level&&!host)for(unsigned k=count-producers;k<count;++k){
        const auto& slot=mem.host[k];
        j["warp_access_wait_ns"].push_back({slot.wait_total,slot.wait_max});
    }
    if(session&&detail){
        telemetry.dump(j);j["frontiers"]=clocks;
        need(j["sectors"].size()==j["issued"].get<U>(),"sector count mismatch");
    }
    if(!layout.skew()&&work!=8)need(!std::memcmp(check.data(),image,image_size),"full image mismatch");
    for(unsigned k=0;kind&&k<count;++k){
        auto& s=mem.host[k];auto& p=parents[k];
        need(!acquire(s.error)&&s.posted==k+1&&(host||s.consumed==k+1),"incomplete GPU consumer");
        need(!std::memcmp(check.data()+s.destination,image+s.offset,s.bytes),"GPU byte mismatch");
        if(!detail)continue;
        Json row={{"index",k},{"warp",s.worker},{"offset",s.offset},{"bytes",s.bytes},
            {"ticket",p.ticket},{"active",p.active},{"arrival_ps",p.arrival},{"complete_ps",p.completed},{"rank",p.rank},
            {"gpu_ns",{s.access,s.publish_begin,s.publish_end,s.wait_end,s.consume}},
            {"host_ns",{p.visible,p.admitted,p.payload,p.copy,p.ready}}};
        if(level==3&&!host)row["lanes_ns"]=s.lane_end;
        if(timed){row["eligible_ps"]=p.eligible;row["arithmetic"]=s.output_hash;row["wait_begin_ns"]=p.wait_begin;}
        if(base){row["relative_offset"]=s.offset;row["offset"]=base+s.offset;}
        j["requests"].push_back(std::move(row));
    }
    j["verified_bytes"]=true;j["dropped"]=0;
    return j;
}
}
extern "C" const char* ra_warp_read(const unsigned char* image,std::size_t size,const char* config,
                                    unsigned char* output){
    static thread_local std::string result;
    try {
        if(!image||!config)throw std::invalid_argument("missing image/configuration");
        const auto cfg=nlohmann::json::parse(config);
        if(cfg.value("flow",std::string())=="latency_control"||cfg.value("flow",std::string())=="latency_grid_p13"){
            if(size!=65536||output)throw std::invalid_argument("expected private 64 KiB control");
            result=gpu_ra::warp::matched(image,cfg).dump();
        }else{
            if(size!=gpu_ra::warp::image_size)throw std::invalid_argument("expected 16 KiB image");
            result=gpu_ra::warp::run(image,cfg,output).dump();
        }
    }catch(const std::exception& e){result=nlohmann::json{{"error",e.what()}}.dump();}
    return result.c_str();
}
