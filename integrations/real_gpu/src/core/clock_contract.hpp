#pragma once
#include "storage.hpp"
#include <filesystem>
namespace gpu_ra::core {
Json region_clock_contract(const std::filesystem::path& catalog,const std::filesystem::path& config);
Json ptx_parent_contract(const std::filesystem::path& catalog,const std::filesystem::path& config);
}
