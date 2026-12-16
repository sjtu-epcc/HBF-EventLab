#pragma once

#include "hbf_eventlab/data/byte_store.hpp"
#include <string>

namespace hbf_eventlab::data {

struct RamUsage {
    std::size_t logical_bytes = 0, registered_bytes = 0, reserved_bytes = 0;
    std::size_t backing_bytes = 0, peak_backing_bytes = 0, valid_bytes = 0;
    std::size_t staging_bytes = 0, peak_staging_bytes = 0;
    std::uint64_t read_bytes = 0, write_bytes = 0, copy_bytes = 0, zero_bytes = 0;
    std::uint64_t allocations = 0, releases = 0;
    bool audit_failed = false;
};

// Each logical allocation covers one model page. The budget charges one actual
// page on its first accepted write. Up-front write credits protect model admission.
// audit_prefix names only the trace streams; payload storage resides in Host RAM.
class RamStore final : public ByteStore {
public:
    RamStore(const std::filesystem::path& audit_prefix, const StoreConfig&, std::size_t max_backing_bytes);
    RamUsage memory() const;
    bool valid(const StoreExtent&, std::size_t offset, std::size_t bytes) const;
};

// Only explicitly selected Host implementations are admitted.
std::unique_ptr<ByteStore> open_byte_store(const std::string& backend, const std::string& location,
    const std::filesystem::path& path, const StoreConfig&, std::size_t max_ram_backing_bytes);

} // namespace hbf_eventlab::data
