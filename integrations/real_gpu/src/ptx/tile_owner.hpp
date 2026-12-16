#pragma once
#include "target_clock.hpp"
#include "page_service.hpp"
#include <memory>

namespace gpu_ra {
struct TileDeviceBinding {
    int device;
    void* context;
    std::function<void(void*)> set_gate;
};
class TileOwner {
public:
    using U64=core::U64;
    TileOwner(const void* vram,U64 valid,U64 logical,std::string storage,page_service::PlatformConfig,
              std::vector<core::CostRow> rows,U64 source_site,U64 hold_ns,bool probe,std::filesystem::path evidence={},core::TraceOptions trace={});
    TileOwner(TileDeviceBinding binding,const void* vram,U64 valid,U64 logical,std::string storage,
              page_service::PlatformConfig,std::vector<core::CostRow> rows,U64 source_site,U64 hold_ns,
              bool probe,std::filesystem::path evidence={},core::TraceOptions trace={});
    ~TileOwner();
    void begin(U64 epoch);
    void compute(const std::string& boundary);
    void consumer(const std::string& occurrence,bool begin);
    void arm(const core::Tile& planned);
    void submitted(void* stream);
    void done(const std::string& row);
    void end();
    core::Json finish();
    core::Json snapshot();
    core::Json fault_state() const;
    void fixture_fault(std::string mutation);
private:
    struct Impl;
    std::unique_ptr<Impl> s_;
};
}
