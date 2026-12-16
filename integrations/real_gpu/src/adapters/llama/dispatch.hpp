#pragma once
#include "gpu_ra_hook.h"
#include "storage.hpp"
#include <mutex>
#include <functional>

namespace gpu_ra::llama_adapter {
class Dispatch {
public:
    Dispatch(const core::Inventory& inventory,std::set<size_t> selection,bool passthrough,bool tile_target=false,
             std::function<bool(const std::string&)> region_ready={});
    ~Dispatch();
    Dispatch(const Dispatch&)=delete;
    Dispatch& operator=(const Dispatch&)=delete;
    void begin(core::U64 epoch);
    core::Json complete();
    const core::Json& error() const { return error_; }
private:
    const core::Storage* lookup(const void* ptr,core::U64 bytes) const;
    void visit(const gpu_ra_dispatch&);
    static int callback(void*,const gpu_ra_dispatch*) noexcept;
    void record(const std::string& kind,const std::string& path,const core::Storage*,
                const ggml_tensor* node,core::U64 bytes);
    const core::Inventory& inventory_;
    std::set<size_t> selected_;
    const ggml_tensor* current_=nullptr;
    std::map<const void*,core::Derived> derived_;
    std::map<std::string,core::U64> conversions_;
    std::set<std::string> touched_,pending_;
    core::Json events_,error_;
    std::mutex lock_;
    std::string consumer_,stage_,path_,storage_;
    core::U64 epoch_=0,node_index_=0,subdispatch_=0;
    bool passthrough_,active_=false;
    bool tile_target_;
    std::function<bool(const std::string&)> region_ready_;
};
}
