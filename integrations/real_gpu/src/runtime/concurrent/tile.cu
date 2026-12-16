#include "tile.hpp"
#include <cuda_fp16.h>
#include <stdexcept>
namespace gpu_ra::tile {
__device__ inline U timer(){
    U t;
    asm volatile("mov.u64 %0, %%globaltimer;" : "=l"(t) :: "memory");
    return t;
}
__device__ inline void send(unsigned* p,unsigned v){
    asm volatile("st.release.sys.global.u32 [%0], %1;" :: "l"(p),"r"(v):"memory");
}
__device__ inline unsigned see(unsigned* p){
    unsigned v;
    asm volatile("ld.acquire.sys.global.u32 %0, [%1];":"=r"(v):"l"(p):"memory");
    return v;
}

__device__ void publish(Mail* m, Plan p, unsigned k){
    auto& s=m[k];s.access=timer();s.warp=k%p.warps;
    s.pos=p.offset+k*p.width;s.n=p.width;
    s.published=timer();send(&s.post,k+1);
}
__device__ void math(Mail* m,const unsigned char* src,Plan p,unsigned k){
    auto& s=m[k];
    auto lane=threadIdx.x%32;
    if(!lane)s.compute=timer();
    __syncwarp();
    const auto* w=reinterpret_cast<const __half*>(src+k*p.width);
    // Two tiles per logical row, with one or four activation columns.
    for(unsigned col=0;col<4;++col){
        float v=0;
        const unsigned tile=p.offset/p.width+k;
        if(!p.op)v=__half2float(w[0])*(lane==0);
        else if((p.op!=1||!col)&&(p.op!=3||((tile/2+col)%3))) {
            for(unsigned j=lane;j<p.width/2;j+=32){
                int a=int((j+(tile%2)*512+col*3)%13)-6;
                float x=p.input?p.input[col*1024+(tile%2)*512+j]:float(a)/8;
                v+=__half2float(w[j])*x;
            }
        }
        for(int i=16;i;i/=2)v+=__shfl_down_sync(0xffffffff,v,i);
        if(!lane)s.dot[col]=v;
    }
    __syncwarp();
    if(!lane)s.end=timer();
}
__global__ void deliver(Mail* m,const unsigned char* src,unsigned char* dst,Plan p){
    unsigned w=blockIdx.x*4+threadIdx.x/32,lane=threadIdx.x%32;
    if(w<p.count&&!lane)publish(m,p,w);
    __syncwarp();
    for(unsigned k=w;k<p.count;k+=p.warps){
        auto& s=m[k];
        if(!lane){
            auto start=timer();
            unsigned gen;
            while(!(gen=see(&s.ready))&&timer()-start<2000000000ULL)__nanosleep(128);
            if(gen!=k+1)send(&s.error,1);
            s.visible=timer();
        }
        __syncwarp();
        if(__shfl_sync(0xffffffff,lane?0:see(&s.error),0))return;
        unsigned pos=k*p.width;
        for(unsigned j=lane;j<p.width;j+=32)dst[pos+j]=src[pos+j];
        __syncwarp();
        if(!lane){
            s.finished=timer();send(&s.consume,k+1);
            if(p.schedule!=1&&k+p.warps<p.count)publish(m,p,k+p.warps);
        }
        __syncwarp();
        if(p.schedule)math(m,dst,p,k);
        if(!lane&&p.schedule==1&&k+p.warps<p.count)publish(m,p,k+p.warps);
        __syncwarp();
    }
}
__global__ void complete(Mail* m,const unsigned char* src,Plan p){
    for(unsigned k=blockIdx.x*4+threadIdx.x/32;k<p.count;k+=p.warps)math(m,src,p,k);
}
__global__ void reduce(Mail* m,unsigned n){
    unsigned i=(blockIdx.x*blockDim.x+threadIdx.x)*2;
    if(i<n)for(unsigned c=0;c<4;c++)m[i].sum[c]=m[i].dot[c]+m[i+1].dot[c];
}
unsigned capacity(){
    cudaDeviceProp prop{};int device,blocks;
    if(cudaGetDevice(&device)!=cudaSuccess||cudaGetDeviceProperties(&prop,device)!=cudaSuccess||
       !prop.cooperativeLaunch||cudaOccupancyMaxActiveBlocksPerMultiprocessor(&blocks,deliver,128,0)!=cudaSuccess)return 0;
    return prop.multiProcessorCount*blocks;
}
void launch(Mail* m,const unsigned char* src,unsigned char* dst,Plan p,cudaStream_t stream){
    void* args[]={&m,&src,&dst,&p};
    auto e=cudaLaunchCooperativeKernel((void*)deliver,p.ctas,128,args,0,stream);
    if(e!=cudaSuccess)throw std::runtime_error(cudaGetErrorString(e));
}
// A first launch of a different kernel may synchronize during module loading.
// Never submit that kernel while deliver still waits for CPU publications.
void finalize(Mail* m,unsigned char* dst,Plan p,cudaStream_t stream){
    if(!p.schedule)complete<<<p.ctas,128,0,stream>>>(m,dst,p);
    reduce<<<(p.count+255)/256,128,0,stream>>>(m,p.count);
}
}
