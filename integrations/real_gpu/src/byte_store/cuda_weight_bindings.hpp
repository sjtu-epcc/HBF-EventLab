#pragma once
#include "cuda_weight_image.hpp"
#include "configured_media.hpp"
#include <algorithm>

namespace gpu_ra {
// All addresses are borrowed live allocations from the executor's binding table.
class CudaWeightBindings {
public:
    struct Binding { std::string id; std::uintptr_t address; std::uint64_t bytes; };
    CudaWeightBindings(const MediaSettings& settings,const std::vector<Binding>& bindings) {
        std::size_t pages=0;
        for(const auto& binding:bindings) {
            if(!binding.address || !binding.bytes || !ranges_.emplace(binding.id,Range{binding,pages}).second)
                throw std::invalid_argument("invalid external weight binding");
            pages=hbf_eventlab::checked_add(pages,(binding.bytes-1)/4096+1);
        }
        image_=std::make_unique<CudaWeightImage>(settings.data_mode,CudaWeightImage::path_for(settings.store_path,"bound"),pages);
        for(const auto& item:ranges_) {
            const auto& r=item.second;
            for(std::uint64_t offset=0;offset<r.binding.bytes;offset+=4096)
                image_->capture(r.first+offset/4096,reinterpret_cast<const void*>(r.binding.address+offset),
                                std::min<std::uint64_t>(4096,r.binding.bytes-offset));
        }
    }
    void deliver(const std::string& id,std::uint64_t offset,std::uint64_t bytes) {
        const auto& r=ranges_.at(id);
        if(!bytes || hbf_eventlab::checked_add(offset,bytes)>r.binding.bytes) throw std::out_of_range("invalid GPU delivery range");
        for(const auto end=offset+bytes;offset<end;) {
            const auto size=std::min<std::uint64_t>(end-offset,4096-offset%4096);
            image_->deliver(r.first+offset/4096,reinterpret_cast<void*>(r.binding.address+offset),size,offset%4096);
            offset+=size;
        }
    }
    nlohmann::json statistics() const {return image_->statistics();}
private:
    struct Range {Binding binding;std::size_t first;};
    std::map<std::string,Range> ranges_;
    std::unique_ptr<CudaWeightImage> image_;
};
}
