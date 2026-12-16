#pragma once

#include "page_service.hpp"
#include <cstdint>

constexpr unsigned projection_tile_bytes = 512 * 1024;
constexpr unsigned projection_tile_rows = projection_tile_bytes / (1024 * sizeof(std::uint16_t));
extern "C" GPU_RA_DEVICE_API std::uint64_t gpu_ra_projection_tiles();
