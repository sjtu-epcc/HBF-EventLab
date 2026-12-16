#include "inventory.hpp"
#include "ggml.h"
#include "gguf.h"
#include <cuda_runtime.h>
#include <memory>
#include <set>

extern "C" LLAMA_API size_t gpu_ra_model_weight_count(const llama_model*);
extern "C" LLAMA_API const ggml_tensor* gpu_ra_model_weight_at(const llama_model*,size_t,const char**);

namespace gpu_ra::llama_adapter {
LoadedInventory enumerate(llama_model* model,const std::filesystem::path& file,const std::string& sha) {
    std::unique_ptr<gguf_context,decltype(&gguf_free)> gguf(
        gguf_init_from_file(file.u8string().c_str(),{true,nullptr}),gguf_free);
    if(!gguf) core::fail("MODEL_INVENTORY_UNAVAILABLE",5);
    std::vector<core::View> views;
    std::map<const ggml_tensor*,std::string> tensors;
    std::set<int64_t> found;
    const auto count=gpu_ra_model_weight_count(model);
    for(size_t i=0;i<count;++i) {
        const char* name=nullptr;
        const auto* tensor=gpu_ra_model_weight_at(model,i,&name);
        if(!name || !tensor || !tensor->data) core::fail("MISSING_RUNTIME_BINDING",5);
        const auto* root=tensor;
        std::set<const ggml_tensor*> parents;
        while(root->view_src) {
            if(!parents.insert(root).second) core::fail("UNKNOWN_ALIAS_OVERLAP",3);
            root=root->view_src;
        }
        const char* root_name=ggml_get_name(root);
        auto index=gguf_find_tensor(gguf.get(),root_name);
        if(index<0) index=gguf_find_tensor(gguf.get(),name);
        if(index<0 || !root->data || gguf_get_tensor_size(gguf.get(),index)!=ggml_nbytes(root))
            core::fail("RUNTIME_ORIGIN_MISMATCH",5);
        found.insert(index);
        cudaPointerAttributes attr{};
        if(cudaPointerGetAttributes(&attr,root->data)!=cudaSuccess) core::fail("MISSING_RUNTIME_BINDING",5);
        core::View v;
        v.name=name;
        v.root_key=gguf_get_tensor_name(gguf.get(),index);
        v.file_base=core::add(gguf_get_data_offset(gguf.get()),gguf_get_tensor_offset(gguf.get(),index));
        v.root_bytes=ggml_nbytes(root);
        v.device_base=reinterpret_cast<uintptr_t>(root->data);
        const auto address=reinterpret_cast<uintptr_t>(tensor->data);
        if(address<v.device_base) core::fail("UNKNOWN_ALIAS_OVERLAP",3);
        v.offset=address-v.device_base;
        v.extent=ggml_nbytes(tensor);
        v.dtype=ggml_type_name(tensor->type);
        v.contiguous=ggml_is_contiguous(tensor);
        v.device=attr.type==cudaMemoryTypeDevice?attr.device:-1;
        v.generation=1;
        for(int dim=0;dim<ggml_n_dims(tensor);++dim) {
            if(tensor->ne[dim]<=0) core::fail("NONCANONICAL_OR_INVALID_FIELD",2);
            v.shape.push_back(tensor->ne[dim]); v.strides.push_back(tensor->nb[dim]);
        }
        tensors.emplace(tensor,name);
        views.push_back(std::move(v));
    }
    if(found.size()!=size_t(gguf_get_n_tensors(gguf.get()))) core::fail("INCOMPLETE_MODEL_INVENTORY",5);
    return {core::Inventory(sha,std::move(views)),std::move(tensors)};
}
}
