#pragma once
#include "configured_media.hpp"
#include <algorithm>
#include "hbf_eventlab/adapters/tensor_access_bridge.hpp"

namespace gpu_ra::core {
class RegionMedia {
    using U64=std::uint64_t;
    using Tick=hbf_eventlab::Tick;
    using Result=hbf_eventlab::TensorAccessResult;
    using Region=hbf_eventlab::TensorRegion;
    std::unique_ptr<hbf_eventlab::TensorAccessBridge> legacy_;
    std::unique_ptr<ConfiguredMedia> media_;
    std::map<std::string,Region> regions_;
    U64 sequence_=0;
public:
    RegionMedia(hbf_eventlab::ResolvedSimulationConfiguration c,const std::vector<Region>& ranges,const nlohmann::json& header,
                ReadMappingSink* source=nullptr) {
        if(!header.contains("gpu_remap")) {
            legacy_=std::make_unique<hbf_eventlab::TensorAccessBridge>(std::move(c),ranges);return;
        }
        auto settings=read_media_settings(header);settings.data_port=source;
        media_=std::make_unique<ConfiguredMedia>(std::move(settings));
        std::vector<std::pair<U64,U64>> intervals;
        for(const auto& r:ranges) {
            if(r.name.empty() || !r.bytes || r.base.value%64 || r.bytes%64 || !regions_.emplace(r.name,r).second)
                throw std::invalid_argument("invalid configured region");
            intervals.emplace_back(r.base.value,hbf_eventlab::checked_add(r.base.value,r.bytes));
        }
        std::sort(intervals.begin(),intervals.end());
        for(std::size_t i=1;i<intervals.size();++i) if(intervals[i].first<intervals[i-1].second)
            throw std::invalid_argument("overlapping configured regions");
    }
    Tick now() const {return legacy_?legacy_->session().now():Tick{media_->now()};}
    Result initialize(const std::string& name) {
        if(legacy_) return legacy_->initialize(name);
        const auto& r=regions_.at(name);
        const auto base=r.base.value-r.base.value%4096;
        const auto end=hbf_eventlab::checked_add(r.base.value,r.bytes);
        Result out;out.offered=now();
        auto before=media_->host().statistics().logical_success;
        media_->preload(base,hbf_eventlab::checked_add(end-base,4095)/4096*4096);
        out.registered_globals=out.finished_globals=media_->host().statistics().logical_success-before;
        out.success=out.complete=true;out.completed=now();return out;
    }
    void initialized(){if(media_) media_->begin_reads();}
    hbf_eventlab::TensorComputeResult advance_compute(Tick duration) {
        if(legacy_) return legacy_->advance_compute(duration);
        auto start=now();media_->advance_compute(hbf_eventlab::checked_add(start.value,duration.value));
        return {start,now(),true,hbf_eventlab::RunStatus::Paused,{}};
    }
    Result access(const std::string& name,U64 offset,U64 size) {
        if(legacy_) return legacy_->access(name,offset,size);
        const auto& r=regions_.at(name);
        if(!size || hbf_eventlab::checked_add(offset,size)>r.bytes) throw std::out_of_range("configured region read");
        Result out;out.offered=now();out.success=true;
        auto before=media_->host().statistics().logical_success;
        for(U64 done=0;done<size;) {
            const auto bytes=std::min<U64>(65536,size-done);
            const auto id=++sequence_;
            media_->enqueue(id,now().value,r.base.value+offset+done,bytes);media_->wait_parent(id);
            out.success &= media_->completions().at(id).success; media_->retire(id);done+=bytes;
        }
        out.finished_globals=out.registered_globals=media_->host().statistics().logical_success-before;
        out.complete=true;out.completed=now();return out;
    }
    U64 finish() {
        if(legacy_) {
            auto r=legacy_->finish();
            if(r.run.status!=hbf_eventlab::RunStatus::Completed || !r.run.workload_success || !r.run.host.drained() || !r.run.device.drained())
                throw std::runtime_error("region failed to drain");
            return r.run.at.value;
        }
        media_->drain();return media_->now();
    }
    nlohmann::json statistics() const {return media_?media_->result():nlohmann::json(nullptr);}
};
}
