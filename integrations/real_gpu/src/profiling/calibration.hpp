#pragma once
#include "storage.hpp"
#include <filesystem>
#include <functional>

namespace gpu_ra::profiling {
using SampleFn=std::function<core::Json(bool collect,unsigned index)>;
// A sample contains ordered {boundary, path, records, duration_ps} rows and a numerical witness.
core::Json acquire_profile(const core::Json& identity,const std::filesystem::path& input,
                           const std::filesystem::path& output,const SampleFn&);
}
