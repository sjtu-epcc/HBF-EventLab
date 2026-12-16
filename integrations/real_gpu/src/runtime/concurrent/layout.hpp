#pragma once
#include <cuda_runtime.h>

namespace gpu_ra::layout {
using U=unsigned long long;
enum Pattern:unsigned { Linear,Legacy,Stride,Random,Hot,Shared,Chain };
struct Plan {
    unsigned size, count, width, warps, depth, pattern, step, seed, share, hot, group;
};
struct alignas(128) Mail {
    unsigned post,ready,consume,error,warp,pos,n;
    U access,published,visible,finished;
};
void launch(Mail*,const unsigned char*,unsigned char*,Plan,cudaStream_t);
}
