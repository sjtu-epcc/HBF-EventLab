#pragma once
#include <cuda_runtime.h>
#include <cstdint>

namespace gpu_ra::warp {
using U=std::uint64_t;
constexpr unsigned producers=4, image_size=16384;
struct alignas(128) Slot {
    unsigned posted,ready,consumed,error;
    unsigned offset,bytes,destination,worker;
    U access,publish_begin,publish_end,wait_end,consume;
    U wait_total,wait_max,output_hash;
    U lane_end[32];
};
struct Layout {
    unsigned rounds,stride,work=0;
    __host__ __device__ unsigned count() const {return rounds*producers;}
    __host__ __device__ bool skew() const {return stride==1024;}
};
void launch(Slot*,const unsigned char*,unsigned char*,Layout,unsigned kind,unsigned level,cudaStream_t);
void latency(Slot*,const unsigned char*,unsigned*,unsigned,unsigned,cudaStream_t);
}
