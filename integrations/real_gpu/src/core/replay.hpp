#pragma once
#include "evidence.hpp"
namespace gpu_ra::core {
Json record_configured(const std::filesystem::path& session,const std::filesystem::path& workload);
Json replay_configured(const std::filesystem::path& trace,const std::filesystem::path& overrides={});
Json replay(const std::filesystem::path&);
}
