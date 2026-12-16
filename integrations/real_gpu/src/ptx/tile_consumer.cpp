#include "tile_consumer.hpp"

namespace gpu_ra {
using namespace std::chrono;
void TileConsumer::schedule(const std::string& epoch,core::U64 cols,core::U64 stride,const std::vector<std::int32_t>& ids) {
    if(active) core::fail("UNSUPPORTED_PTX_TARGET_EXECUTION",3);
    indices=ids;prefix=epoch;
    std::vector<core::U64> rows;
    for(auto i:ids) {if(i<0) core::fail("TILE_PLAN_MISMATCH",8);rows.push_back(i);}
    plan=core::embedding_tiles(storage,cols,stride,valid,generation,rows);
    for(auto& t:plan) t.id=prefix+"/"+t.id;
    cursor=0;failure=nullptr;measured=core::Json::array();
}
int TileConsumer::handle(GpuRaTileEvent event,GpuRaGetRows& call) {
    if(event==GpuRaTileEvent::Query) {
        if(call.source!=source) return 0;
        core::require_serial_execution(call.row_stride==2*call.columns && call.index_stride==4 &&
            call.destination_stride==4*call.columns,true,true,true);
        if(indices.size()!=call.count) core::fail("TILE_PLAN_MISMATCH",8);
        call.expected_indices=indices.data();call.storage_bytes=valid;return 1;
    }
    if(event==GpuRaTileEvent::Enter) {
        if(active) core::fail("UNSUPPORTED_PTX_TARGET_EXECUTION",3);
        active=true;if(enter) enter();return 0;
    }
    if(!active) core::fail("TILE_LIFECYCLE_MISMATCH",8);
    if(event==GpuRaTileEvent::Leave) {
        if(cursor!=plan.size()) core::fail("TILE_PLAN_MISMATCH",8);
        active=false;if(leave) leave();return 0;
    }
    if(cursor>=plan.size() || call.ordinal!=cursor) core::fail("TILE_PLAN_MISMATCH",8);
    const auto& t=plan[cursor];
    if(event==GpuRaTileEvent::Arm) {
        core::check_tile(t,{prefix+"/"+std::to_string(call.occurrence)+"/"+std::to_string(call.column),storage,
                         call.occurrence,call.column,call.lanes,call.offset,call.page,generation});
        opened=steady_clock::now();
#ifdef GPU_RA_TILES_GATED
        if(owner) owner->arm(t);
#endif
        if(after_arm) after_arm(call);
        if(collector) collector->begin();
    }else if(event==GpuRaTileEvent::Submitted) {
#ifdef GPU_RA_TILES_GATED
        if(owner) owner->submitted(call.stream);
#endif
    }else if(event==GpuRaTileEvent::Done) {
        const auto window=collector?collector->end_after_framework_sync():profiling::ActivityWindow{};
        const auto wall=duration_cast<nanoseconds>(steady_clock::now()-opened).count();
        if(collector && (!window.count || !window.union_ps)) core::fail("PROFILE_INVALID_INTERVAL",6);
#ifdef GPU_RA_TILES_GATED
        if(owner) owner->done(t.id);
#endif
        if(!owner) measured.push_back({{"boundary",t.id},{"path","llama.getrows_f16_serial_tile.v1"},
            {"records",std::to_string(window.count)},{"duration_ps",std::to_string(window.union_ps)},{"window_wall_ns",std::to_string(wall)}});
        if(!owner && collector) measured.back()["gpu_path_sha256"]=window.path_sha256;
        ++cursor;
    }
    return 0;
}
int TileConsumer::receive(void* data,GpuRaTileEvent event,GpuRaGetRows* call) noexcept {
    auto& self=*static_cast<TileConsumer*>(data);
    try {return self.handle(event,*call);} catch(...) {self.failure=std::current_exception();return -1;}
}
TileBinding::TileBinding(TileConsumer& c){if(gpu_ra_bind_tiles(TileConsumer::receive,&c)) core::fail("UNSUPPORTED_PTX_TARGET_EXECUTION",3);}
TileBinding::~TileBinding(){gpu_ra_bind_tiles(nullptr,nullptr);}
}
