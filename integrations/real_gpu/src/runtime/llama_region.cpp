#include "session_c.hpp"
#include "../../include/gpu_ra/platform_c.h"
#include "llama.h"
#include "ggml-backend.h"
#include <cuda_runtime_api.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>

namespace {
using Json=nlohmann::json;
using Bytes=std::vector<std::uint8_t>;
using U64=std::uint64_t;
namespace fs=std::filesystem;
void require(bool ok,const char* message) {if(!ok) throw std::runtime_error(message);}
void checked(cudaError_t status) {if(status!=cudaSuccess) throw std::runtime_error(cudaGetErrorString(status));}
void api(int status) {if(status) throw std::runtime_error(ra_source_error());}
void save(const fs::path& path,const void* data,std::size_t bytes) {
    std::ofstream out(path,std::ios::binary);out.exceptions(std::ios::failbit|std::ios::badbit);
    out.write(static_cast<const char*>(data),bytes);
}
struct Region {
    Json settings,reads=Json::array();
    fs::path out;
    std::string name,mode;
    U64 offset,size;
    Bytes image,scratch;
    void* session=nullptr;
    gpu_ra_region_v2 v2=nullptr;
    U64 split=0,second=0;
    void transfer(U64 at,Bytes& data,bool restore=false){
        U64 t=0,v=0,now=0,ready=0;
        require(!gpu_ra_state_v2(v2,1,&v,&now),"missing v2 state");
        U64 n=data.size();
        require(!gpu_ra_submit_v2(v2,1,at,n,v,now,restore?data.data():nullptr,&t),"rejected v2 ticket");
        require(!gpu_ra_progress_v2(v2),"v2 model failure");
        require(!gpu_ra_collect_v2(v2,t,restore?nullptr:data.data(),restore?0:n,&ready),"v2 publication denied");
        if(!restore)reads.push_back({{"ticket",t},{"arrival_ps",now},{"target_ready_ps",ready},{"h2d_bytes",n},{"version",v}});
    }
    void copy_to_gpu(std::uint8_t* base,const Bytes& bytes){
        checked(cudaMemcpyAsync(base+offset,bytes.data(),split,cudaMemcpyHostToDevice,stream));
        if(split<size)checked(cudaMemcpyAsync(base+second,bytes.data()+split,size-split,cudaMemcpyHostToDevice,stream));
    }
    Json snapshot(){
        U64 v=0,t=0,x[8]{};
        require(!gpu_ra_state_v2(v2,1,&v,&t)&&!gpu_ra_counters_v2(v2,x),"v2 counters");
        require(!gpu_ra_close_v2(&v2),"v2 close");
        return Json{{"version",v},{"semantics","versioned_region_v2"},{"now",t},{"failed",x[4]+x[5]},
            {"pending_parents",x[7]},{"data",{{"programs",x[0]},{"erases",x[1]},{"nand_selections",x[2]},
            {"cache_selections",x[3]},{"delivered",x[6]}}}};
    }
    cudaStream_t stream=nullptr;
    const ggml_tensor* current=nullptr;
    bool active=false;
    unsigned consumed=0;
    Region(const fs::path& config,const fs::path& weights,fs::path output):out(std::move(output)) {
        std::ifstream file(config);file>>settings;
        mode=settings.at("condition");name=settings.at("workload").at("object");
        offset=settings.at("selected_offset");size=settings.at("workload").at("bytes");
        std::ifstream data(weights,std::ios::binary|std::ios::ate);
        require(data && U64(data.tellg())==size && size>0,"selected file size");
        image.resize(size);scratch.resize(size);data.seekg(0);data.read(reinterpret_cast<char*>(image.data()),size);
        checked(cudaStreamCreateWithFlags(&stream,cudaStreamNonBlocking));
        split=settings.value("split_bytes",size);second=settings.value("second_offset",U64(0));
        require(split&&split<=size&&(split==size||second>=offset+split),"invalid selected split");
        if((mode=="ram_store"||mode=="ssd_store")&&settings.at("workload").value("semantics","")=="versioned_region_v2"){
            auto cfg=Json{{"contract","versioned_region_v2"},{"media",settings}};
            require(!gpu_ra_open_v2(cfg.dump().c_str(),&v2)&&!gpu_ra_add_v2(v2,1,0,size),"v2 binding failed");
            transfer(0,image,true);
            int cycle=settings.at("cycle");require(cycle>=1&&cycle<=4,"invalid version");
            if(cycle>=2){
                auto next=image;
                for(U64 k=1;k<size;k+=2)next[k]^=128;
                transfer(0,next,true);
            }
            if(cycle>=3){
                Bytes suffix(image.begin()+size/2,image.end());
                transfer(size/2,suffix,true);
            }
            if(cycle==4)transfer(0,image,true);
        }else if(mode=="ram_store" || mode=="ssd_store") {
            api(ra_source_open(config.c_str(),image.data(),size,&session));
            auto cycle=settings.value("cycle",0);
            if(cycle) {
                auto replacement=image;
                for(U64 k=1;k<size;k+=2)replacement[k]^=128;
                api(ra_source_replace(session,replacement.data(),size));
                if(cycle==3)api(ra_source_replace(session,image.data(),size));
            }
        }
    }
    ~Region() {if(v2)gpu_ra_close_v2(&v2);if(session) ra_source_close(session);if(stream) cudaStreamDestroy(stream);}
    static bool observe(ggml_tensor* node,bool ask,void* user) {
        auto& r=*static_cast<Region*>(user);
        if(!r.active || node->op!=GGML_OP_MUL_MAT || !node->src[0] || node->src[0]->name!=r.name) return false;
        if(ask) r.before(node); else r.after(node);
        return true;
    }
    void before(ggml_tensor* node) {
        const auto* weight=node->src[0];
        require(!current && ggml_is_contiguous(weight) && weight->type==GGML_TYPE_F16 &&
                offset<=ggml_nbytes(weight) && split<=ggml_nbytes(weight)-offset &&
                (split==size||(second<=ggml_nbytes(weight)&&size-split<=ggml_nbytes(weight)-second)),"invalid selected matrix range");
        cudaPointerAttributes attr{};checked(cudaPointerGetAttributes(&attr,weight->data));
        require(attr.type==cudaMemoryTypeDevice,"selected weight must be CUDA-resident");
        auto* base=static_cast<std::uint8_t*>(weight->data);
        auto* destination=base+offset;
        checked(cudaDeviceSynchronize());checked(cudaMemcpy(scratch.data(),destination,split,cudaMemcpyDeviceToHost));
        if(split<size)checked(cudaMemcpy(scratch.data()+split,base+second,size-split,cudaMemcpyDeviceToHost));
        require(scratch==image,"registered GGUF bytes differ from live weight");
        if(mode!="native"&&!(v2&&settings.value("cycle",0)==2)){
            checked(cudaMemsetAsync(destination,0,split,stream));
            if(split<size)checked(cudaMemsetAsync(base+second,0,size-split,stream));
        }
        if(mode=="flip"||mode=="partial") {
            for(U64 k=1;k<(mode=="flip"?size:size/2);k+=2)scratch[k]^=128;
            copy_to_gpu(base,scratch);
        }
        if(v2){transfer(0,scratch);copy_to_gpu(base,scratch);}
        if(session) {
            U64 now=0,ticket=0,ready=0,length=0;int ok=0;
            api(ra_source_now(session,&now));api(ra_source_submit(session,0,size,now,0,&ticket));
            require(ticket!=0,"selected input backpressured");
            api(ra_source_resolve(session,ticket,scratch.data(),size,&ready,&length,&ok));
            require(ok && length==size,"Host rejected publication");
            checked(cudaMemcpyAsync(destination,scratch.data(),size,cudaMemcpyHostToDevice,stream));
            reads.push_back({{"ticket",ticket},{"arrival_ps",now},{"target_ready_ps",ready},{"h2d_bytes",size}});
        }
        checked(cudaStreamSynchronize(stream));current=node;
    }
    void after(ggml_tensor* node) {
        require(current==node,"consumer node generation mismatch");current=nullptr;
        Bytes result(ggml_nbytes(node));
        ggml_backend_tensor_get(node,result.data(),0,result.size());
        save(out/("consumer-"+std::to_string(++consumed)+".bin"),result.data(),result.size());
        if(mode=="poison"||mode=="flip"||mode=="partial"||settings.value("cycle",0)) {
            copy_to_gpu(static_cast<std::uint8_t*>(node->src[0]->data),image);
            checked(cudaStreamSynchronize(stream));
        }
    }
};
}
int main(int argc,char** argv) {
    try {
        require(argc==5,"usage: gpu-ra-source-llama model.gguf session.json selected.fp16 output");
        Region region(argv[2],argv[3],argv[4]);
        llama_backend_init();
        auto mp=llama_model_default_params();mp.n_gpu_layers=999;mp.split_mode=LLAMA_SPLIT_MODE_NONE;mp.main_gpu=0;
        std::unique_ptr<llama_model,decltype(&llama_model_free)> model(llama_model_load_from_file(argv[1],mp),llama_model_free);
        require(bool(model),"model load failed");
        auto cp=llama_context_default_params();cp.n_ctx=128;cp.n_batch=cp.n_ubatch=64;cp.n_seq_max=1;
        cp.n_threads=cp.n_threads_batch=4;cp.flash_attn_type=LLAMA_FLASH_ATTN_TYPE_DISABLED;
        cp.type_k=cp.type_v=GGML_TYPE_F16;cp.cb_eval=Region::observe;cp.cb_eval_user_data=&region;
        std::unique_ptr<llama_context,decltype(&llama_free)> ctx(llama_init_from_model(model.get(),cp),llama_free);
        require(bool(ctx),"context load failed");
        auto vocab=llama_model_get_vocab(model.get());
        const auto prompt=region.settings.at("prompt").get<std::string>();
        const int count=-llama_tokenize(vocab,prompt.data(),prompt.size(),nullptr,0,true,true);
        require(count>0,"empty prompt");
        std::vector<llama_token> input(count);require(llama_tokenize(vocab,prompt.data(),prompt.size(),input.data(),count,true,true)==count,"tokenization");
        std::unique_ptr<llama_batch_ext,decltype(&llama_batch_ext_free)> batch(llama_batch_ext_init(ctx.get()),llama_batch_ext_free);
        int position=0;Json tokens=Json::array();Json ranges=Json::array();
        for(unsigned i=0;i<region.settings.at("tokens").get<unsigned>();++i) {
            llama_batch_ext_clear(batch.get());
            for(auto token:input) {
                auto row=llama_batch_ext_add_token(batch.get(),0,token);
                require(row>=0 && llama_batch_ext_set_pos(batch.get(),row,&position),"invalid batch position");++position;
            }
            require(llama_batch_ext_set_output_logits(batch.get(),int(input.size())-1,true),"no output logits");
            region.active=true;
            require(!llama_process(ctx.get(),LLAMA_PROCESS_TYPE_DECODE,batch.get()),"decode failed");
            llama_synchronize(ctx.get());region.active=false;require(!region.current,"incomplete consumption");
            auto logits=llama_get_logits_ith(ctx.get(),-1);const int n=llama_vocab_n_tokens(vocab);
            require(logits && std::all_of(logits,logits+n,[](float v){return std::isfinite(v);}),"nonfinite logits");
            save(region.out/("logits-"+std::to_string(i)+".f32"),logits,n*sizeof(float));
            auto token=llama_token(std::max_element(logits,logits+n)-logits);tokens.push_back(token);input={token};
            auto memory=llama_get_memory(ctx.get());require(llama_memory_seq_pos_min(memory,0)==0 &&
                llama_memory_seq_pos_max(memory,0)==position-1,"invalid live KV range");ranges.push_back({0,position-1});
        }
        require(region.consumed>=tokens.size(),"configured tensor was not consumed");
        Json result={{"mode",region.mode},{"consumer_calls",region.consumed},{"tokens",tokens},{"kv_positions",ranges},
                     {"model_reads",region.reads},{"vocab_size",llama_vocab_n_tokens(vocab)}};
        if(region.v2)result["source"]=region.snapshot();
        if(region.session) {
            result["source"]=Json::parse(ra_source_stats(region.session));
            U64 bytes=0;
            for(const auto& read:region.reads) bytes+=read.at("h2d_bytes").get<U64>();
            result["source"]["media_statistics"]["delivered_h2d_bytes"]=bytes;
        }
        std::ofstream(region.out/"model.json")<<result.dump(2);
        return 0;
    } catch(const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
