#include <cuda_fp16.h>
#include <cuda_runtime.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>

namespace gpu_ra::delivery {
using U64=std::uint64_t;
void check(cudaError_t status) {
    if(status!=cudaSuccess) throw std::runtime_error(cudaGetErrorString(status));
}
struct Signal { unsigned status; U64 generation,device_start,device_end; unsigned next; };
__device__ U64 stamp() { unsigned long long t; asm volatile("mov.u64 %0, %%globaltimer;" : "=l"(t));return t; }
__global__ void consume(Signal* signal,U64 ticket,const unsigned char* backing,unsigned char* observed,
                        float* output,unsigned bytes,unsigned width,bool wait) {
    if(wait && !threadIdx.x) {
        unsigned status=0;
        do { asm volatile("ld.acquire.sys.global.u32 %0, [%1];" : "=r"(status):"l"(&signal->status):"memory");
             if(!status) __nanosleep(128);
        } while(!status);
    }
    __syncthreads();
    if(wait && (signal->status!=1 || signal->generation!=ticket)) return;
    if(!threadIdx.x) signal->device_start=stamp();
    for(unsigned i=threadIdx.x;i<bytes;i+=blockDim.x) observed[i]=backing[i];
    for(unsigned row=threadIdx.x;row<bytes/(2*width);row+=blockDim.x) {
        float sum=0;
        for(unsigned j=0;j<width;++j)
            sum=__fadd_rn(sum,__fmul_rn(__half2float(reinterpret_cast<const __half*>(backing)[row*width+j]),
                                         static_cast<float>(static_cast<int>(j%7)-3)));
        output[row]=sum;
    }
    __syncthreads();
    if(!threadIdx.x) {
        signal->next=static_cast<unsigned>(backing[0]) | (static_cast<unsigned>(backing[1])<<8);
        signal->device_end=stamp();__threadfence_system();
    }
}
struct DeliveryGate {
    Signal *signal=nullptr,*device_signal=nullptr;
    unsigned char *stage=nullptr,*backing=nullptr,*output=nullptr;
    float* sums=nullptr;
    cudaStream_t io=nullptr,consumer=nullptr;
    cudaEvent_t returned=nullptr,finished=nullptr;
    unsigned bytes,width;
    U64 ticket=0,previous=0;
    bool model=false,target=false,copy=false,published=false;
    DeliveryGate(unsigned n,unsigned w):bytes(n),width(w) {
        if(!n || !w || w>n/2 || n%(2*w)) throw std::invalid_argument("invalid FP16 row extent");
        try {
            check(cudaStreamCreateWithFlags(&io,cudaStreamNonBlocking));
            check(cudaStreamCreateWithFlags(&consumer,cudaStreamNonBlocking));
            check(cudaEventCreateWithFlags(&returned,cudaEventDisableTiming));
            check(cudaEventCreateWithFlags(&finished,cudaEventDisableTiming));
            check(cudaHostAlloc(&signal,sizeof(Signal),cudaHostAllocMapped));*signal={};
            check(cudaHostGetDevicePointer(&device_signal,signal,0));
            check(cudaHostAlloc(&stage,n,cudaHostAllocDefault));
            check(cudaMalloc(&backing,n));check(cudaMalloc(&output,n));check(cudaMalloc(&sums,n/(2*w)*sizeof(float)));
        } catch(...) {close();throw;}
    }
    void close() noexcept {
        if(ticket && signal && !published) __atomic_store_n(&signal->status,2u,__ATOMIC_RELEASE);
        if(consumer) cudaStreamSynchronize(consumer);
        if(io) cudaStreamSynchronize(io);
        if(sums) cudaFree(sums);if(output) cudaFree(output);if(backing) cudaFree(backing);
        if(stage) cudaFreeHost(stage);if(signal) cudaFreeHost(signal);
        if(finished) cudaEventDestroy(finished);if(returned) cudaEventDestroy(returned);
        if(consumer) cudaStreamDestroy(consumer);if(io) cudaStreamDestroy(io);
    }
    ~DeliveryGate() {close();}
    void begin(U64 t,bool native,const void* data) {
        if(ticket || !t || t<=previous) throw std::logic_error("stale or active generation");
        check(cudaMemsetAsync(backing,0xa5,bytes,io));
        if(native) {std::memcpy(stage,data,bytes);check(cudaMemcpyAsync(backing,stage,bytes,cudaMemcpyHostToDevice,io));}
        check(cudaStreamSynchronize(io));
        *signal={0,t,0,0,0};ticket=previous=t;
        model=target=copy=false;published=native;
        consume<<<1,128,0,consumer>>>(device_signal,t,backing,output,sums,bytes,width,!native);
        check(cudaGetLastError());check(cudaEventRecord(finished,consumer));
    }
    void match(U64 t) const {if(!t || t!=ticket || published) throw std::logic_error("stale or already published generation");}
};
thread_local std::string last_error;
template<class F> int call(F f) {
    try {f();return 0;} catch(const std::exception& e) {last_error=e.what();return -1;}
}
}
using namespace gpu_ra::delivery;
extern "C" {
const char* ra_gate_error() {return last_error.c_str();}
int ra_gate_open(unsigned bytes,unsigned width,void** out) {return call([&]{*out=new DeliveryGate(bytes,width);});}
void ra_gate_close(DeliveryGate* g) {delete g;}
int ra_gate_begin(DeliveryGate* g,U64 t,const void* native) {return call([&]{g->begin(t,native!=nullptr,native);});}
int ra_gate_model(DeliveryGate* g,U64 t,int success) {
    return call([&]{g->match(t);if(!success || g->model) throw std::logic_error("Host completion refused");g->model=true;});
}
int ra_gate_target(DeliveryGate* g,U64 t) {
    return call([&]{g->match(t);if(!g->model || g->target) throw std::logic_error("invalid target-ready boundary");g->target=true;});
}
int ra_gate_copy(DeliveryGate* g,U64 t,const void* data,unsigned bytes) {
    return call([&]{g->match(t);if(g->copy || bytes!=g->bytes || !data) throw std::logic_error("wrong payload generation or size");
        std::memcpy(g->stage,data,bytes);
        check(cudaMemcpyAsync(g->backing,g->stage,bytes,cudaMemcpyHostToDevice,g->io));
        check(cudaEventRecord(g->returned,g->io));g->copy=true;});
}
int ra_gate_copy_done(DeliveryGate* g,U64 t) {
    return call([&]{g->match(t);if(!g->copy) throw std::logic_error("DMA not submitted");check(cudaEventSynchronize(g->returned));});
}
int ra_gate_publish(DeliveryGate* g,U64 t,int* ready) {
    return call([&]{g->match(t);*ready=0;if(!g->model || !g->target || !g->copy) return;
        const auto status=cudaEventQuery(g->returned);if(status==cudaErrorNotReady) return;check(status);
        __atomic_store_n(&g->signal->status,1u,__ATOMIC_RELEASE);g->published=true;*ready=1;});
}
int ra_gate_waiting(DeliveryGate* g,U64 t,int* waiting) {
    return call([&]{g->match(t);const auto status=cudaEventQuery(g->finished);
        if(status!=cudaErrorNotReady) check(status);*waiting=status==cudaErrorNotReady;});
}
int ra_gate_take(DeliveryGate* g,U64 t,void* bytes,float* sums,U64* start,U64* end,unsigned* next) {
    return call([&]{if(!t || g->ticket!=t || !g->published) throw std::logic_error("unpublished consumer");
        check(cudaEventSynchronize(g->finished));
        check(cudaMemcpy(bytes,g->output,g->bytes,cudaMemcpyDeviceToHost));
        check(cudaMemcpy(sums,g->sums,g->bytes/(2*g->width)*sizeof(float),cudaMemcpyDeviceToHost));
        *start=g->signal->device_start;*end=g->signal->device_end;*next=g->signal->next;g->ticket=0;});
}
}
