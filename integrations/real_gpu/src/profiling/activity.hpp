#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifdef GPU_RA_ACTIVITY_BUILD
#define GPU_RA_ACTIVITY_API __declspec(dllexport)
#else
#define GPU_RA_ACTIVITY_API __declspec(dllimport)
#endif
#else
#define GPU_RA_ACTIVITY_API __attribute__((visibility("default")))
#endif

namespace gpu_ra::profiling {
using Span=std::pair<std::uint64_t,std::uint64_t>;
struct ActivityWindow {std::uint64_t count=0,union_ps=0,dropped=0,kernels=0,copies=0,sets=0;std::string path_sha256;};
struct ActivityDetail {
    std::uint32_t correlation,device,context,stream;
    std::uint64_t start_ns,end_ns;
    std::string kind,name;
    std::uint32_t grid[3]{},block[3]{};
};
struct ActivityError:std::runtime_error {using std::runtime_error::runtime_error;};
GPU_RA_ACTIVITY_API std::uint64_t union_ps(std::vector<Span>);
GPU_RA_ACTIVITY_API void validate_records(std::uint64_t dropped,std::uint32_t expected_device,std::uint32_t expected_context,
                                          std::uint32_t actual_device,std::uint32_t actual_context);
GPU_RA_ACTIVITY_API unsigned header_api();
class GPU_RA_ACTIVITY_API Collector {
public:
    Collector(const std::filesystem::path& library,const std::string& sha,unsigned expected_api,
              std::uint32_t device,void* cuda_context);
    ~Collector();
    Collector(const Collector&)=delete;
    Collector& operator=(const Collector&)=delete;
    void begin();
    void flush_idle();
    void enable_details(bool enabled);
    std::vector<ActivityDetail> details() const;
    ActivityWindow end_after_framework_sync();
    std::uint32_t context_id() const;
private:
    struct Impl;std::unique_ptr<Impl> impl_;
};
}
