#pragma once
#include "page_service.hpp"
#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

// v1 is a little-endian sequence of fixed-width words. The batch ordinal
// identifies the dependency: all completions from the preceding batch drain
// before this ordered input batch is admitted.
namespace gpu_ra {
struct MediaRecord {
    std::uint64_t epoch, batch, predecessor, request, slot, logical, bytes, arrival;
    std::uint64_t completion_order, begin, end, sectors, status;
};
static_assert(sizeof(MediaRecord)==13*8);
class MediaTrace {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    MediaTrace(const page_service::TraceOptions& options, const page_service::PlatformConfig& cfg,
               const page_service::RangeSpec* ranges, std::size_t count);
    ~MediaTrace();
    MediaRecord& row(std::size_t slot);
    void append(std::size_t count);
    page_service::TraceResult finish(std::uint64_t requests,std::uint64_t end_ps,unsigned epochs);
    bool collecting() const;
    void fail(const std::string& error);
};
std::string replay_trace(const std::filesystem::path& dir);
}
