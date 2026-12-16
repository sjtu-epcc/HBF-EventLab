#include "dispatch.hpp"
#include "scope_commands.hpp"
#include <cuda_runtime.h>
#include <memory>

namespace gpu_ra::llama_adapter {
namespace {
__global__ void read_marker(const unsigned* source,unsigned* marker) { *marker=*source+1; }
void checked(cudaError_t e) { if(e!=cudaSuccess) throw std::runtime_error(cudaGetErrorString(e)); }
}
Json marker_command(const std::string& variant) {
    if(variant!="selected_unknown" && variant!="unselected_unknown") core::fail("NONCANONICAL_OR_INVALID_FIELD",2);
    unsigned* data=nullptr;
    checked(cudaMalloc(&data,3*sizeof(unsigned)));
    std::unique_ptr<unsigned,decltype(&cudaFree)> mem(data,cudaFree);
    checked(cudaMemset(data,0,3*sizeof(unsigned)));
    core::View v;
    v.name="probe.weight"; v.dtype="f32"; v.root_bytes=v.extent=sizeof(unsigned);
    v.device_base=reinterpret_cast<uintptr_t>(data); v.generation=1;
    core::Inventory inventory(core::hash("admission-marker"),{v});
    const bool selected=variant=="selected_unknown";
    Dispatch dispatch(inventory,inventory.select({v.name}),false);
    dispatch.begin(1);
    const auto* source=selected?data:data+1;
    unsigned launches=0,value=0;
    try {
        gpu_ra_before("launch","unknown.marker",nullptr,source,sizeof(*source),data+2,sizeof(unsigned),nullptr);
        read_marker<<<1,1>>>(source,data+2); checked(cudaGetLastError()); ++launches;
    } catch(const gpu_ra_rejected&) {}
    checked(cudaDeviceSynchronize());
    checked(cudaMemcpy(&value,data+2,sizeof(value),cudaMemcpyDeviceToHost));
    const auto evidence=dispatch.complete();
    if(selected) {
        const auto& err=evidence.at("error");
        if(err.is_null() || err.at("error_code")!="UNKNOWN_SELECTED_DISPATCH" || value || launches)
            core::fail("MARKER_EVIDENCE_FAILURE",6);
        Json result=err; result["exit_code"]=3;
        result["scope_status"]="REJECTED_BEFORE_LAUNCH"; result["marker_after"]=std::to_string(value);
        result["refused_subdispatch_launches"]=std::to_string(launches); return result;
    }
    if(!evidence.at("error").is_null() || value!=1 || launches!=1) core::fail("MARKER_EVIDENCE_FAILURE",6);
    return {{"exit_code",0},{"marker_after",std::to_string(value)},{"subdispatch_launches",std::to_string(launches)},
            {"expanded_selected_scope",!evidence.at("events").empty()}};
}
}
