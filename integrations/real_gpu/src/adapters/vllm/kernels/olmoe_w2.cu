#include <cuda_fp16.h>
#include <cuda_runtime.h>
#include <cstdint>

extern "C" {
__device__ void* gpu_ra_target_tile_gate = nullptr;

__global__ void olmoe_w2_f16(const __half* weight, const __half* activation, const int* ids,
                             const float* route, float* partial, __half* output, unsigned q,
                             unsigned row, unsigned chunk, unsigned expert) {
    const unsigned lane = threadIdx.x;
    if (ids[q] != static_cast<int>(expert)) {
        if (lane == 0 && gpu_ra_target_tile_gate)
            atomicMax_system(reinterpret_cast<unsigned*>(gpu_ra_target_tile_gate) + 17, 1u);
        return;
    }
    const unsigned k = 32 * chunk + lane;
    unsigned short bits;
    const __half* w = weight + row * 1024 + k;
    asm volatile("// OLMOE_W2_SOURCE_BEGIN\n\tld.global.u16 %0, [%1];\n\t// OLMOE_W2_SOURCE_END"
                 : "=h"(bits) : "l"(w) : "memory");
    float acc = chunk ? partial[row * 32 + lane] : 0.0f;
    acc = __fmaf_rn(__half2float(__ushort_as_half(bits)), __half2float(activation[q * 1024 + k]), acc);
    if (chunk != 31) {
        partial[row * 32 + lane] = acc;
        return;
    }
    #pragma unroll
    for (int delta = 16; delta; delta /= 2)
        acc = __fadd_rn(acc, __shfl_down_sync(0xffffffffu, acc, delta));
    if (!lane) output[q * 2048 + row] = __float2half_rn(__fmul_rn(acc, route[q]));
}
cudaError_t vllm_set_tile_gate(void* pointer) {
    return cudaMemcpyToSymbol(gpu_ra_target_tile_gate, &pointer, sizeof(pointer));
}
const void* olmoe_w2_function() { return reinterpret_cast<const void*>(olmoe_w2_f16); }
cudaError_t olmoe_launch(const void* w,const void* x,const int* ids,const float* route,float* scratch,void* out,
                         unsigned q,unsigned row,unsigned chunk,unsigned expert,cudaStream_t stream) {
    olmoe_w2_f16<<<1,32,0,stream>>>(static_cast<const __half*>(w),static_cast<const __half*>(x),ids,route,
                                    scratch,static_cast<__half*>(out),q,row,chunk,expert);
    return cudaGetLastError();
}
}
