#pragma once

#include <cuda_runtime.h>

// A distinct symbol per translation unit points at the same registered span and counters.
#define GPU_RA_PAGE_JOIN_IMPL(prefix, suffix) prefix##suffix
#define GPU_RA_PAGE_JOIN(prefix, suffix) GPU_RA_PAGE_JOIN_IMPL(prefix, suffix)
#define GPU_RA_PAGE_STATE GPU_RA_PAGE_JOIN(gpu_ra_page_state_, GPU_RA_PAGE_TU)
#define GPU_RA_PAGE_BIND GPU_RA_PAGE_JOIN(gpu_ra_page_bind_, GPU_RA_PAGE_TU)

extern "C" {
__device__ void* GPU_RA_PAGE_STATE = nullptr;

#ifdef _WIN32
__declspec(dllexport)
#endif
cudaError_t GPU_RA_PAGE_BIND(void* state) {
    return cudaMemcpyToSymbol(GPU_RA_PAGE_STATE, &state, sizeof(state));
}
#ifdef GPU_RA_SERIAL_GETROWS
__device__ void* gpu_ra_target_tile_gate = nullptr;
#ifdef _WIN32
__declspec(dllexport)
#else
__attribute__((visibility("default")))
#endif
cudaError_t gpu_ra_set_target_tile(void* state) {
    return cudaMemcpyToSymbol(gpu_ra_target_tile_gate,&state,sizeof(state));
}
#endif
}

#undef GPU_RA_PAGE_BIND
#undef GPU_RA_PAGE_STATE
#undef GPU_RA_PAGE_JOIN
#undef GPU_RA_PAGE_JOIN_IMPL
