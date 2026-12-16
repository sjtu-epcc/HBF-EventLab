#pragma once
#include "ggml.h"
#include <cstddef>
#include <cstdint>

// Host dispatch ABI. All variants use these same sites and the same callback.
struct gpu_ra_dispatch {
    const char* kind;
    const char* path;
    const ggml_tensor* node;
    const void* source;
    std::uint64_t bytes;
    const void* output;
    std::uint64_t output_bytes;
    const void* stream;
};
using gpu_ra_dispatch_fn=int (*)(void*,const gpu_ra_dispatch*);
extern "C" {
GGML_API int gpu_ra_bind_dispatch(gpu_ra_dispatch_fn,void*);
GGML_API int gpu_ra_emit_dispatch(const gpu_ra_dispatch*);
}
struct gpu_ra_rejected {};
inline void gpu_ra_before(const char* kind,const char* path,const ggml_tensor* node,const void* source,
                          std::uint64_t bytes,const void* output,std::uint64_t output_bytes,const void* stream) {
    const gpu_ra_dispatch e{kind,path,node,source,bytes,output,output_bytes,stream};
    if(gpu_ra_emit_dispatch(&e)!=0) throw gpu_ra_rejected{};
}
