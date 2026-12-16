#include "warp.hpp"

namespace gpu_ra::warp {
__device__ inline U clock_gpu() {
    unsigned long long t;
    asm volatile("mov.u64 %0, %%globaltimer;" : "=l"(t) :: "memory");
    return t;
}
__device__ inline void publish(unsigned* p,unsigned x) {
    asm volatile("st.release.sys.global.u32 [%0], %1;" :: "l"(p),"r"(x) : "memory");
}
__device__ inline unsigned observe(unsigned* p) {
    unsigned x;
    asm volatile("ld.acquire.sys.global.u32 %0, [%1];" : "=r"(x) : "l"(p) : "memory");
    return x;
}
// kind 0 reads native input, 1 records accesses to already-ready input,
// 2 waits for HBF-selected bytes. Each independent warp owns its own mailbox.
// One slot per generation prevents ABA when a fast warp issues its next read.
template<unsigned kind>
__global__ void gather(Slot* slots,const unsigned char* input,unsigned char* result,
                       Layout layout,unsigned level) {
    const unsigned w=threadIdx.x/32, lane=threadIdx.x%32;
    U total=0,longest=0;
    unsigned next=w,acc=lane+1;
    for(unsigned i=0;i<layout.rounds;++i) {
        const unsigned k=i*producers+w;
        Slot& s=slots[k];
        const unsigned bytes=layout.skew()?(w?32:1024):128;
        // In the skewed fixture warp 0 has 16 distinct keys. Warps 1..3
        // intentionally request overlapping halves of one 64-byte key.
        const unsigned address=layout.skew()?(w?4096+64*i+32*(w==2):1024*i)
                                                  :4096*w+128*(layout.work==8?next:i);
        const unsigned dest=(layout.skew()||layout.work==8)?k*layout.stride:address;
        if constexpr(kind!=0) {
            if(lane==0) {
                const U start=clock_gpu();
                if(level>=2)s.access=start;
                s.worker=w; s.offset=address; s.bytes=bytes; s.destination=dest;
                if(level>=2)s.publish_begin=clock_gpu();
                publish(&s.posted,k+1);
                if(level>=2)s.publish_end=clock_gpu();
                if constexpr(kind==2) {
                    unsigned ready=0;
                    while(!(ready=observe(&s.ready))) {
                        if(clock_gpu()-start>1000000000ULL) {
                            publish(&s.error,1); break;
                        }
                        __nanosleep(128);
                    }
                    if(ready!=k+1)publish(&s.error,2);
                }
                if(level) {
                    const U now=clock_gpu(),dt=now-start;
                    total+=dt;
                    if(dt>longest)longest=dt;
                    if(level>=2)s.wait_end=now;
                }
            }
            __syncwarp();
            if(observe(&s.error))return;
        }
        const auto* src=input+(kind==2?k*layout.stride:address);
        unsigned word=0;
        for(unsigned j=lane*4;j<bytes;j+=128) {
            unsigned value;
            asm volatile("ld.global.cg.u32 %0,[%1];":"=r"(value):"l"(src+j):"memory");
            *reinterpret_cast<unsigned*>(result+dest+j)=value;
            word=value;
        }
        if constexpr(kind!=0) {
            if(level==3)s.lane_end[lane]=clock_gpu();
            __syncwarp();
            if(!lane){
                if(level>=2)s.consume=clock_gpu();
                if(level && i+1==layout.rounds){
                    s.wait_total=total;
                    s.wait_max=longest;
                }
                publish(&s.consumed,k+1);
            }
        }
        if(layout.work && i+1<layout.rounds){
            unsigned head=__shfl_sync(0xffffffff,word,0);
            next=head&31;
            const unsigned loops=layout.work==8?8+(head&15):32+16*(i%5);
            acc+=word;
            #pragma unroll 1
            for(unsigned j=0;j<loops;++j){acc=acc*1664525u+1013904223u;acc^=acc>>13;}
            if(!lane)slots[k].output_hash=acc;
            __syncwarp();
        }
    }
}
// Companion to latency_validation/latency_bench.cu. One reader warp,
// 16 distinct pages, one or four live loads; independent ALU warps 1..3.
__global__ void latency_kernel(Slot* slots,const unsigned char* bytes,unsigned* result,
                               unsigned width,unsigned iters) {
    unsigned tid=threadIdx.x,sum=0,page=0;
    if(tid<32){
        for(unsigned i=0;i<16;i+=width){
            if(!tid)for(unsigned j=0;j<width;++j){
                auto& s=slots[i+j];
                s.access=clock_gpu();s.offset=(width==1?page:i+j)*4096;
                s.bytes=128;s.worker=0;s.publish_begin=clock_gpu();
                publish(&s.posted,i+j+1);s.publish_end=clock_gpu();
            }
            __syncwarp();
            if(!tid)for(unsigned j=0;j<width;++j){
                auto& s=slots[i+j];
                unsigned ready;
                while(!(ready=observe(&s.ready))){
                    if(clock_gpu()-s.access>1000000000ULL){publish(&s.error,1);break;}
                    __nanosleep(128);
                }
                if(ready!=i+j+1)publish(&s.error,2);
                s.wait_end=clock_gpu();
            }
            __syncwarp();
            for(unsigned j=0;j<width;++j){
                asm volatile("ld.global.cg.u32 %0,[%1];":"=r"(page):"l"(bytes+(i+j)*128+4*tid):"memory");
                sum+=page;
            }
            __syncwarp();
            if(!tid)for(unsigned j=0;j<width;++j){
                slots[i+j].consume=clock_gpu();publish(&slots[i+j].consumed,i+j+1);
            }
        }
    }
    if(width==1)__syncthreads();
    if(tid>=32){
        sum=tid+1;
        U start=clock_gpu();
        #pragma unroll 1
        for(unsigned j=0;j<iters;++j){sum=sum*1664525u+1013904223u;sum^=sum>>13;}
        // Store before the final marker to enforce the data dependency.
        result[tid]=sum;
        __syncwarp();
        if(tid%32==0){slots[tid/32].lane_end[0]=start;slots[tid/32].lane_end[1]=clock_gpu();}
    }
    if(width==4)__syncthreads();
    result[tid]=sum;
}
void latency(Slot* s,const unsigned char* input,unsigned* output,unsigned width,unsigned iters,cudaStream_t stream){
    latency_kernel<<<1,128,0,stream>>>(s,input,output,width,iters);
}
void launch(Slot* s,const unsigned char* input,unsigned char* result,Layout l,
            unsigned kind,unsigned level,cudaStream_t stream) {
    if(kind==0)gather<0><<<1,128,0,stream>>>(s,input,result,l,level);
    else if(kind==1)gather<1><<<1,128,0,stream>>>(s,input,result,l,level);
    else gather<2><<<1,128,0,stream>>>(s,input,result,l,level);
}
}
