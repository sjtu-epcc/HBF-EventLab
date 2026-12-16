#pragma once
#include <cuda_runtime.h>

namespace gpu_ra::tile {
using U=unsigned long long;
enum Pattern:unsigned { Linear,Legacy,Stride,Random,Hot,Shared,Chain };
struct Plan {
    unsigned size, count, width, warps, depth, op, schedule, offset, ctas, units, rows;
    const float* input=nullptr;
};
struct alignas(128) Mail {
    unsigned post,ready,consume,error,warp,pos,n;
    U access,published,visible,finished,compute,end;
    float dot[4],sum[4];
};
unsigned capacity();
void finalize(Mail*,unsigned char*,Plan,cudaStream_t);
void launch(Mail*,const unsigned char*,unsigned char*,Plan,cudaStream_t);
}
