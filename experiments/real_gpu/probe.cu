// CUDA consumer of the immutable-image API. Same system-scope protocol as warp.cu.
#include "session_c.hpp"
#include <cuda_runtime.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

using U = uint64_t;
using Word = unsigned;
struct Slot {
    Word posted, ready, seen, result;
    U start, computed, acquired, consumed;
};
static void check(bool ok, const char *why) {
    if (!ok) throw std::runtime_error(why);
}
static void gpu(cudaError_t e) { check(e == cudaSuccess, cudaGetErrorString(e)); }
static void api(int e) { if (e) throw std::runtime_error(ra_source_error()); }
static U now() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}
__device__ U stamp() {
    unsigned long long t;
    asm volatile("mov.u64 %0, %%globaltimer;" : "=l"(t) :: "memory");
    return t;
}
__device__ Word chain(Word x, Word n) {
    for (Word j=0;j<n;j++)
        asm volatile("mad.lo.u32 %0, %0, 1664525, 1013904223;" : "+r"(x));
    return x;
}

template<bool gated>
__global__ void consume(Slot *slots, const Word *weights, Word width, Word stride, Word spread, Word loops, bool serial) {
    Word b=blockIdx.x, lane=threadIdx.x;
    Slot &s=slots[b];
    Word x=17+lane;
    if (gated && lane==0)
        asm volatile("st.release.sys.global.u32 [%0], %1;" :: "l"(&s.posted),"r"(b+1):"memory");
    __syncwarp();
    U start=stamp();
    if (!serial) x=chain(x,loops);
    U computed=stamp();
    Word ready=0;
    if (gated && lane==0) {
        do {
            asm volatile("ld.acquire.sys.global.u32 %0,[%1];":"=r"(ready):"l"(&s.ready):"memory");
            if (!ready) __nanosleep(128);
        } while (!ready && stamp()-start < 120000000000ULL);
    }
    ready=__shfl_sync(0xffffffff,ready,0);
    if (gated && ready!=b+1) return;
    U acquired=stamp();
    Word y=0;
    for (Word j=lane;j<width;j+=32) {
        Word v;
        asm volatile("ld.global.cg.u32 %0,[%1];":"=r"(v):"l"(weights+((b%spread)*stride+(b/spread)*1048576)+j):"memory");
        y+=v*((j%31)+1);
    }
    Word sum=serial ? chain(x+y,loops) : x+y;
    for(int delta=16;delta;delta/=2)
        sum+=__shfl_down_sync(0xffffffff,sum,delta);
    if (!lane) {
        s.result=sum; s.seen=ready; s.start=start; s.computed=computed;
        s.acquired=acquired; s.consumed=stamp();
    }
}

// Each 512 KiB CTA reads a contiguous slice in 32-parent windows.
static U fetch(void* h, size_t off, size_t bytes, unsigned char* buf, bool delivery,
               U overlap, U &count) {
    const size_t step=std::min<size_t>(4096,bytes);
    U complete=0;
    for (size_t p=0;p<bytes;p+=32*step) {
        U arrival, tickets[32];
        api(ra_source_now(h,&arrival));
        unsigned n=std::min<size_t>(32,(bytes-p)/step);
        for(unsigned i=0;i<n;i++) {
            api(ra_source_submit(h,off+p+i*step,step,arrival,0,&tickets[i]));
            check(tickets[i],"credit refused");
        }
        if (overlap) api(ra_source_advance(h,arrival+overlap));
        for(unsigned i=0;i<n;i++) {
            U done, returned;
            int success;
            api(ra_source_resolve(h,tickets[i],buf+p+i*step,step,&done,&returned,&success));
            check(success && returned==(delivery?step:0) && done>=arrival,"bad completion");
            complete=std::max(complete,done);
            ++count;
        }
    }
    return complete;
}

