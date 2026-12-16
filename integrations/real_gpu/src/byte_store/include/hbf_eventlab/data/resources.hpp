#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace hbf_eventlab::data {

// Process-local owner identity shared by resource pools and GPU delivery sessions.
std::uint64_t allocate_session_id();

struct Demand {
    std::size_t payload_bytes = 0;
    std::size_t extents = 0;
    std::size_t jobs = 0;
};

struct ExtentId {
    std::uint64_t session = 0;
    std::size_t slot = 0;
    std::uint64_t generation = 0;
};

bool operator==(ExtentId lhs, ExtentId rhs) noexcept;
bool operator!=(ExtentId lhs, ExtentId rhs) noexcept;

namespace detail {
struct PoolState;
struct ExtentAllocation;
}

// The pool and its handles are confined to one owner thread. Handles keep
// their pool state alive even if the original ResourcePool has been destroyed.
class Credit {
public:
    Credit() = default;
    Credit(const Credit&) = delete;
    Credit& operator=(const Credit&) = delete;
    Credit(Credit&&) noexcept = default;
    Credit& operator=(Credit&&) noexcept;
    ~Credit();

    std::uint64_t session() const;
    explicit operator bool() const noexcept { return static_cast<bool>(state_); }

private:
    friend class ResourcePool;
    friend class Reservation;
    Credit(std::shared_ptr<detail::PoolState>, Demand) noexcept;
    void release() noexcept;
    std::shared_ptr<detail::PoolState> state_;
    Demand amount_;
};

// Every copy protects the same allocation generation. Reuse becomes possible
// only after the last owner, result, recovery or I/O handle is destroyed.
class ExtentLease {
public:
    ExtentLease() = default;
    explicit operator bool() const noexcept { return static_cast<bool>(allocation_); }
    ExtentId id() const;
    std::size_t size() const;
    void write(std::size_t offset, const std::uint8_t* src, std::size_t count);
    void read(std::size_t offset, std::uint8_t* dst, std::size_t count) const;

private:
    friend class ResourcePool;
    explicit ExtentLease(std::shared_ptr<detail::ExtentAllocation>) noexcept;
    const detail::ExtentAllocation& checked() const;
    std::shared_ptr<detail::ExtentAllocation> allocation_;
};

class Reservation {
public:
    Reservation(const Reservation&) = delete;
    Reservation& operator=(const Reservation&) = delete;
    Reservation(Reservation&&) noexcept = default;
    Reservation& operator=(Reservation&&) noexcept = default;

    std::uint64_t session() const;
    std::uint64_t next_payload_serial();
    std::uint64_t next_job_generation();
    std::size_t remaining_payload_bytes() const noexcept {
        return remaining_ ? remaining_.amount_.payload_bytes : 0;
    }
    Credit take_payload(std::size_t bytes);
    Credit take_job();
    ExtentLease take_extent();

private:
    friend class ResourcePool;
    Reservation(Credit, std::vector<ExtentLease>) noexcept;
    Credit remaining_;
    std::vector<ExtentLease> extents_;
};

class ResourcePool {
public:
    ResourcePool(Demand limits, std::size_t extent_bytes);
    ResourcePool(const ResourcePool&) = delete;
    ResourcePool& operator=(const ResourcePool&) = delete;

    std::uint64_t session() const noexcept;
    // Permanent oversize requests throw length_error. Transient contention
    // returns nullopt. Neither path changes owners, bytes, usage or peaks.
    std::optional<Reservation> try_reserve(Demand);
    Demand limits() const noexcept;
    Demand used() const noexcept;
    Demand peak() const noexcept;

private:
    std::shared_ptr<detail::PoolState> state_;
};

} // namespace hbf_eventlab::data
