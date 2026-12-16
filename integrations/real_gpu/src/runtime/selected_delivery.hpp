#pragma once
#include "selected_image.hpp"
#include <cuda_runtime_api.h>
#include <algorithm>
#include <map>
#include <mutex>
namespace gpu_ra {
// For serialized Region/Page consumers and Publish's disjoint service spans.
// The service owns source tickets. Handoff is keyed by the actual selected span.
class SelectedDelivery final : public ReadMappingSink {
    std::unique_ptr<SelectedImage> source_;
    std::map<U64,std::pair<U64,U64>> requests_;
    std::map<U64,SelectedImage::Bytes> ready_;
    std::mutex lock_;
    U64 captured_=0,published_=0;
    cudaStream_t stream_=nullptr;
    static void check(cudaError_t e) {if(e!=cudaSuccess)throw std::runtime_error(cudaGetErrorString(e));}
public:
    SelectedDelivery(){check(cudaStreamCreateWithFlags(&stream_,cudaStreamNonBlocking));}
    ~SelectedDelivery(){if(stream_)cudaStreamDestroy(stream_);}
    void capture(const MediaSettings& m,U64 logical,const void* gpu,U64 size) {
        if(!size||!gpu||logical%4096)throw std::invalid_argument("selected delivery needs page-aligned objects");
        SelectedImage::Bytes data(size);
        check(cudaMemcpy(data.data(),gpu,size,cudaMemcpyDeviceToHost));
        if(source_)source_->add_object(logical,std::move(data));
        else source_=std::make_unique<SelectedImage>(m,logical,std::move(data),256,false);
        captured_+=size;
    }
    void observe(const hbf_eventlab::StatisticsEvent& e)noexcept override{source_->observe(e);}
    void settle_observations()override{source_->settle_observations();}
    void bind(U64 p,U64 b,U64 a,U64 n,bool merge)noexcept override{source_->bind(p,b,a,n,merge);}
    void freeze(const hbf_eventlab::GpuRemappedInterleaver& m)override{source_->freeze(m);}
    void submitted(U64 p,U64 a,U64 n)override {
        auto i=requests_.find(p);
        if(i!=requests_.end()){
            if(i->second.first+i->second.second!=a)throw std::invalid_argument("noncontiguous service request");
            i->second.second+=n;return;
        }
        if(!source_->reserve(p))throw std::runtime_error("service source admission exhausted");
        requests_.emplace(p,std::make_pair(a,n));
    }
    void completed(U64 p,bool ok)override {
        const auto range=requests_.at(p);
        if(ok) {
            auto bytes=source_->payload(p,range.first,range.second);
            std::lock_guard<std::mutex> guard(lock_);
            if(!ready_.emplace(range.first,std::move(bytes)).second)
                throw std::logic_error("duplicate outstanding consumer span");
        }
        source_->discard(p);requests_.erase(p);
    }
    void deliver(U64 address,void* device,U64 n) {
        SelectedImage::Bytes data;data.reserve(n);
        {
            std::lock_guard<std::mutex> guard(lock_);
            while(data.size()<n) {
                auto i=ready_.find(address+data.size());
                if(i==ready_.end()||i->second.empty())throw std::runtime_error("selected byte coverage gap");
                auto count=std::min<U64>(n-data.size(),i->second.size());
                data.insert(data.end(),i->second.begin(),i->second.begin()+count);ready_.erase(i);
            }
        }
        check(cudaMemcpyAsync(device,data.data(),n,cudaMemcpyHostToDevice,stream_));
        check(cudaStreamSynchronize(stream_));published_+=n;
    }
    nlohmann::json statistics() {
        std::lock_guard<std::mutex> guard(lock_);
        if(!ready_.empty()||!requests_.empty())throw std::logic_error("undelivered selected parents");
        auto row=source_->summary();
        row["captured_d2h_bytes"]=captured_;row["delivered_h2d_bytes"]=published_;
        row["delivery_contract"]="model_selected_immutable_v1";return row;
    }
};
}
