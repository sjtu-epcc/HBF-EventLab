#pragma once
#include <iostream>
#include "platform_support.hpp"
#include "hbflab/platform.hpp"
#include <hash/hash.h>
#include "llama.h"
#include "ggml-backend.h"
#include <cuda_runtime_api.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string_view>

#include "model_tensor.hpp"
#ifdef GPU_RA_SCOPED_MODEL
#include "inventory.hpp"
#endif

namespace gpu_ra {
using Clock=std::chrono::steady_clock;
inline double elapsed(Clock::time_point t) { return std::chrono::duration<double,std::milli>(Clock::now()-t).count(); }
inline void cuda_check(cudaError_t error) { require(error==cudaSuccess,cudaGetErrorString(error)); }
inline std::string bytes(const fs::path& path) {
    std::ifstream f(path,std::ios::binary);
    require(f.good(),"cannot open "+path.u8string());
    std::ostringstream data; data<<f.rdbuf();
    require(!f.bad(),"read failed: "+path.u8string());
    return data.str();
}
inline std::string digest(std::string_view input) {
    return hash_sha256_hex(input.data(), input.size());
}
inline constexpr const char* qwen_sha="74878aba1d10648eae3d6cfef822f8c59ce3217b3808b35fce2dd02d975952a2";
struct Arguments {
    fs::path model,media,output,verify,trace,table,save_table;
    std::string prompt,mode="result",scope;
    unsigned maximum=0,chunk=256;
    uint64_t budget=UINT64_MAX;
    bool native=false;
#ifdef GPU_RA_SCOPED_MODEL
    Json case_definition;
    Json expected_numerics;
    std::function<void(int,const std::vector<llama_token>&)> schedule;
#endif
};
inline uint64_t positive(const std::string& text,uint64_t maximum) {
    require(!text.empty() && text.find_first_not_of("0123456789")==std::string::npos,"expected a positive integer");
    auto n=std::stoull(text); require(n>=1 && n<=maximum,"value out of range"); return n;
}
inline Arguments arguments(int argc,char** argv,const std::string& method) {
    Arguments o; std::set<std::string> seen; bool prompt=false;
    for(int i=2;i<argc;++i) {
        std::string k=argv[i]; require(seen.insert(k).second,"duplicate option "+k);
        if(k=="--native-reference"){o.native=true;continue;}
        require(i+1<argc,"missing value for "+k); std::string v=argv[++i];
        if(k=="--method") require(v==method,"wrong installed adapter for "+v);
        else if(k=="--mode") o.mode=v;
        else if(k=="--model") o.model=fs::u8path(v);
        else if(k=="--media-config") o.media=fs::u8path(v);
        else if(k=="--output") o.output=fs::u8path(v);
        else if(k=="--verify-dir") o.verify=fs::u8path(v);
        else if(k=="--trace-dir") o.trace=fs::u8path(v);
        else if(k=="--trace-scope") o.scope=v;
        else if(k=="--trace-budget-bytes") o.budget=positive(v,UINT64_MAX);
        else if(k=="--trace-chunk-records") o.chunk=unsigned(positive(v,8192));
        else if(k=="--max-new-tokens") o.maximum=unsigned(positive(v,512));
        else if(k=="--compute-table" && method=="matrix") o.table=fs::u8path(v);
        else if(k=="--save-compute-table" && method=="matrix") o.save_table=fs::u8path(v);
        else if(k=="--prompt" || k=="--prompt-file") {
            require(!prompt,"choose one prompt source"); prompt=true;
            o.prompt=k=="--prompt" ? v : bytes(fs::u8path(v));
        } else throw std::invalid_argument("unsupported "+method+" option "+k);
    }
    require(!o.model.empty() && !o.media.empty() && prompt && o.maximum,"model, prompt, max-new-tokens and media-config are required");
    require(o.mode=="result" || o.mode=="record","unsupported "+method+" mode "+o.mode);
    if(o.mode=="record") require(!o.native && o.scope=="media" && !o.trace.empty(),"choose --trace-scope media and a new --trace-dir for online recording");
    else require(o.scope.empty() && o.trace.empty() && !seen.count("--trace-budget-bytes") && !seen.count("--trace-chunk-records"),"trace options require record mode");
    require(o.table.empty() || o.save_table.empty(),"choose an input table or save a fresh table");
    require(o.save_table.empty() || !fs::exists(o.save_table),"compute table output exists");
    std::set<fs::path> destinations;
    for(auto& d:{o.output,o.verify,o.trace}) if(!d.empty())
        require(!fs::exists(d) && destinations.insert(fs::absolute(d).lexically_normal()).second,"output/verify/trace must be distinct new directories");
    return o;
}
struct Weights {
    std::vector<const ggml_tensor*> tensors;
    Json layout=Json::array();
    std::map<const ggml_tensor*,size_t> index;
#ifdef GPU_RA_SCOPED_MODEL
    std::unique_ptr<llama_adapter::LoadedInventory> inventory;
    std::set<size_t> selected;
    Weights(llama_model* model,const fs::path& file,const std::string& sha,const Json& scope):
        inventory(std::make_unique<llama_adapter::LoadedInventory>(llama_adapter::enumerate(model,file,sha))) {
        selected=inventory->inventory.select(scope.at("include_names").get<std::vector<std::string>>(),
                    scope.at("exclude_names").get<std::vector<std::string>>());
        for(auto idx:selected) {
            const auto& s=inventory->inventory.storages().at(idx);
            const auto i=layout.size();
            layout.push_back({{"tensor",s.key},{"region_id",s.id},{"source_offset",0},{"source_bytes",s.valid},
                {"valid_bytes",s.valid},{"registered_bytes",core::align(s.valid,64)},{"global_base",s.logical},{"generation",s.generation}});
            for(const auto& [t,name]:inventory->tensors) for(const auto& v:s.views)
                if(v.name==name) {index.emplace(t,i);tensors.push_back(t);}
        }
    }
#endif
    explicit Weights(llama_model* model) {
        for(auto kind:{"gate","up","down"}) {
            std::string name="blk.10.ffn_"+std::string(kind)+".weight";
            auto* t=gpu_ra_find_tensor(model,name.c_str());
            require(t && t->data && t->type==GGML_TYPE_F16 && ggml_is_contiguous(t) &&
                    ggml_nbytes(t)==6291456 && t->ne[0]==(std::string(kind)=="down"?3072:1024) &&
                    t->ne[1]==(std::string(kind)=="down"?1024:3072),"unsupported matrix "+name);
            cudaPointerAttributes attr{}; cuda_check(cudaPointerGetAttributes(&attr,t->data));
            require(attr.type==cudaMemoryTypeDevice && attr.device==0,"matrix is outside CUDA0");
            const auto logical=(30+tensors.size())*6291456ull;
            layout.push_back({{"tensor",name},{"region_id",name},{"source_offset",0},{"source_bytes",ggml_nbytes(t)},
                {"valid_bytes",ggml_nbytes(t)},{"registered_bytes",ggml_nbytes(t)},{"global_base",logical}});
            index.emplace(t,tensors.size()); tensors.push_back(t);
        }
    }
};
struct Model {
    const Arguments& o;
    std::unique_ptr<llama_model,decltype(&llama_model_free)> model{nullptr,llama_model_free};
    const llama_vocab* vocab=nullptr;
    std::vector<llama_token> ids;
    std::unique_ptr<Weights> weights;
    Json effective;
    double load_ms=0;
    Model(const Arguments& options,const std::string& method):o(options) {
        const auto model_digest=file_sha256(o.model);
#ifdef GPU_RA_SCOPED_MODEL
        require(model_digest==o.case_definition.at("model").at("sha256"),"model SHA differs from the frozen case");
        require(std::getenv("NVIDIA_TF32_OVERRIDE") && std::string(std::getenv("NVIDIA_TF32_OVERRIDE"))=="0","requires TF32=0 at process entry");
        hbflab::platform::set_environment("GPU_RA_TOKEN_INPUT_ONLY","1");
        hbflab::platform::set_environment("LLAMA_GRAPH_REUSE_DISABLE","1");
        hbflab::platform::set_environment("GPU_RA_TILE_PROJECTIONS",o.native?"native":"timed");
#else
        require(model_digest==qwen_sha,"supported checkpoint is Qwen3-0.6B F16 with the published SHA-256");
#endif
        hbflab::platform::set_environment("GGML_CUDA_DISABLE_FUSION","1");
        hbflab::platform::set_environment("GGML_CUDA_DISABLE_GRAPHS","1");
        hbflab::platform::set_environment("GGML_CUDA_CUBLAS_COMPUTE_TYPE","f32");
        hbflab::platform::set_environment("NVIDIA_TF32_OVERRIDE","0");
        cuda_check(cudaSetDevice(0)); cudaDeviceProp prop{}; cuda_check(cudaGetDeviceProperties(&prop,0));
        require(prop.major*10+prop.minor==GPU_RA_TARGET_CC,"this adapter build requires " GPU_RA_PLATFORM);
        int driver=0,runtime=0; cuda_check(cudaDriverGetVersion(&driver)); cuda_check(cudaRuntimeGetVersion(&runtime));
        llama_backend_init(); auto start=Clock::now();
        auto mp=llama_model_default_params(); mp.n_gpu_layers=999; mp.split_mode=LLAMA_SPLIT_MODE_NONE; mp.main_gpu=0;
#ifdef GPU_RA_SCOPED_MODEL
        auto* gpu=ggml_backend_dev_by_type(GGML_BACKEND_DEVICE_TYPE_GPU);require(gpu,"GPU backend unavailable");
        llama_model_tensor_buft_override overrides[]={{"^token_embd\\.weight$",ggml_backend_dev_buffer_type(gpu)},{nullptr,nullptr}};
        mp.tensor_buft_overrides=overrides;
#endif
        model.reset(llama_model_load_from_file(o.model.u8string().c_str(),mp)); require(bool(model),"model loading failed");
        load_ms=elapsed(start);vocab=llama_model_get_vocab(model.get());
#ifdef GPU_RA_SCOPED_MODEL
        weights=std::make_unique<Weights>(model.get(),o.model,model_digest,o.case_definition.at("scope"));
#else
        weights=std::make_unique<Weights>(model.get());
#endif
        int n=-llama_tokenize(vocab,o.prompt.data(),int(o.prompt.size()),nullptr,0,true,true);
        require(n>0 && n<=256 && n+o.maximum-1<=512,"single prefill <=256 and context <=512 required");
        ids.resize(n); require(llama_tokenize(vocab,o.prompt.data(),int(o.prompt.size()),ids.data(),n,true,true)==n,"tokenization failed");
        effective={{"method",method},{"mode",o.mode},{"native_reference",o.native},{"model_sha256",model_digest},
            {"prompt_sha256",digest(o.prompt)},{"media_sha256",file_sha256(o.media)},{"max_new_tokens",o.maximum},
            {"adapter_sha256",file_sha256(loaded_module())},{"llama_sha256",file_sha256(loaded_module(Module::llama))},
            {"ggml_cuda_sha256",file_sha256(loaded_module(Module::cuda))},{"device",prop.name},
            {"driver_api",driver},{"runtime",runtime},{"kv","native F16"},{"data","layer 10 full FFN gate/up/down, original CUDA0 allocations"}};
#ifdef GPU_RA_SCOPED_MODEL
        effective["data"]="selected original CUDA0 weight storages from runtime inventory";
#endif
        new_directory(o.output); if(o.verify!=o.output) new_directory(o.verify);
    }
    ~Model(){weights.reset();model.reset();llama_backend_free();}
    using Boundary=std::function<void(int,bool)>;
    Json generate(ggml_backend_sched_eval_callback graph,void* user,const Boundary& boundary,bool witness) {
        auto cp=llama_context_default_params(); cp.n_ctx=512; cp.n_batch=cp.n_ubatch=256; cp.n_seq_max=1;
        cp.n_threads=cp.n_threads_batch=8; cp.flash_attn_type=LLAMA_FLASH_ATTN_TYPE_DISABLED;
        cp.type_k=cp.type_v=GGML_TYPE_F16; cp.cb_eval=graph; cp.cb_eval_user_data=user;
        std::unique_ptr<llama_context,decltype(&llama_free)> ctx(llama_init_from_model(model.get(),cp),llama_free);
        require(bool(ctx),"context creation failed");
        std::unique_ptr<llama_batch_ext,decltype(&llama_batch_ext_free)> batch(llama_batch_ext_init(ctx.get()),llama_batch_ext_free);
        require(bool(batch),"batch creation failed");
        auto input=ids; Json tokens=Json::array(), epochs=Json::array(); int position=0; std::string stop="max_new_tokens";
#ifdef GPU_RA_MATRIX_PROFILE
        Json logits_hashes=Json::array();
#endif
        for(unsigned i=0;i<o.maximum;++i) {
#ifdef GPU_RA_SCOPED_MODEL
            if(o.schedule) o.schedule(i,input);
#endif
            llama_batch_ext_clear(batch.get());
            for(auto t:input){auto row=llama_batch_ext_add_token(batch.get(),0,t);require(row>=0 && llama_batch_ext_set_pos(batch.get(),row,&position),"invalid position");++position;}
            require(llama_batch_ext_set_output_logits(batch.get(),int(input.size())-1,true),"logits selection failed");
            boundary(i,true);auto start=Clock::now();
            require(!llama_process(ctx.get(),LLAMA_PROCESS_TYPE_DECODE,batch.get()),"model execution failed");
            llama_synchronize(ctx.get());
            const auto wall_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count();
            double wall=elapsed(start);boundary(i,false);
            auto* l=llama_get_logits_ith(ctx.get(),-1); const int n=llama_vocab_n_tokens(vocab);
            require(l && std::all_of(l,l+n,[](float f){return std::isfinite(f);}),"missing or non-finite logits");
#ifdef GPU_RA_MATRIX_PROFILE
            logits_hashes.push_back(digest(std::string_view(reinterpret_cast<const char*>(l),size_t(n)*sizeof(float))));
#ifdef GPU_RA_SCOPED_MODEL
            if(!o.expected_numerics.is_null() && logits_hashes.back()!=o.expected_numerics.at("logits_sha256").at(i)) {
                if(!o.verify.empty()) {
                    std::ofstream mismatch(o.verify/("mismatched-logits-"+std::to_string(i)+".f32"),std::ios::binary);
                    mismatch.exceptions(std::ios::failbit|std::ios::badbit);
                    mismatch.write(reinterpret_cast<const char*>(l),n*sizeof(float));
                    mismatch.close();
                }
                std::cerr<<"Logits mismatch at epoch "<<i<<", expected "<<o.expected_numerics.at("logits_sha256").at(i)
                         <<", observed "<<logits_hashes.back()<<", observed argmax "<<(std::max_element(l,l+n)-l)<<'\n';
                core::fail("LOGITS_OR_TOKEN_MISMATCH",7);
            }
#endif
#endif
            if(witness && !o.verify.empty()) {
                std::ofstream f(o.verify/("logits-"+std::to_string(i)+".f32"),std::ios::binary);
                f.exceptions(std::ios::failbit|std::ios::badbit); f.write((const char*)l,n*sizeof(float)); f.close();
            }
            auto token=llama_token(std::max_element(l,l+n)-l); tokens.push_back(token);
            auto memory=llama_get_memory(ctx.get()); require(llama_memory_seq_pos_min(memory,0)==0 &&
                llama_memory_seq_pos_max(memory,0)==position-1,"invalid KV lifetime");
            epochs.push_back({{"epoch",i},{"input_count",input.size()},{"model_call_and_sync_ms",wall}});
#ifdef GPU_RA_SCOPED_MODEL
            epochs.back()["model_phase_wall_ns"]=std::to_string(wall_ns);
            if(!o.expected_numerics.is_null() && std::to_string(token)!=o.expected_numerics.at("tokens").at(i))
                core::fail("LOGITS_OR_TOKEN_MISMATCH",7);
            input={token};
#else
            if(llama_vocab_is_eog(vocab,token)){stop="eos";break;} input={token};
#endif
        }
        Json result={{"vocab_size",llama_vocab_n_tokens(vocab)},{"prompt_tokens",ids},{"tokens",tokens},{"stop",stop},{"epochs",epochs}};
#ifdef GPU_RA_MATRIX_PROFILE
        const auto size=llama_state_seq_get_size(ctx.get(),0);
        require(size && size<=128ull*1024*1024,"Invalid KV witness size");
        std::vector<uint8_t> kv(size);
        require(llama_state_seq_get_data(ctx.get(),kv.data(),size,0)==size,"Incomplete KV witness");
        Json token_strings=Json::array();for(const auto& t:tokens) token_strings.push_back(std::to_string(t.get<int>()));
        result["witness"]={{"logits_sha256",logits_hashes},{"tokens",token_strings},
            {"kv_bytes",std::to_string(size)},{"kv_sha256",digest(std::string_view(reinterpret_cast<const char*>(kv.data()),size))}};
        if(witness && !o.verify.empty()) {
            std::ofstream f; f.exceptions(std::ios::badbit|std::ios::failbit);
            f.open(o.verify/"kv.bin",std::ios::binary);f.write(reinterpret_cast<const char*>(kv.data()),size);f.close();
        }
#endif
        require(llama_memory_seq_rm(llama_get_memory(ctx.get()),0,0,-1) &&
            llama_memory_seq_pos_min(llama_get_memory(ctx.get()),0)<0 && llama_memory_seq_pos_max(llama_get_memory(ctx.get()),0)<0,"KV release failed");
        return result;
    }
};
inline Json adapter_info(const char* name) {
    return {{"method",name},{"platform",GPU_RA_PLATFORM},{"model_sha256",qwen_sha},
        {"model","Qwen3-0.6B F16"},{"layers",{10}},{"matrices",{"gate","up","down"}},{"kv","native F16"},
        {"modes",{"result","record"}},{"trace_scopes",{"media"}},{"replay",{"media"}},{"max_prefill_tokens",256},{"context",512}};
}
}
