#pragma once
#include "hbf_eventlab/gpu/configured_backend.hpp"
#include "hbf_eventlab/gpu/page_controller.hpp"
#include <filesystem>
#include <nlohmann/json.hpp>

namespace gpu_ra {
// Optional pass-through for the single event-loop owner. Observers never drive
// the simulator, allocate payloads or change admission. All ticks are ps.
struct ReadTelemetry {
    using U=std::uint64_t;
    virtual ~ReadTelemetry()=default;
    virtual void mapped(U parent,U sector,U backend,U address,U bytes,bool merged) noexcept=0;
    virtual void completed(U sector,U issued,U completed,bool ok) noexcept=0;
    virtual void device(const hbf_eventlab::DeviceTrace&,U outstanding) noexcept=0;
};
class ReadMappingSink : public hbf_eventlab::IStatisticsSink {
public:
    using U64=std::uint64_t;
    virtual void freeze(const hbf_eventlab::GpuRemappedInterleaver&) = 0;
    virtual void settle_observations() {}
    // Optional for executors using service-owned tickets (Publish/Host).
    virtual void submitted(U64,U64,U64) {}
    virtual void completed(U64,bool) {}
    virtual void bind(U64 parent,U64 backend,U64 address,U64 bytes,bool merged) = 0;
};
struct MediaSettings {
    ReadMappingSink* data_port=nullptr; // Borrowed for the session lifetime, never serialized.
    nlohmann::json time;
    std::string effective_ini, remap = "identity", data_mode = "timing_only";
    unsigned request_bytes=64;
    std::filesystem::path store_path;
    hbf_eventlab::GpuControllerConfiguration controller;
    unsigned preload_width=0; // Optional image-only issue width. begin_reads restores controller.
    bool configured() const { return !effective_ini.empty(); }
};
MediaSettings read_media_settings(const nlohmann::json&, const std::filesystem::path& directory = {});
std::optional<MediaSettings> platform_media(const std::filesystem::path& media_file,const nlohmann::json& session = {});
nlohmann::json media_header(const MediaSettings&);
nlohmann::json media_evidence_header(const MediaSettings&);
hbf_eventlab::ResolvedSimulationConfiguration resolved_media(const MediaSettings&);

// The same instance drives live demand, exclusive stream horizons and CPU replay.
// Image writes settle through the Host before read statistics begin.
class ConfiguredMedia {
public:
    using U64 = std::uint64_t;
    explicit ConfiguredMedia(MediaSettings);
    void preload(U64 base, U64 bytes);
    void begin_reads();
    void set_telemetry(ReadTelemetry* observer) { observer_=observer; }
    void enqueue(U64 parent, U64 arrival, U64 address, U64 bytes, std::optional<U64> expected_override = {});
    bool advance_before(U64 bound);
    void advance_compute(U64 tick);
    void drain();
    void wait_parent(U64 parent);
    bool idle();
    U64 now() const { return events_.now().value; }
    U64 executed() const { return events_.executed(); }
    auto next_time() { return events_.next_time(); }
    auto peaks() const { return events_.observed_peaks(); }
    void reset_peaks() { events_.reset_observed_peaks(); }
    U64 capacity() const;
    U64 registered() const {return image_.size() + (reading_?controller_.statistics().page_reads:0);}
    U64 completed_globals() const {return controller_.completed_backend_requests();}
    U64 fragments() const {return image_.size()*64 + (reading_?controller_.statistics().page_reads:0);}
    U64 peak_resident() const {return std::max(image_peak_,controller_.statistics().peak_resident_fragments);}
    struct Completion { U64 at = 0, units = 0, pending = 0; bool success = true; };
    const auto& completions() const { return parents_; }
    void retire(U64 parent);
    nlohmann::json result() const;
    const auto& device() const { return backend_.device; }
    const auto& host() const { return backend_.host; }
private:
    void seed_group(U64 page);
    void step();
    MediaSettings settings_;
    hbf_eventlab::EventQueue events_;
    hbf_eventlab::ConfiguredGpuBackend backend_;
    hbf_eventlab::GpuPageController controller_;
    std::map<hbf_eventlab::LogicalBlockKey,U64> versions_;
    struct Child { U64 parent,address,bytes; };
    std::map<U64,U64> image_;
    std::map<U64,Child> child_parent_;
    std::map<U64,Completion> parents_;
    std::vector<U64> reads_, peaks_;
    std::set<std::tuple<unsigned,unsigned,unsigned,U64,unsigned>> accessed_;
    std::set<std::tuple<unsigned,unsigned,unsigned,U64,unsigned,U64>> sensed_versions_;
    U64 image_peak_=0;
    U64 next_id_=0, origin_=0, completed_=0, senses_=0, hits_=0;
    bool reading_=false;
    ReadTelemetry* observer_=nullptr;
};
}
