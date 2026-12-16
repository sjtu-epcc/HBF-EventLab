#include "layout.hpp"
namespace gpu_ra::layout {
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
__device__ unsigned position(Plan p,unsigned k,unsigned prior){
    unsigned blocks=(p.size+p.width-1)/p.width;
    unsigned x=(k+p.seed)*2654435761u;
    x^=x>>16;
    switch(p.pattern){
    case Legacy:return k%4*4096+k/4*128;
    case Stride:return (U(k)*p.step%blocks)*p.width;
    case Random:return x%blocks*p.width;
    case Hot:return (x%100<p.hot ? x/100%max(1u,blocks/8) : x/100%blocks)*p.width;
    case Shared:return (k/p.share%blocks)*p.width;
    case Chain:return prior%blocks*p.width;
    default:return k%blocks*p.width;
    }
}
__device__ void post(Mail* m,Plan p,unsigned k,unsigned prior){
    auto& s=m[k];
    s.access=timer();
    s.warp=k%p.warps;
    s.pos=position(p,k,prior);
    s.n=min(p.width,p.size-s.pos);
    send(&s.post,k+1);
    s.published=timer();
}
// Every logical request has one permanent generation. Only lane zero publishes.
// Scan all ready lanes of work to avoid waiting behind an unadmitted ticket.
__global__ void collect(Mail* m,const unsigned char* src,unsigned char* dst,Plan p){
    const unsigned w=threadIdx.x/32,lane=threadIdx.x%32, span=p.warps*p.depth;
    unsigned active[8],left=0,base=w;
    if(!lane)for(unsigned d=0;d<p.depth;d++){
        unsigned k=active[d]=w+d*p.warps;
        if(k<p.count){post(m,p,k,w);++left;}
    }
    U last=timer();
    while(__shfl_sync(0xffffffff,left,0)){
        unsigned choice=8,k=p.count;
        if(!lane){
            for(unsigned d=0;d<p.depth;d++){
                unsigned i=active[d];
                if(i>=p.count)continue;
                auto flag=see(&m[i].ready);
                if(!flag)continue;
                if(flag!=i+1){send(&m[i].error,1);choice=9;break;}
                choice=d;k=i;m[k].visible=timer();break;
            }
            if(choice==8){
                if(timer()-last>1000000000ULL)choice=9;
                else __nanosleep(128);
            }
        }
        choice=__shfl_sync(0xffffffff,choice,0);
        if(choice==9)return;
        if(choice==8)continue;
        k=__shfl_sync(0xffffffff,k,0);
        unsigned n=__shfl_sync(0xffffffff,lane?0:m[k].n,0);
        unsigned off=k*p.width;
        for(unsigned i=lane;i<n;i+=32)dst[off+i]=src[off+i];
        __syncwarp();
        if(!lane){
            auto& s=m[k];
            s.finished=timer();send(&s.consume,k+1);
            last=s.finished;
            unsigned i=k+span;
            if(p.group){
                active[choice]=p.count;
                if(!--left){
                    base+=span;
                    for(unsigned d=0;d<p.depth;d++){
                        i=active[d]=base+d*p.warps;
                        if(i<p.count){post(m,p,i,0);++left;}
                    }
                }
            }else{
                active[choice]=i;
                if(i<p.count)post(m,p,i,p.pattern==Chain?src[off]:0);
                else --left;
            }
        }
        __syncwarp();
    }
}
void launch(Mail* m,const unsigned char* src,unsigned char* dst,Plan p,cudaStream_t stream){
    collect<<<1,p.warps*32,0,stream>>>(m,src,dst,p);
}
}
