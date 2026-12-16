#pragma once
#include <cstddef>
#include <cstdint>

namespace page_service {
// System-mapped single-ticket mailbox. The host updates the envelope between synchronized launches.
// GPU and host publish payload first, then exchange status with release/acquire system scope.
struct alignas(64) TileGate {
    std::uint64_t base,bytes,offset,page,epoch,generation,ticket,lanes;
    std::uint32_t status,fault;
    std::uint64_t request_epoch,request_generation,request_ticket,request_page,request_site;
    std::uint64_t release_epoch,release_generation,release_ticket,release_page,release_base;
    std::uint32_t actual_loads, reserved;
};
static_assert(offsetof(TileGate,status)==64 && offsetof(TileGate,request_epoch)==72 &&
              offsetof(TileGate,release_epoch)==112 && offsetof(TileGate,actual_loads)==152);
enum TileStatus : std::uint32_t { armed=1,writing=2,requested=3,released=4,aborted=5 };
}
