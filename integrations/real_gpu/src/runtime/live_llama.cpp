#include <chrono>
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

extern "C" void* ra_live19_open(const unsigned char*,size_t,const char*);
extern "C" const char* ra_live19_read(void*,void*);
extern "C" void ra_live19_close(void*);
namespace {
using Json=nlohmann::json;
using Bytes=std::vector<std::uint8_t>;
using U64=std::uint64_t;
namespace fs=std::filesystem;
void require(bool ok,const char* message) {if(!ok) throw std::runtime_error(message);}
void checked(cudaError_t status) {if(status!=cudaSuccess) throw std::runtime_error(cudaGetErrorString(status));}
void save(const fs::path& path,const void* data,std::size_t bytes) {
    std::ofstream out(path,std::ios::binary);out.exceptions(std::ios::failbit|std::ios::badbit);
    out.write(static_cast<const char*>(data),bytes);
}

struct Matrix {
    Bytes image;
    U64 offset=0;
    void *session=nullptr, *ready=nullptr, *generation=nullptr;
    ~Matrix(){if(session)ra_live19_close(session);if(ready)cudaFree(ready);}
};
struct Region {
    Json settings,reads=Json::array();
    fs::path out;
    std::string mode;
    std::map<std::string,Matrix> matrices;
    ggml_tensor* current=nullptr;
    bool active=false;
    unsigned consumed=0;
    Region(const Json& j):settings(j),out(j.at("out").get<std::string>()),mode(j.at("condition")){
        const bool media=mode=="timing_only"||mode=="ram_store"||mode=="ssd_store";
        require(media||mode=="native"||mode=="ready"||mode=="poison","unknown online mode");
        require(j.at("parts").is_array()&&!j.at("parts").empty(),"empty binding");
        for(auto& part:j.at("parts")){
            if(media) {
                const auto& cfg=part.at("cfg");
                require(cfg.at("data_mode")==mode,"job and source modes differ");
                if(mode=="timing_only")
                    require(cfg.at("workload").at("object")==part.at("name"),"resident tensor name mismatch");
            }
            auto name=part.at("name").get<std::string>();
            require(!matrices.count(name),"duplicate binding");
            auto& m=matrices[name];
            m.offset=part.at("offset");m.image.resize(part.at("size").get<U64>());
            std::ifstream in(part.at("path").get<std::string>(),std::ios::binary);
            require(bool(in.read((char*)m.image.data(),m.image.size())),"bad reference");
            if(mode=="ready"){
                checked(cudaMalloc(&m.ready,m.image.size()));
                checked(cudaMemcpy(m.ready,m.image.data(),m.image.size(),cudaMemcpyHostToDevice));
            }
            if(media){
                m.session=ra_live19_open(m.image.data(),m.image.size(),part.at("cfg").dump().c_str());
                if(!m.session)throw std::runtime_error(ra_live19_read(nullptr,nullptr));
            }
        }
    }
    static bool observe(ggml_tensor* node,bool ask,void* user){
        auto& r=*static_cast<Region*>(user);
        if(!r.active||node->op!=GGML_OP_MUL_MAT||!node->src[0])return false;
        auto* w=node->src[0];auto it=r.matrices.find(w->name);
        if(it==r.matrices.end())return false;
        auto& m=it->second;
        auto* dest=static_cast<unsigned char*>(w->data)+m.offset;
        auto n=m.image.size();
        checked(cudaDeviceSynchronize());
        if(ask){
            require(!r.current&&w->type==GGML_TYPE_F16&&ggml_is_contiguous(w)&&m.offset<=ggml_nbytes(w)&&n<=ggml_nbytes(w)-m.offset,"bad binding");
            cudaPointerAttributes a{};checked(cudaPointerGetAttributes(&a,dest));
            require(a.type==cudaMemoryTypeDevice&&(!m.generation||m.generation==dest),"stale allocation");
            m.generation=dest;
            Bytes check(n);checked(cudaMemcpy(check.data(),dest,n,cudaMemcpyDeviceToHost));
            require(check==m.image,"live GGUF mismatch");
            if(r.mode!="native"&&r.mode!="timing_only")checked(cudaMemset(dest,0,n));
            Json row={{"name",w->name},{"bytes",n},{"cleared",r.mode!="native"&&r.mode!="timing_only"}};
            if(r.mode!="native"&&r.mode!="timing_only"){
                checked(cudaMemcpy(check.data(),dest,n,cudaMemcpyDeviceToHost));
                require(std::all_of(check.begin(), check.end(),[](unsigned char v){return v==0;}),"clear incomplete");
            }
            if(m.ready)checked(cudaMemcpy(dest,m.ready,n,cudaMemcpyDeviceToDevice));
            if(m.session){
                auto result=Json::parse(ra_live19_read(m.session,dest));
                if(result.contains("error"))throw std::runtime_error(result.dump());
                row["source"]=result;
            }
            if(r.mode!="poison"){
                checked(cudaMemcpy(check.data(),dest,n,cudaMemcpyDeviceToHost));require(check==m.image,"selected mismatch");
            }
            r.reads.push_back(row);r.current=node;
        }else{
            require(r.current==node,"mismatched consume");r.current=nullptr;
            Bytes result(ggml_nbytes(node));ggml_backend_tensor_get(node,result.data(),0,result.size());
            save(r.out/("consumer-"+std::to_string(++r.consumed)+".bin"),result.data(),result.size());
            if(r.mode=="poison")checked(cudaMemcpy(dest,m.image.data(),n,cudaMemcpyHostToDevice));
        }
        return true;
    }
};
}
int main(int argc,char** argv) {
    try {
        require(argc==3,"model and job list");Json jobs;std::ifstream(argv[2])>>jobs;
        auto tick=[](){return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();};
        auto load_start=tick();
        llama_backend_init();
        auto mp=llama_model_default_params();mp.n_gpu_layers=999;mp.split_mode=LLAMA_SPLIT_MODE_NONE;mp.main_gpu=0;
        std::unique_ptr<llama_model,decltype(&llama_model_free)> model(llama_model_load_from_file(argv[1],mp),llama_model_free);
        require(bool(model),"model load failed");
        for(auto& job:jobs){
        auto init_start=tick();Region region(job);
        auto cp=llama_context_default_params();cp.n_ctx=256;cp.n_batch=cp.n_ubatch=64;cp.n_seq_max=1;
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
        Json times=Json::array();auto init_end=tick();Json input_ids=input;
        int position=0;Json tokens=Json::array();Json ranges=Json::array();
        for(unsigned i=0;i<region.settings.at("tokens").get<unsigned>();++i) {
            llama_batch_ext_clear(batch.get());
            for(auto token:input) {
                auto row=llama_batch_ext_add_token(batch.get(),0,token);
                require(row>=0 && llama_batch_ext_set_pos(batch.get(),row,&position),"invalid batch position");++position;
            }
            require(llama_batch_ext_set_output_logits(batch.get(),int(input.size())-1,true),"no output logits");
            auto a=tick();region.active=true;
            require(!llama_process(ctx.get(),LLAMA_PROCESS_TYPE_DECODE,batch.get()),"decode failed");
            auto b=tick();llama_synchronize(ctx.get());auto c=tick();times.push_back({a,b,c});region.active=false;require(!region.current,"incomplete consumption");
            auto logits=llama_get_logits_ith(ctx.get(),-1);const int n=llama_vocab_n_tokens(vocab);
            require(logits && std::all_of(logits,logits+n,[](float v){return std::isfinite(v);}),"nonfinite logits");
            save(region.out/("logits-"+std::to_string(i)+".f32"),logits,n*sizeof(float));
            auto token=llama_token(std::max_element(logits,logits+n)-logits);tokens.push_back(token);input={token};
            if(!i&&job.contains("forced_decode"))input={job.at("forced_decode").get<llama_token>()};
            auto memory=llama_get_memory(ctx.get());require(llama_memory_seq_pos_min(memory,0)==0 &&
                llama_memory_seq_pos_max(memory,0)==position-1,"invalid live KV range");ranges.push_back({0,position-1});
            Bytes kv(llama_state_seq_get_size(ctx.get(),0));
            require(kv.size()>0&&llama_state_seq_get_data(ctx.get(),kv.data(),kv.size(),0)==kv.size(),"sequence state unavailable");
            save(region.out/("kv-"+std::to_string(i)+".bin"),kv.data(),kv.size());
        }
        require(region.consumed>=tokens.size(),"configured tensor was not consumed");
        Json result={{"mode",region.mode},{"consumer_calls",region.consumed},{"tokens",tokens},{"kv_positions",ranges},
                     {"load_ns",init_start-load_start},{"init_ns",init_end-init_start},{"clocks_ns",times},{"input_ids",input_ids},{"model_reads",region.reads},{"vocab_size",llama_vocab_n_tokens(vocab)}};
        std::ofstream(region.out/"model.json")<<result.dump(2);
        std::cout<<region.out<<std::endl;
        }
        return 0;
    } catch(const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
