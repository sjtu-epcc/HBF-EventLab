#include <cuda_runtime.h>
#include <cstring>
#include <cstdint>
#include <chrono>
#include <thread>
struct alignas(64) Slot{
    unsigned posted,ready,used,offset,version,write;
    unsigned char data[4096],observed[4096];
};
__device__ void publish_rw(unsigned* p,unsigned v){
    asm volatile("st.release.sys.global.u32 [%0], %1;"::"l"(p),"r"(v):"memory");
}
__device__ unsigned observe_rw(unsigned* p){
    unsigned v;asm volatile("ld.acquire.sys.global.u32 %0, [%1];":"=r"(v):"l"(p):"memory");return v;
}
__global__ void mailbox(Slot* m,unsigned count,unsigned period,unsigned width){
    unsigned w=threadIdx.x/32,lane=threadIdx.x%32;
    for(unsigned i=w;i<count;i+=8){
        Slot& s=m[i];unsigned group=i/period;bool write=(i+1)%period==0;
        if(!lane){s.write=write;s.version=1+group;s.offset=(write?group:(group+3))%4*4096;}
        if(write)for(unsigned j=lane;j<width;j+=32)s.data[j]=(i*17+j)&255;
        __syncwarp();
        if(!lane)publish_rw(&s.posted,i+1);
    }
    __syncthreads();
    for(unsigned i=w;i<count;i+=8){
        Slot& s=m[i];
        unsigned result=0;
        if(!lane)while(!(result=observe_rw(&s.ready)))__nanosleep(512);
        result=__shfl_sync(0xffffffff,result,0);
        if(result!=i+1)return;
        for(unsigned j=lane;j<width;j+=32)s.observed[j]=s.data[j];
        __syncwarp();
        if(!lane)publish_rw(&s.used,i+1);
    }
}
extern "C" Slot* rw_start(unsigned n,unsigned period,unsigned width){
    if(!n||n>256||!period||period>n||n%period||width>4096||width%64||!width)return nullptr;
    Slot* m=nullptr;Slot* gpu=nullptr;
    if(cudaHostAlloc(&m,n*sizeof(Slot),cudaHostAllocMapped)!=cudaSuccess)return nullptr;
    if(cudaHostGetDevicePointer(&gpu,m,0)!=cudaSuccess){cudaFreeHost(m);return nullptr;}
    std::memset(m,0,n*sizeof(Slot));
    mailbox<<<1,256>>>(gpu,n,period,width);
    if(cudaGetLastError()!=cudaSuccess){cudaFreeHost(m);return nullptr;}
    return m;
}
extern "C" int rw_get(Slot* m,unsigned i,unsigned* meta,void* data,unsigned len){
    auto& s=m[i];
    auto start=std::chrono::steady_clock::now();
    while(!__atomic_load_n(&s.posted,__ATOMIC_ACQUIRE)){
        if(std::chrono::steady_clock::now()-start>std::chrono::seconds(5))return 1;
        std::this_thread::yield();
    }
    if(len>4096||s.posted!=i+1)return 2;
    meta[0]=s.write;meta[1]=s.version;meta[2]=s.offset;
    if(s.write)std::memcpy(data,s.data,len);
    return 0;
}
extern "C" int rw_return(Slot* m,unsigned i,const void* data,unsigned len){
    auto& s=m[i];
    if(len>4096||__atomic_load_n(&s.ready,__ATOMIC_ACQUIRE))return 1;
    if(!s.write)std::memcpy(s.data,data,len);
    __atomic_store_n(&s.ready,i+1,__ATOMIC_RELEASE);
    return 0;
}
extern "C" int rw_end(Slot* m,unsigned count,unsigned width,int aborting){
    if(aborting)for(unsigned i=0;i<count;i++)__atomic_store_n(&m[i].ready,~0u,__ATOMIC_RELEASE);
    int bad=cudaDeviceSynchronize()!=cudaSuccess;
    if(!aborting)for(unsigned i=0;i<count;i++)
        bad+=m[i].used!=i+1||std::memcmp(m[i].observed,m[i].data,width);
    cudaFreeHost(m);
    return bad;
}
