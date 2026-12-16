#pragma once
#include "storage.hpp"
#include <array>
#include <filesystem>
#include <functional>
#include <memory>
namespace gpu_ra::core {
enum class Event {Initialization,EpochBegin,ConsumerAdmitted,TileArmed,TileLaunched,PtxTriggered,ReadSubmitted,ReadCompleted,
                  ReadyPublished,ReadyDependency,GpuCompleted,ComputeConsumed,TileCompleted,ConsumerCompleted,EpochEnd,RunEnd};
const char* name(Event);
Event event_id(const std::string&);
struct TraceOptions {
    std::filesystem::path directory;
    Json header=Json::object();
    std::string run;
    U64 budget=536870912,chunk=1024;
};
class Evidence {
public:
    explicit Evidence(TraceOptions options={});
    ~Evidence();
    void append(Json event);
    Json summary() const;
    void finish(const Json& terminal);
private:
    struct Impl;
    std::unique_ptr<Impl> s_;
};
struct Recorded {Json header,footer,events;};
Recorded read_record(const std::filesystem::path&);
}
