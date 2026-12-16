#pragma once
#include <cstddef>
#include <cstdint>
namespace page_service {struct TileGate;}
#include <filesystem>

#if defined(_WIN32) && defined(GPU_RA_DEVICE_BUILD)
#define GPU_RA_DEVICE_API __declspec(dllexport)
#elif defined(_WIN32)
#define GPU_RA_DEVICE_API __declspec(dllimport)
#else
#define GPU_RA_DEVICE_API __attribute__((visibility("default")))
#endif

extern "C" GPU_RA_DEVICE_API void gpu_ra_consume_pages_v2(const void*,void*,unsigned,
    std::uint64_t,std::uint64_t,std::uint64_t);
extern "C" GPU_RA_DEVICE_API void gpu_ra_consume_tiles_v2(const void*,void*,unsigned,
    std::uint64_t,std::uint64_t,std::uint64_t,page_service::TileGate*);
namespace page_service {
using PathChar = std::filesystem::path::value_type;
struct PlatformConfig {
    unsigned pages_per_block, blocks_per_bank;
    std::uint64_t max_events;
    const PathChar* session_file=nullptr;
    const char* session_text=nullptr;
};
struct TraceOptions {
    const PathChar* directory;
    const char* identity;
    std::uint64_t payload_budget;
    std::uint32_t chunk_records;
};
struct TraceResult {
    bool complete;
    std::uint64_t records, bytes;
    char error[256];
};
struct PhaseResult {
    std::uint64_t requests, model_begin_ps, model_end_ps, observed_device_bytes, observed_d2h_bytes;
    double medium_init_ms, host_service_ms;
};
struct RangeSpec {
    const void* base;
    std::uint64_t bytes, logical;
    std::uint32_t retain_words;
};
}

extern "C" {
GPU_RA_DEVICE_API int gpu_ra_media_begin(const page_service::RangeSpec*, std::size_t, page_service::PlatformConfig, const page_service::TraceOptions* = nullptr);
GPU_RA_DEVICE_API int gpu_ra_media_statistics(const page_service::PathChar* output);
GPU_RA_DEVICE_API int gpu_ra_media_finish(page_service::TraceResult*);
GPU_RA_DEVICE_API int gpu_ra_media_observe_budget(const page_service::PathChar*);
GPU_RA_DEVICE_API int gpu_ra_media_end(unsigned step, const page_service::PathChar* detail_directory,
    const page_service::PathChar* validation_directory, page_service::PhaseResult*);
GPU_RA_DEVICE_API const char* gpu_ra_media_variant();
GPU_RA_DEVICE_API int gpu_ra_convert_f16(const void*, float*, std::int64_t);

GPU_RA_DEVICE_API int gpu_ra_begin_epoch();
GPU_RA_DEVICE_API int gpu_ra_abort_media();
}
