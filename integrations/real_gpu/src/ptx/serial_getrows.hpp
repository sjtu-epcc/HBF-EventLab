#pragma once
#include "page_service.hpp"
#include <cstdint>

// A receiver is owned by the active framework session and outlives each synchronized launch.
enum class GpuRaTileEvent : unsigned { Query,Enter,Arm,Submitted,Done,Leave };
struct GpuRaGetRows {
    const void* source;
    const std::int32_t* indices;
    float* destination;
    void* stream;
    std::uint64_t columns,count,row_stride,index_stride,destination_stride;
    const std::int32_t* expected_indices=nullptr;
    std::uint64_t storage_bytes=0,ordinal=0,occurrence=0,column=0,lanes=0,offset=0,page=0;
};
using GpuRaTileReceiver=int (*)(void*,GpuRaTileEvent,GpuRaGetRows*);
extern "C" GPU_RA_DEVICE_API int gpu_ra_bind_tiles(GpuRaTileReceiver,void*);
extern "C" GPU_RA_DEVICE_API int gpu_ra_probe_getrows(const void*,const std::int32_t*,float*,std::uint64_t,std::uint64_t,void*);
