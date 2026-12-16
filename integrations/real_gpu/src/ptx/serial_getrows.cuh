// Included in the pinned getrows translation unit, after the original scalar kernel definition.
#include "serial_getrows.hpp"
#include "gpu_ra_hook.h"
#include <algorithm>
#include <limits>
#include <mutex>
#include <vector>
namespace {
std::mutex gpu_ra_tiles_bind_mutex;
GpuRaTileReceiver gpu_ra_tiles_receiver=nullptr;
void* gpu_ra_tiles_user=nullptr;

bool gpu_ra_serial_rows(const half* source,const int32_t* indices,float* destination,
                        int64_t columns,int64_t count,int64_t index_d1,int64_t index_d2,size_t row_stride,
                        size_t nb02,size_t nb03,size_t nb10,size_t nb11,size_t nb12,
                        size_t nb1,size_t nb2,size_t nb3,cudaStream_t stream) {
    GpuRaTileReceiver receiver;void* user;
    {std::lock_guard<std::mutex> guard(gpu_ra_tiles_bind_mutex);receiver=gpu_ra_tiles_receiver;user=gpu_ra_tiles_user;}
    if(!receiver) return false;
    GpuRaGetRows call{source,indices,destination,stream,uint64_t(columns),uint64_t(count),row_stride,nb10,nb1};
    const int selected=receiver(user,GpuRaTileEvent::Query,&call);
    if(!selected) return false;
    if(selected!=1 || columns<=0 || count<=0 || index_d1!=1 || index_d2!=1 || !call.expected_indices || !call.storage_bytes ||
       uint64_t(columns)>UINT64_MAX/4 || row_stride!=2*uint64_t(columns) || nb10!=4 || nb1!=4*uint64_t(columns) ||
       call.storage_bytes%row_stride || uint64_t(count)>UINT64_MAX/nb1) throw gpu_ra_rejected{};
    auto emit=[&](GpuRaTileEvent e){if(receiver(user,e,&call)) throw gpu_ra_rejected{};};
    auto checked=[](cudaError_t status){if(status!=cudaSuccess) throw gpu_ra_rejected{};};
    const auto overlaps=[](const void* a,uint64_t as,const void* b,uint64_t bs) {
        const auto p=reinterpret_cast<uintptr_t>(a),q=reinterpret_cast<uintptr_t>(b);
        return !as || !bs || as>UINT64_MAX-p || bs>UINT64_MAX-q || (p<q+bs && q<p+as);
    };
    if(overlaps(source,call.storage_bytes,indices,call.count*4) ||
       overlaps(destination,nb1*call.count,source,call.storage_bytes) || overlaps(destination,nb1*call.count,indices,call.count*4))
        throw gpu_ra_rejected{};
    // Confirm the actual device token upload before arming any tile.
    std::vector<int32_t> actual(call.count);
    checked(cudaMemcpyAsync(actual.data(),indices,actual.size()*sizeof(int32_t),cudaMemcpyDeviceToHost,stream));
    checked(cudaStreamSynchronize(stream));
    if(!std::equal(actual.begin(),actual.end(),call.expected_indices)) throw gpu_ra_rejected{};
    emit(GpuRaTileEvent::Enter);
    const auto one=init_fastdiv_values(1);
    const ggml_cuda_kernel_launch_params params={dim3(1,1,1),dim3(32,1,1),0,stream};
    for(uint64_t t=0;t<call.count;++t) {
        const int32_t row=actual[t];
        if(row<0 || uint64_t(row)>=call.storage_bytes/row_stride) throw gpu_ra_rejected{};
        for(uint64_t col=0;col<call.columns;) {
            const uint64_t off=uint64_t(row)*row_stride+2*col;
            const uint64_t n=std::min<uint64_t>({32,call.columns-col,(4096-off%4096)/2});
            if(!n || n>(call.storage_bytes-off)/2) throw gpu_ra_rejected{};
            call.occurrence=t;call.column=col;call.lanes=n;call.offset=off;call.page=off/4096;
            emit(GpuRaTileEvent::Arm);
            gpu_ra_before("launch","llama.getrows_f16_serial_tile.v1",nullptr,source+col,2*n,destination+t*call.columns+col,4*n,stream);
            ggml_cuda_kernel_launch(k_get_rows_float<half,float>,params,source+col,indices+t,destination+t*call.columns+col,
                int64_t(n),int64_t(1),one,nb1/4,nb2/4,nb3/4,row_stride,nb02,nb03,nb10/4,nb11/4,nb12/4);
            checked(cudaGetLastError());
            emit(GpuRaTileEvent::Submitted);
            checked(cudaStreamSynchronize(stream));
            emit(GpuRaTileEvent::Done);
            ++call.ordinal;col+=n;
        }
    }
    emit(GpuRaTileEvent::Leave);
    return true;
}
}
extern "C" GPU_RA_DEVICE_API int gpu_ra_bind_tiles(GpuRaTileReceiver receiver,void* user) {
    std::lock_guard<std::mutex> guard(gpu_ra_tiles_bind_mutex);
    if(receiver && gpu_ra_tiles_receiver) return 1;
    gpu_ra_tiles_user=user;gpu_ra_tiles_receiver=receiver;return 0;
}
