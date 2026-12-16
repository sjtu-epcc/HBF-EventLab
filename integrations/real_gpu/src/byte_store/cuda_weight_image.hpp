#pragma once
#include "weight_image.hpp"
#include <cuda_runtime_api.h>
#include <chrono>
#include <cstring>

namespace gpu_ra {
class CudaWeightImage {
    WeightImage image_;
    std::uint8_t* pinned_=nullptr;
    cudaStream_t copy_=nullptr;
    std::uint64_t d2h_=0,h2d_=0;
    static void check(cudaError_t e) {
        if(e!=cudaSuccess) throw std::runtime_error(std::string("weight DMA: ")+cudaGetErrorString(e));
    }
public:
    static std::filesystem::path path_for(std::filesystem::path path,const std::string& adapter) {
        if(!path.empty()) return path;
        const char* run=std::getenv("GPU_RA_RUN_DIR");
        auto root=run?std::filesystem::u8path(run):std::filesystem::current_path();
        auto stamp=std::chrono::steady_clock::now().time_since_epoch().count();
        return root/(adapter+"-weights-"+std::to_string(stamp));
    }
    CudaWeightImage(const std::string& mode,const std::filesystem::path& path,std::size_t pages):image_(mode,path,pages) {
        check(cudaStreamCreateWithFlags(&copy_,cudaStreamNonBlocking));
        try {check(cudaHostAlloc(reinterpret_cast<void**>(&pinned_),4096,cudaHostAllocDefault));}
        catch(...) {cudaStreamDestroy(copy_);throw;}
    }
    CudaWeightImage(const CudaWeightImage&)=delete;
    CudaWeightImage& operator=(const CudaWeightImage&)=delete;
    ~CudaWeightImage(){cudaStreamSynchronize(copy_);cudaFreeHost(pinned_);cudaStreamDestroy(copy_);}
    void capture(std::size_t page,const void* source,std::size_t size) {
        if(!size || size>4096) throw std::invalid_argument("invalid weight capture");
        check(cudaMemcpyAsync(pinned_,source,size,cudaMemcpyDeviceToHost,copy_));
        check(cudaStreamSynchronize(copy_));
        if(size<4096) std::memset(pinned_+size,0,4096-size);
        image_.put(page,pinned_);d2h_+=size;
    }
    void deliver(std::size_t page,void* target,std::size_t size,std::size_t offset=0) {
        if(!size || offset>=4096 || size>4096-offset) throw std::invalid_argument("invalid weight delivery");
        image_.get(page,pinned_);
        check(cudaMemcpyAsync(target,pinned_+offset,size,cudaMemcpyHostToDevice,copy_));
        check(cudaStreamSynchronize(copy_));h2d_+=size;
    }
    nlohmann::json statistics() const {
        auto r=image_.statistics();r["delivery_contract"]="fixed_image_v1";r["captured_d2h_bytes"]=d2h_;r["delivered_h2d_bytes"]=h2d_;return r;
    }
};
}