int main(int argc,char **argv) try {
    check(argc==10,"probe MODE CTAS BYTES LOOPS SERIAL COST_PS WINDOW STRIDE SPREAD");
    std::string mode=argv[1];
    unsigned blocks=std::stoul(argv[2]), bytes=std::stoul(argv[3]);
    unsigned loops=std::stoul(argv[4]), width=bytes/4;
    bool serial=std::stoi(argv[5]);
    U cost=std::stoull(argv[6]);
    const bool gate=mode!="native", delivery=mode=="ram_store"||mode=="ssd_store";
    const bool media=delivery||mode=="timing_only";
    Word window=std::stoul(argv[7]), stride=std::stoul(argv[8])/4, spread=std::stoul(argv[9]);
    auto offset=[&](Word b) { return (b%spread)*stride+(b/spread)*1048576; };
    size_t size=(size_t(offset(blocks-1)+width)*4+4095)/4096*4096;
    std::vector<Word> image(size/4);
    for(unsigned i=0;i<image.size();i++) image[i]=i*2654435761u+53;
    cudaStream_t work,copy;
    gpu(cudaStreamCreateWithFlags(&work,cudaStreamNonBlocking));
    gpu(cudaStreamCreateWithFlags(&copy,cudaStreamNonBlocking));
    Slot *host,*dev;
    Word *data;
    unsigned char *buf;
    gpu(cudaHostAlloc(&host,sizeof(Slot)*blocks,cudaHostAllocMapped));
    gpu(cudaHostGetDevicePointer(&dev,host,0));
    gpu(cudaHostAlloc(&buf,bytes,cudaHostAllocDefault));
    gpu(cudaMalloc(&data,size));
    gpu(cudaMemcpy(data,image.data(),size,cudaMemcpyHostToDevice));
    // Load both kernel variants outside the measured interval.
    gpu(cudaFuncSetAttribute(consume<true>,cudaFuncAttributePreferredSharedMemoryCarveout,0));
    gpu(cudaFuncSetAttribute(consume<false>,cudaFuncAttributePreferredSharedMemoryCarveout,0));
    consume<false><<<blocks,32,0,work>>>(dev,data,width,stride,spread,loops,serial);
    gpu(cudaStreamSynchronize(work));
    memset(host,0,sizeof(Slot)*blocks);
    if(delivery) gpu(cudaMemset(data,0xa5,size));
    gpu(cudaDeviceSynchronize());
    void *h=nullptr;
    U origin=0,end=0,complete=0,parents=0;
    if(media) {
        api(ra_source_open("session.json",(unsigned char*)image.data(),size,&h));
        api(ra_source_now(h,&origin));
    }
    std::vector<U> posts(blocks), releases(blocks);
    U begin=now();
    if(gate) consume<true><<<blocks,32,0,work>>>(dev,data,width,stride,spread,loops,serial);
    else consume<false><<<blocks,32,0,work>>>(dev,data,width,stride,spread,loops,serial);
    gpu(cudaGetLastError());
    if(window>1) {
        // Cold, disjoint sectors. Admission follows an actual GPU publication.
        for(unsigned first=0;first<blocks;first+=window) {
            U arrival,tickets[32];
            api(ra_source_now(h,&arrival));
            for(unsigned b=first;b<first+window;b++) {
                while(__atomic_load_n(&host[b].posted,__ATOMIC_ACQUIRE)!=b+1)
                    check(now()-begin<120000000000ULL,"CTA timeout");
                posts[b]=now();
                api(ra_source_submit(h,offset(b)*4,64,arrival,0,&tickets[b-first]));
                check(tickets[b-first],"credit refused");
            }
            for(unsigned b=first;b<first+window;b++) {
                U done,returned;
                int ok;
                api(ra_source_resolve(h,tickets[b-first],buf,64,&done,&returned,&ok));
                check(ok && !returned && done>=arrival,"bad sector");
                complete=std::max(done,complete);
                parents++;
                releases[b]=now();
                __atomic_store_n(&host[b].ready,b+1,__ATOMIC_RELEASE);
            }
        }
    } else if(gate) for(unsigned b=0;b<blocks;b++) {
        while(__atomic_load_n(&host[b].posted,__ATOMIC_ACQUIRE)!=b+1)
            check(now()-begin<120000000000ULL,"GPU post timeout");
        posts[b]=now();
        if(media) {
            complete=fetch(h,offset(b)*4,bytes,buf,delivery,serial?0:cost,parents);
            if(delivery) {
                gpu(cudaMemcpyAsync(data+b*width,buf,bytes,cudaMemcpyHostToDevice,copy));
                gpu(cudaStreamSynchronize(copy));
            }
        }
        releases[b]=now();
        __atomic_store_n(&host[b].ready,b+1,__ATOMIC_RELEASE);
    }
    gpu(cudaStreamSynchronize(work));
    if(media && serial && cost) api(ra_source_advance(h,complete+cost));
    U core=now()-begin;
    if(media) {
        api(ra_source_now(h,&end));
        auto stats=ra_source_stats(h);
        check(stats,"missing stats");
        std::ofstream("stats.json")<<stats;
        ra_source_close(h);
    }
    std::ofstream events("gate.csv");
    events<<"cta,post_host_ns,release_host_ns,seen,start_gpu_ns,computed_gpu_ns,acquire_gpu_ns,consume_gpu_ns,result,expected\n";
    for(unsigned b=0;b<blocks;b++) {
        Word ref=0;
        for(unsigned lane=0;lane<32;lane++) {
            Word x=17+lane,y=0;
            for(unsigned j=lane;j<width;j+=32) y+=image[offset(b)+j]*((j%31)+1);
            if(serial)x+=y;
            for(unsigned j=0;j<loops;j++) x=x*1664525+1013904223;
            ref+=serial?x:x+y;
        }
        auto s=host[b];
        events<<b<<','<<posts[b]<<','<<releases[b]<<','<<s.seen<<','<<s.start<<','<<s.computed
              <<','<<s.acquired<<','<<s.consumed<<','<<s.result<<','<<ref<<'\n';
        check(s.result==ref && s.seen==(gate?b+1:0),"stale data or missing gate");
    }
    std::ofstream("probe.json")<<"{\"core_ns\":"<<core<<",\"origin\":"<<origin<<",\"end\":"<<end
        <<",\"complete\":"<<complete<<",\"parents\":"<<parents<<",\"bytes\":"<<bytes*blocks<<"}\n";
    gpu(cudaFree(data)); gpu(cudaFreeHost(buf)); gpu(cudaFreeHost(host));
    return 0;
} catch(const std::exception &e) {
    fprintf(stderr,"%s\n",e.what());
    return 1;
}
