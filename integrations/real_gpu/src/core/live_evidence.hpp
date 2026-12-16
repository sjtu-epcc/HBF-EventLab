#pragma once
#include "evidence.hpp"
namespace gpu_ra::core {
Json write_live(const std::filesystem::path& cohorts,TraceOptions);
Json replay_live(const Recorded&);
}
