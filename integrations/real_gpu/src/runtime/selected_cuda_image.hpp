#pragma once
#include "selected_image.hpp"
#include <cuda_runtime_api.h>
#include <cstring>

namespace gpu_ra {
// The responder owns this nonblocking stream. No operation on it waits for the
// gated kernel; the caller release-publishes its mailbox only after deliver returns.
class SelectedCudaImage {
public:
    using U64=std::uint64_t;
    struct Binding { U64 logical; const void* device; U64 bytes; };

    SelectedCudaImage(const MediaSettings& settings,const std::vector<Binding>& bindings,std::size_t parents) {
        if(bindings.empty()) throw std::invalid_argument("empty CUDA weight registration");
        for(const auto& b:bindings) {
            if(!b.device || !b.bytes) throw std::invalid_argument("empty CUDA weight object");
            SelectedImage::Bytes data(b.bytes);
            check(cudaMemcpy(data.data(),b.device,b.bytes,cudaMemcpyDeviceToHost));
            captured_=hbf_eventlab::checked_add(captured_,b.bytes);
            if(port_) port_->add_object(b.logical,std::move(data));
            else port_=std::make_unique<SelectedImage>(settings,b.logical,std::move(data),parents,false);
        }
        check(cudaStreamCreateWithFlags(&stream_,cudaStreamNonBlocking));
        try {check(cudaHostAlloc(reinterpret_cast<void**>(&pinned_),4096,cudaHostAllocDefault));}
        catch(...) {cudaStreamDestroy(stream_);throw;}
    }
    SelectedCudaImage(const SelectedCudaImage&)=delete;
    SelectedCudaImage& operator=(const SelectedCudaImage&)=delete;
    ~SelectedCudaImage() {cudaStreamSynchronize(stream_);cudaFreeHost(pinned_);cudaStreamDestroy(stream_);}
    ReadMappingSink* port() const {return port_.get();}
    void reserve(U64 ticket) {
        if(!port_->reserve(ticket)) throw std::runtime_error("PTX cohort exceeds DA lane budget");
    }
    void deliver(U64 ticket,U64 logical,void* target,U64 requested,U64 valid) {
        if(!valid || valid>requested || requested>4096) throw std::invalid_argument("invalid PTX delivery interval");
        const auto bytes=port_->payload(ticket,logical,requested);
        if(bytes.size()!=requested) throw std::runtime_error("short selected PTX payload");
        std::memcpy(pinned_,bytes.data(),valid);
        check(cudaMemcpyAsync(target,pinned_,valid,cudaMemcpyHostToDevice,stream_));
        check(cudaStreamSynchronize(stream_));
        delivered_=hbf_eventlab::checked_add(delivered_,valid);
        port_->discard(ticket);
    }
    nlohmann::json statistics() const {
        auto result=port_->summary();
        result["delivery_contract"]="model_selected_immutable_v1";
        result["captured_d2h_bytes"]=captured_;
        result["delivered_h2d_bytes"]=delivered_;
        return result;
    }
private:
    static void check(cudaError_t status) {
        if(status!=cudaSuccess) throw std::runtime_error(cudaGetErrorString(status));
    }
    std::unique_ptr<SelectedImage> port_;
    cudaStream_t stream_=nullptr;
    unsigned char* pinned_=nullptr;
    U64 captured_=0,delivered_=0;
};
}
