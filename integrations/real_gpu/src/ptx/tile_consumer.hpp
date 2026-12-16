#pragma once
#include "serial_getrows.hpp"
#include "target_clock.hpp"
#include "activity.hpp"
#include "tile_owner.hpp"
#include <chrono>
#include <exception>
#include <functional>

namespace gpu_ra {
struct TileConsumer {
    const void* source=nullptr;
    core::U64 valid=0,generation=1;
    std::string storage,prefix;
    std::vector<std::int32_t> indices;
    std::vector<core::Tile> plan;
    profiling::Collector* collector=nullptr;
    TileOwner* owner=nullptr;
    std::size_t cursor=0;
    bool active=false;
    core::Json measured=core::Json::array();
    std::exception_ptr failure;
    std::function<void()> enter,leave;
    std::function<void(GpuRaGetRows&)> after_arm;
    std::chrono::steady_clock::time_point opened;
    void schedule(const std::string& epoch,core::U64 columns,core::U64 stride,const std::vector<std::int32_t>& ids);
    int handle(GpuRaTileEvent,GpuRaGetRows&);
    static int receive(void*,GpuRaTileEvent,GpuRaGetRows*) noexcept;
    void rethrow() const {if(failure) std::rethrow_exception(failure);}
};
struct TileBinding {
    explicit TileBinding(TileConsumer& c);
    ~TileBinding();
};
core::Json tile_probe(int argc,char** argv);
struct TileProducts {core::Json identity,map;core::U64 site;};
TileProducts resolve_tile_products(const std::filesystem::path& cupti,const core::Json& workload);
}
