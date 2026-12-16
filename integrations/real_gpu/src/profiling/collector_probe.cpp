#include "activity.hpp"
#include "storage.hpp"
#include "platform_support.hpp"
#include "page_service.hpp"
#include <cuda.h>
#include <cuda_runtime.h>
#include <algorithm>
#include <memory>

namespace gpu_ra::profiling {
Json collector_probe(const fs::path& cat,const fs::path& lib) {
    const auto spec=read_json(cat).at("fixtures").at("COLLECTOR_V1");
    std::vector<Span> spans;
    for(const auto& interval:spec.at("cpu_union").at("intervals_ns"))
        spans.emplace_back(core::number(interval.at(0)),core::number(interval.at(1)));
    const auto synthetic=union_ps(spans);
    require(std::to_string(synthetic)==spec.at("cpu_union").at("expected_union_ps"),"interval reducer mismatch");
    auto cuda_check=[](cudaError_t rc) {if(rc!=cudaSuccess) throw std::runtime_error(cudaGetErrorString(rc));};
    struct Buffers {std::uint16_t* source=nullptr;float* out=nullptr;~Buffers(){cudaFree(out);cudaFree(source);}} buf;
    constexpr size_t count=4096;
    cuda_check(cudaSetDevice(0));cuda_check(cudaMalloc(&buf.source,2*count));cuda_check(cudaMalloc(&buf.out,4*count));
    std::vector<std::uint16_t> ones(count,0x3c00);
    cuda_check(cudaMemcpy(buf.source,ones.data(),ones.size()*2,cudaMemcpyHostToDevice));
    auto conversion=[&] {
        cuda_check(static_cast<cudaError_t>(gpu_ra_convert_f16(buf.source,buf.out,count)));
        cuda_check(cudaDeviceSynchronize());
    };
    conversion();
    std::vector<float> warm(count);cuda_check(cudaMemcpy(warm.data(),buf.out,count*sizeof(float),cudaMemcpyDeviceToHost));
    require(std::all_of(warm.begin(),warm.end(),[](float x){return x==1.0f;}),"warmup conversion failed");
    CUcontext ctx=nullptr;require(cuCtxGetCurrent(&ctx)==CUDA_SUCCESS && ctx,"CUDA context unavailable");
    const auto hash=file_sha256(lib);Json rejected=Json::object();
    const auto negative=[&](const std::string& name,const std::string& wanted,auto work) {
        try {work();}
        catch(const ActivityError& err) {if(err.what()==wanted){rejected[name]=wanted;return;}throw;}
        throw std::runtime_error("accepted invalid collector fixture "+name);
    };
    negative("cupti_header_library_mismatch","CUPTI_API_MISMATCH",[&]{Collector wrong(lib,hash,header_api()+1,0,ctx);});
    Collector collector(lib,hash,header_api(),0,ctx);
    negative("dropped_activity_record","PROFILE_ACTIVITY_DROPPED",[&]{validate_records(1,0,collector.context_id(),0,collector.context_id());});
    negative("foreign_context_or_device_activity","PROFILE_ACTIVITY_CONTEXT_MISMATCH",[&]{validate_records(0,0,collector.context_id(),0,collector.context_id()+1);});
    collector.begin();
    negative("overlapping_collection_windows","PROFILE_WINDOW_OVERLAP",[&]{collector.begin();});
    conversion();const auto known=collector.end_after_framework_sync();
    collector.begin();cuda_check(cudaDeviceSynchronize());const auto empty=collector.end_after_framework_sync();
    require(known.count && known.union_ps && !known.dropped && !empty.count && !empty.union_ps && !empty.dropped,"invalid empty/nonempty activity windows");
    return {{"status","passed"},{"header_runtime_api",header_api()},{"cupti_path",lib.u8string()},{"cupti_sha256",hash},
        {"cpu_union_ps",std::to_string(synthetic)},{"warmup_collector_enabled",false},{"known_records",std::to_string(known.count)},
        {"known_union_ps",std::to_string(known.union_ps)},{"empty_records",std::to_string(empty.count)},{"empty_union_ps",std::to_string(empty.union_ps)},
        {"dropped",std::to_string(known.dropped+empty.dropped)},{"negative_cases",rejected}};
}
}
