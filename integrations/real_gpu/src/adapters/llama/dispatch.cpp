#include "dispatch.hpp"
#include <algorithm>

namespace gpu_ra::llama_adapter {
using core::Json;
using core::U64;
Dispatch::Dispatch(const core::Inventory& inventory,std::set<size_t> selection,bool passthrough,bool tile_target,
                   std::function<bool(const std::string&)> ready):
    inventory_(inventory),selected_(std::move(selection)),passthrough_(passthrough),tile_target_(tile_target),region_ready_(std::move(ready)) {
    if(gpu_ra_bind_dispatch(callback,this)) core::fail("CONCURRENT_FRAMEWORK_SESSION",6);
}
Dispatch::~Dispatch() { gpu_ra_bind_dispatch(nullptr,nullptr); }
void Dispatch::begin(U64 epoch) {
    epoch_=epoch; node_index_=subdispatch_=0; current_=nullptr; active_=true;
    error_=nullptr; events_=Json::array(); touched_.clear(); pending_.clear(); derived_.clear(); conversions_.clear();
}
const core::Storage* Dispatch::lookup(const void* ptr,U64 bytes) const {
    if(!ptr) return nullptr;
    const U64 begin=reinterpret_cast<uintptr_t>(ptr),end=core::add(begin,std::max<U64>(1,bytes));
    for(auto index:selected_) {
        const auto& s=inventory_.storages().at(index);
        const auto limit=core::add(s.address,s.valid);
        if(begin<limit && end>s.address) {
            if(begin<s.address || end>limit) core::fail("INVALID_READ_FOOTPRINT",6);
            return &s;
        }
    }
    return nullptr;
}
void Dispatch::record(const std::string& kind,const std::string& path,const core::Storage* s,
                      const ggml_tensor* node,U64 bytes) {
    events_.push_back({{"kind",kind},{"path",path},{"epoch",std::to_string(epoch_)},
        {"consumer",node?ggml_get_name(node):consumer_},{"node_ordinal",std::to_string(node_index_)},
        {"subdispatch_ordinal",std::to_string(subdispatch_)},{"bytes",std::to_string(bytes)},
        {"storage",s?s->id:storage_}});
}
void Dispatch::visit(const gpu_ra_dispatch& e) {
    if(!active_) return;
    stage_=e.kind; path_=e.path; storage_.clear();
    const auto* node=e.node?e.node:current_;
    consumer_=node?ggml_get_name(node):"marker";
    const auto* s=lookup(e.source,e.bytes);
    if(s) storage_=s->id;
    if(stage_=="route") {
        if(!node) core::fail("UNKNOWN_SELECTED_DISPATCH",3);
        // Metadata views preserve the original bytes without submitting a read or write.
        const bool view=node->op==GGML_OP_RESHAPE || node->op==GGML_OP_VIEW ||
            node->op==GGML_OP_TRANSPOSE || node->op==GGML_OP_PERMUTE || node->op==GGML_OP_NONE;
        if(!view && lookup(e.output,e.output_bytes)) core::fail("SELECTED_STORAGE_WRITE",3);
        for(int slot=0;slot<GGML_MAX_SRC;++slot) {
            const auto* in=node->src[slot];
            const auto* weight=in?lookup(in->data,ggml_nbytes(in)):nullptr;
            if(!weight || view) continue;
            storage_=weight->id;
            if(tile_target_ && (slot!=0 || node->op!=GGML_OP_GET_ROWS)) core::fail("CLOCK_SCOPE_UNSUPPORTED",3);
            record("route",path_,weight,node,ggml_nbytes(in));
            if(!passthrough_ && (path_!="CUDA0" ||
                 !((slot==0 && (node->op==GGML_OP_MUL_MAT || node->op==GGML_OP_GET_ROWS)) ||
                   (slot==1 && node->op==GGML_OP_MUL)))) core::fail("UNKNOWN_SELECTED_DISPATCH",3);
        }
        return;
    }
    if(stage_=="node") {
        current_=node; ++node_index_; subdispatch_=0; pending_.clear(); conversions_.clear(); derived_.clear();
        return;
    }
    if(stage_=="submitted") {
        for(const auto& id:pending_) {storage_=id;record("submitted",path_,nullptr,node,0);touched_.insert(id);}
        pending_.clear(); return;
    }
    if(stage_=="library") {
        const auto it=derived_.find(e.source);
        const auto* original=node && node->src[0]?lookup(node->src[0]->data,ggml_nbytes(node->src[0])):nullptr;
        if(!s && !original && it==derived_.end()) return;
        if(original) storage_=original->id;
        if(!passthrough_) {
            if(s && region_ready_) {
                if(!region_ready_(s->id) || (path_!="cublasSgemm" && path_!="cublasGemmEx"))
                    core::fail("UNKNOWN_SELECTED_DISPATCH",3);
                pending_.insert(s->id);record("library",path_,s,node,e.bytes);return;
            }
            if(s) core::admit_raw(s->views.front().dtype,"opaque");
            if(!original || it==derived_.end()) core::fail("MISSING_CONVERSION_PRODUCER",3);
            core::admit_derived(it->second,original->generation,epoch_,reinterpret_cast<uintptr_t>(e.stream));
        }
        record("library",path_,original,node,e.bytes); return;
    }
    if(!s) {
        if(stage_=="copy" && lookup(e.output,e.output_bytes)) core::fail("SELECTED_STORAGE_WRITE",3);
        return;
    }
    ++subdispatch_;
    record(stage_,path_,s,node,e.bytes);
    if(stage_=="producer") {
        if(!passthrough_ && (path_!="ggml.convert.complete_submission" || !e.output ||
            conversions_[s->id]!=s->valid || e.output_bytes!=core::multiply(s->valid,2)))
            core::fail("MISSING_CONVERSION_PRODUCER",3);
        derived_[e.output]={s->id,s->generation,epoch_,reinterpret_cast<uintptr_t>(e.stream),true,false};
    } else if(stage_=="launch") {
        if(!passthrough_) {
            if(region_ready_ && !region_ready_(s->id)) core::fail("UNAUTHORIZED_STORAGE_READ",3);
            if(tile_target_) {
                if(path_!="llama.getrows_f16_serial_tile.v1" || s->views.front().dtype!="f16") core::fail("CLOCK_SCOPE_UNSUPPORTED",3);
            }else core::admit_raw(s->views.front().dtype,path_);
        }
        if(path_=="llama.convert_f16_f32.v1") conversions_[s->id]=core::add(conversions_[s->id],e.bytes);
        pending_.insert(s->id);
    } else if(!passthrough_ && (stage_=="copy" || stage_!="select" ||
                (path_!="ggml_cuda_mul_mat_cublas" && path_!="ggml_cuda_mul_mat_vec_f")))
        core::fail("UNKNOWN_SELECTED_DISPATCH",3);
}
int Dispatch::callback(void* ctx,const gpu_ra_dispatch* e) noexcept {
    auto& self=*static_cast<Dispatch*>(ctx);
    std::lock_guard<std::mutex> guard(self.lock_);
    if(!self.error_.is_null()) return 1;
    try { self.visit(*e); return 0; }
    catch(const core::Error& err) {
        self.error_={{"error_code",err.code},{"error_category",err.category},{"exit_code",std::to_string(err.exit_code)},
            {"stage",self.stage_},{"storage",self.storage_},{"consumer",self.consumer_},{"subdispatch",self.path_}};
    } catch(...) { self.error_={{"error_code","DISPATCH_CALLBACK_FAILURE"},{"error_category","RUNTIME_CONTRACT_FAILURE"},{"exit_code","6"}}; }
    return 1;
}
Json Dispatch::complete() {
    active_=false;
    return {{"hook_mode",passthrough_?"native_passthrough":"controlled"},{"epoch",std::to_string(epoch_)},
        {"events",events_},{"signature",core::hash(events_)},{"error",error_},{"synchronized_storages",touched_}};
}
}
