#include "media_log.hpp"
#include "../runtime/versioned_cuda.hpp"
#include "cuda_weight_image.hpp"
#include "../runtime/selected_delivery.hpp"
#include "hbflab/live_runtime.hpp"
#include "hbflab/async_protocol.hpp"
#include <iostream>
using namespace gpu_ra;
using namespace hbflab;
const void* read_plan_kernel(unsigned,bool,bool);
void scatter_read_tiles(const void*,void*,unsigned,unsigned,unsigned);

namespace {
BackendOptions backend_options(const Json& c,const fs::path& directory={}) {
    if(c.contains("effective_ini") || c.contains("eventlab_ini") || c.contains("eventlab_ini_text")) {
        BackendOptions o; o.media=read_media_settings(c,directory);
        o.geometry=resolved_media(o.media).values().device.geometry;return o;
    }
    require(c.at("backend")=="HBF-EventLab" && c.at("profile")=="readonly-publication" &&
            c.at("layer")==10 && c.size()==4,"unsupported publish media profile or keys");
    auto max=c.at("max_events_per_batch").get<uint64_t>();require(max>0,"invalid event limit");
    BackendOptions o; o.geometry={1,1,2,16,4096,1};o.max_events_per_batch=max;return o;
}
struct DeviceBuffer {
    void* p=nullptr;
    void allocate(size_t n){cuda_check(cudaMalloc(&p,n));}
    ~DeviceBuffer(){if(p)cudaFree(p);}
};
Json completions(const std::vector<StreamReadResult>& completed){
    Json out=Json::array();for(auto& c:completed)out.push_back({c.id,unsigned(c.result.status),c.result.begin_ps,c.result.end_ps,c.result.sectors});return out;
}
struct Publish {
    Model& m;
    Json config;
    DeviceBuffer plan,tile,mirror;
    std::unique_ptr<CudaWeightImage> external;
    std::unique_ptr<SelectedDelivery> selected;
    std::vector<size_t> image_base;
    std::unique_ptr<MediaRecord> record;
    std::unique_ptr<LiveTimingService> service;
    std::set<size_t> seen,consumed;
    uint64_t requests=0,batches=0,publications=0,checks=0;
    int step=-1;
    // Recording metadata belongs to the service worker. Derive it from sealed
    // submission spans so a later host launch cannot relabel a completion.
    size_t trace_region=0;
    uint64_t trace_page=0,trace_epoch=0;
    const ggml_tensor* awaiting=nullptr;
    explicit Publish(Model& model):m(model),config(read_json(m.o.media)){
        auto opts=backend_options(config,m.o.media.parent_path());
        const auto kind=config.value("delivery_contract",std::string("fixed_image_v1"));
        if(opts.media.configured()) config=media_header(opts.media);
        m.effective["media"]={{"backend","HBF-EventLab"},{"clock_unit","ps"},{"adapter","LiveTimingService"},{"config",config},
            {"geometry",{opts.geometry.host_channels,opts.geometry.dies_per_channel,opts.geometry.banks_per_die,opts.geometry.pages_per_block,opts.geometry.blocks_per_bank,opts.geometry.spare_blocks_per_bank}},{"warp_read_bytes",512},{"publication_bytes_per_matrix",6291456}};
        if(m.o.native)return;
        if(opts.media.data_mode!="timing_only" && kind=="model_selected_immutable_v1") {
            selected=std::make_unique<SelectedDelivery>();
            for(size_t i=0;i<m.weights->tensors.size();++i) {
                auto* t=m.weights->tensors[i];
                selected->capture(opts.media,m.weights->layout.at(i).at("global_base").get<uint64_t>(),t->data,ggml_nbytes(t));
            }
            opts.media.data_port=selected.get();
            m.effective["media"]["delivery_contract"]=kind;
        } else if(opts.media.data_mode!="timing_only") {
            require(kind=="fixed_image_v1","unsupported Publish delivery contract");
            size_t pages=0;
            for(auto* t:m.weights->tensors){image_base.push_back(pages);pages+=(ggml_nbytes(t)+4095)/4096;}
            external=std::make_unique<CudaWeightImage>(opts.media.data_mode,CudaWeightImage::path_for(opts.media.store_path,"publish"),pages);
            for(size_t i=0;i<m.weights->tensors.size();++i) {
                auto* tensor=m.weights->tensors[i];
                for(size_t at=0;at<ggml_nbytes(tensor);at+=4096)
                    external->capture(image_base[i]+at/4096,static_cast<const unsigned char*>(tensor->data)+at,
                                      std::min<size_t>(4096,ggml_nbytes(tensor)-at));
            }
        }
        cuda_check(cudaFree(nullptr));plan.allocate(1024);tile.allocate(8192);mirror.allocate(6291456);
        if(m.o.mode=="record"){
            record=std::make_unique<MediaRecord>(m.o,Json{{"method","publish"},{"identity",m.effective},{"media",config},
                {"layout",m.weights->layout},{"initial","reserve_at each logical matrix in registration order; stream(256)"},
                {"level","ordered backend polls, submitted spans, exclusive horizons and returned reads"}});
        }
        AsyncRuntimeOptions o;o.backend=opts;o.audit_limit=257;o.timeout_ns=1000000000ull;o.service_timeout_ns=60000000000ull;
        for(auto& r:m.weights->layout)o.comparison_bases.push_back(r.at("global_base"));
        if(record)o.observe_reads=[this](const BackendPoll& event){
            if(!event.submitted.empty()){
                const auto& first=event.submitted.front();
                require(first.launch && first.read.spans.size()==1,"invalid first publish submission");
                const uint64_t address=first.read.spans.front().logical;
                auto it=std::find_if(m.weights->layout.begin(),m.weights->layout.end(),[&](const Json& r){
                    const uint64_t base=r.at("global_base");return address>=base && address-base<r.at("valid_bytes").get<uint64_t>();
                });
                require(it!=m.weights->layout.end(),"unregistered publish media address");
                trace_region=size_t(it-m.weights->layout.begin());
                trace_page=(address-it->at("global_base").get<uint64_t>())/4096*4096;
                trace_epoch=(first.launch-1)/(m.weights->layout.size()*(6291456/4096));
            }
            const auto logical=m.weights->layout.at(trace_region).at("global_base").get<uint64_t>();
            Json submitted=Json::array();
            for(auto& a:event.submitted){
                require(a.read.spans.size()==1 && a.read.spans[0].logical>=logical &&
                        (a.read.spans[0].logical-logical)/4096==trace_page/4096,"unexpected publish read spans");
                submitted.push_back({a.id,a.launch,a.ticket,a.dispatch,a.read.arrival_ps,a.read.spans[0].logical-logical,a.read.spans[0].bytes});
            }
            record->row({{"epoch",trace_epoch},{"region",trace_region},{"page_offset",trace_page},{"exclusive_ps",event.exclusive_ps},{"submit",submitted}},
                        {{"advanced",event.advanced},{"completed",completions(event.completed)}});
        };
        service=std::make_unique<LiveTimingService>(o,256,1);
        for(auto* t:m.weights->tensors)service->register_readonly(t->data,ggml_nbytes(t));
        service->start();
    }
    void publish(size_t rid) {
        auto* t=m.weights->tensors[rid];auto* address=static_cast<unsigned char*>(t->data);unsigned offsets[256];
        std::vector<unsigned char> reference,actual; const unsigned size=unsigned(ggml_nbytes(t));
        if(!m.o.verify.empty()){reference.resize(size);actual.resize(size);cuda_check(cudaMemcpy(reference.data(),address,size,cudaMemcpyDeviceToHost));}
        for(unsigned base=0;base<size;base+=4096){
            for(unsigned lane=0;lane<256;++lane)offsets[lane]=base+lane*16;
            cuda_check(cudaMemcpy(plan.p,offsets,sizeof offsets,cudaMemcpyHostToDevice));
            std::vector<void*> args{&address,&plan.p,&tile.p};
            auto id=service->launch({1,256},read_plan_kernel(16,false,true),args,nullptr);service->synchronize();
            auto audit=service->take_audit();uint32_t mask=0;
            require(audit.size()==8,"a 4 KiB publish batch must return eight warp reads");
            for(auto& a:audit){
                require(a.producer<256 && a.producer%32==0 && !(mask&(1u<<(a.producer/32))) && a.launch==id &&
                    a.first_address==uintptr_t(address)+base+a.producer*16 && a.first_bytes==512 && a.span_count==1 && a.sectors==8 &&
                    a.end_ps>=a.arrival_ps,"publish completion ownership, coverage or clock mismatch");
                mask|=1u<<(a.producer/32);
            }
            require(mask==255,"unserved publish lane group");
            if(selected) selected->deliver(m.weights->layout.at(rid).at("global_base").get<uint64_t>()+base,
                                           static_cast<unsigned char*>(mirror.p)+base,4096);
            else if(external) external->deliver(image_base[rid]+base/4096,static_cast<unsigned char*>(mirror.p)+base,4096);
            else scatter_read_tiles(tile.p,mirror.p,256,16,base);
            cuda_check(cudaDeviceSynchronize());
            requests+=8;++batches;
        }
        cuda_check(cudaMemcpy(address,mirror.p,size,cudaMemcpyDeviceToDevice));cuda_check(cudaDeviceSynchronize());
        if(!m.o.verify.empty()){cuda_check(cudaMemcpy(actual.data(),address,size,cudaMemcpyDeviceToHost));require(actual==reference,"published matrix bytes differ");checks+=size;}
        ++publications;
    }
    static bool graph(ggml_tensor* t,bool ask,void* opaque) {
        auto& g=*static_cast<Publish*>(opaque);
        if(ask && t->op==GGML_OP_MUL_MAT)ggml_mul_mat_set_prec(t,GGML_PREC_F32);
        if(g.step<0)return false;
        auto it=g.m.weights->index.find(t->src[0]);if(it==g.m.weights->index.end())return !ask;
        auto index=it->second;
        if(ask) {
            require(t->op==GGML_OP_MUL_MAT && !g.awaiting && g.seen.insert(index).second,"unexpected matrix consumption");
            if(g.service)g.publish(index);
            g.awaiting=t;
        }else{require(g.awaiting==t && g.consumed.insert(index).second,"matrix consumer executed out of order");g.awaiting=nullptr;}
        return true;
    }
    void boundary(int i,bool begin){
        if(begin){step=i;seen.clear();consumed.clear();}
        else {require(!awaiting && seen.size()==3 && consumed==seen,"expected three released and consumed matrices");step=-1;}
    }
    Json finish(){
        if(!service)return nullptr;
        service->finish(); auto s=service->statistics();
        require(service->drained() && s.backend.input_closed && s.submitted==requests && s.completed==requests && !s.audit_dropped &&
            s.launches_submitted==batches && s.launches_completed==batches,"publish terminal accounting failed");
        Json summary={{"requests",requests},{"batches",batches},{"publications",publications},{"model_begin_ps",s.model_epoch_ps},
           {"model_end_ps",s.model_now_ps},{"drained",true}};
        if(!s.backend.configured_result.is_null()) summary.update(s.backend.configured_result);
        return summary;
    }
};
Json run(const Arguments& o){
    auto start=Clock::now();Model m(o,"publish");auto init=Clock::now();Publish p(m);double init_ms=elapsed(init);
    auto generation=Clock::now();auto result=m.generate(Publish::graph,&p,[&](int i,bool b){p.boundary(i,b);},true);
    double gen_ms=elapsed(generation);auto terminal=p.finish();
    result["media_statistics"]=terminal;
    if(p.external||p.selected) {
        result["data_delivery"]=p.selected?p.selected->statistics():p.external->statistics();
        result["media_statistics"]["data_delivery"]=result["data_delivery"];
    }
    result.update({{"status","passed"},{"effective",m.effective},{"media",terminal},{"drained",true},
       {"model_load_ms",m.load_ms},{"medium_init_ms",init_ms},{"generation_ms",gen_ms},{"elapsed_ms",elapsed(start)},
       {"verified_published_bytes",p.checks},{"modeled_inference_ms",nullptr},
       {"modeled_inference_reason","live GPU arrival clock and media ticks; wall time includes explicit read, publication and original compute"},
       {"record",p.record?p.record->finish(terminal):no_trace()}});return result;
}
Json replay(const fs::path& path){
    auto h=replay_header(path,"publish");require(h.at("identity").at("adapter_sha256")==file_sha256(loaded_module()),"publish replay adapter differs");
    TimingBackend b(backend_options(h.at("media")));auto layout=h.at("layout");
    require(layout.size()==3,"publish trace layout");
    for(auto& r:layout){uint64_t base=r.at("global_base");require(b.reserve_at(base,r.at("valid_bytes"))==base,"publish mapping changed");}
    auto initial=b.now_ps();b.begin_stream(256);uint64_t requests=0,completed=0,batches=0;std::map<uint64_t,uint64_t> tickets;
    std::map<uint64_t,bool> inflight;int current_epoch=-1;const uint64_t matrix_bytes=6291456;
    auto saved=read_chunks(path,h,[&](const Json& in,const Json& observed){
        size_t rid=in.at("region");uint64_t page=in.at("page_offset");int epoch=in.at("epoch");
        require(rid<layout.size() && page<matrix_bytes && page%4096==0 && epoch>=current_epoch && epoch<=current_epoch+1,"invalid publish batch coordinates");
        current_epoch=epoch;const uint64_t base=layout.at(rid).at("global_base");
        for(auto& a:in.at("submit")){
            require(a.is_array() && a.size()==7,"invalid publish submission");
            uint64_t id=a.at(0),launch=a.at(1),ticket=a.at(2),dispatch=a.at(3),arrival=a.at(4),offset=a.at(5);uint32_t width=a.at(6);
            require(id>=1 && id<=256 && (id-1)%32==0 && offset==page+(id-1)*16 && width==512 &&
                ++tickets[id]==ticket && dispatch==++requests && !inflight.count(id),"broken publish ownership or dispatch");
            if(launch!=batches){require(launch==batches+1 && inflight.empty(),"publish launch dependency");++batches;}
            inflight[id]=true;b.submit_read(id,{arrival,{{base+offset,width}}});
        }
        bool advanced=b.advance_before(in.at("exclusive_ps"));auto got=b.take_completed();
        require(advanced==observed.at("advanced") && completions(got)==observed.at("completed"),"recomputed publish completion differs");
        for(auto& r:got){require(inflight.erase(r.id)==1,"publish completion without owner");++completed;}
    });
    while(b.advance_before(UINT64_MAX)){}b.end_stream();b.finish();
    Json terminal={{"requests",requests},{"batches",batches},{"publications",batches/(matrix_bytes/4096)},{"model_begin_ps",initial},
        {"model_end_ps",b.now_ps()},{"drained",b.drained()}};
    if(auto stats=b.statistics(); !stats.configured_result.is_null()) terminal.update(stats.configured_result);
    require(terminal==saved && requests==completed && inflight.empty() && batches==uint64_t(current_epoch+1)*3*(matrix_bytes/4096),
            "publish replay terminal differs");
    return {{"status","passed"},{"drained",true},{"media",terminal},{"media_statistics",terminal}};
}
}
static void publish_version(const void* data,void* mirror,unsigned size,uint64_t revision,uint64_t expected,uint64_t ticket){
    using namespace gpu_ra::versioned;
    if(!ticket||revision!=expected)throw std::runtime_error("stale publication");
    // External v2 already retired the model ticket. Do not charge a second read
    // through the immutable mailbox. Execute the original 16-byte load and scatter.
    hbflab::AsyncDeviceView view{};
    const unsigned count=size/16;
    std::vector<unsigned> offsets(count);
    for(unsigned i=0;i<count;++i)offsets[i]=i*16;
    gpu_ra::versioned::Buffer index(count*4),tiles(count*32);
    cuda_ok(cudaMemcpy(index.ptr,offsets.data(),count*4,cudaMemcpyHostToDevice));
    void* args[]={&view,&data,&index.ptr,&tiles.ptr};
    cuda_ok(cudaLaunchKernel(read_plan_kernel(16,false,true),dim3(count/256),dim3(256),args,0,nullptr));
    scatter_read_tiles(tiles.ptr,mirror,count,16,0);
    cuda_ok(cudaGetLastError());
}
static int command_main(int argc,char** argv)try{
    if(argc==4&&std::string(argv[1])=="versioned-publish")
        return gpu_ra::versioned::serve(argv[2],argv[3],"publish",publish_version);
    require(argc>=2,"use capabilities, run or replay");std::string action=argv[1];Json result;
    if(action=="capabilities" && argc==2)result=adapter_info("publish");
    else if(action=="replay" && argc==4 && std::string(argv[2])=="--trace")result=replay(fs::u8path(argv[3]));
    else {require(action=="run","unknown publish command");auto o=arguments(argc,argv,"publish");result=run(o);if(!o.output.empty())write_json(o.output/"result.json",result);}
    std::cout<<result.dump()<<'\n';return 0;
}catch(const std::exception& e){std::cerr<<Json({{"status","failed"},{"method","publish"},{"error",e.what()}}).dump()<<'\n';return 1;}

#ifdef _WIN32
int wmain(int argc,wchar_t** args) try {
    return gpu_ra::windows_main(argc,args,command_main);
} catch(const std::exception& e) {
    std::cerr<<gpu_ra::Json({{"status","failed"},{"error",e.what()}}).dump()<<'\n';
    return 1;
}
#else
int main(int argc,char** argv) { return command_main(argc,argv); }
#endif
