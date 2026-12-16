#pragma once
#include <cstdint>
#include <cuda_runtime_api.h>
#include <stdexcept>
namespace gpu_ra::versioned {
using Word=std::uint64_t;
using Consumer=void(*)(const void*,void*,unsigned,Word,Word,Word);
inline void cuda_ok(cudaError_t e){if(e!=cudaSuccess)throw std::runtime_error(cudaGetErrorString(e));}
struct Buffer {
    void* ptr=nullptr;
    explicit Buffer(Word n){cuda_ok(cudaMalloc(&ptr,n));}
    Buffer(const Buffer&)=delete;
    ~Buffer(){if(ptr)cudaFree(ptr);}
};
// Explicit service entry. The payload is read from a CUDA producer. Consumers
// never see the staging buffer until the physical transfer has completed.
int serve(const char* path,const char* output,const char* frontend,Consumer);
void tile_consume(const void*,void*,unsigned,Word,Word,Word);
}
