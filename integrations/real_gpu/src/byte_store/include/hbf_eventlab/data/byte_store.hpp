#pragma once

#include "hbf_eventlab/common/types.hpp"
#include <filesystem>
#include "hbf_eventlab/data/resources.hpp"

#include <array>
#include <optional>
#include <stdexcept>

namespace hbf_eventlab::data {
class ReadTransferProbe;
class StoreProfileSink;

enum class StoreRegion { InputRetention, Pending, Nand, Cache, Temporary };
enum class StoreFault { None, ShortRead, ShortWrite, Error };
enum class StoreStatus { Ok, Cancelled, ShortIo, Error };
class StoreStopped : public std::logic_error {
public:
    StoreStopped() : std::logic_error("byte store is closed to new work") {}
};

struct StoreConfig {
    std::array<std::size_t, 5> region_pages{1, 1, 1, 1, 1};
    std::size_t jobs = 4, buffers = 4;
    bool paused = false;
    // Mutable assembly/read pages are independent of in-flight transfer buffers.
    // Zero selects the same bound as buffers.
    std::size_t working_pages = 0;
    std::shared_ptr<ReadTransferProbe> nand_read_probe{};
    // Optional observer shared by the submitting thread and the worker. It must outlive the store.
    StoreProfileSink* profile_sink = nullptr;
};

struct StoreUsage {
    std::size_t extents = 0, jobs = 0, buffers = 0, working_pages = 0;
    std::size_t outstanding_jobs = 0; // queued or issued; jobs also includes unused reserved lanes
};
using StoreWorkingPage = std::array<std::uint8_t, dlu_bytes>;

struct StagingCopies {
    std::uint64_t captured_bytes = 0, returned_bytes = 0;
    std::uint64_t captured_calls = 0, returned_calls = 0;
    std::uint64_t working_page_allocations = 0;
    std::uint64_t working_page_requests = 0;
};

struct StoreJob {
    std::uint64_t session = 0, generation = 0;
    std::size_t slot = 0;
};

struct StoreCompletion {
    StoreJob job;
    StoreStatus status = StoreStatus::Ok;
    std::size_t expected_bytes = 0, actual_bytes = 0;
    int system_error = 0;
};

enum class StoreProfileEvent { Queued, Dispatched, ReadBegin, ReadEnd, WriteBegin, WriteEnd,
                               CopyBegin, CopyEnd, Published, Consumed };
struct StoreProfileRecord {
    std::uint64_t wall_ns;
    StoreJob job;
    StoreProfileEvent event;
    std::size_t bytes;
};
class StoreProfileSink {
public:
    virtual ~StoreProfileSink() = default;
    virtual void record(const StoreProfileRecord&) noexcept = 0;
};

namespace detail {
struct StoreAllocation;
struct StoreReservation;
}

class StoreExtent {
public:
    StoreExtent() = default;
    StoreRegion region() const;
    ExtentId id() const;
    std::uint64_t offset() const;
    explicit operator bool() const noexcept { return bool(allocation_); }

private:
    friend class ByteStore;
    friend class ByteMedium;
    explicit StoreExtent(std::shared_ptr<const detail::StoreAllocation> allocation);
    std::shared_ptr<const detail::StoreAllocation> allocation_;
};

// Reserves one reusable job slot and one transfer buffer before a caller commits
// model state. Reaping each completion makes the lane available again.
class StoreLane {
public:
    StoreLane() = default;
    StoreLane(StoreLane&&) noexcept = default;
    StoreLane& operator=(StoreLane&&) noexcept = default;
    StoreLane(const StoreLane&) = delete;
    StoreLane& operator=(const StoreLane&) = delete;
    explicit operator bool() const noexcept { return bool(reservation_); }
    // Sharing grants use of the same one-at-a-time job and buffer. A busy
    // lane returns backpressure, including to another holder of this lease.
    StoreLane share() const { return StoreLane(reservation_); }
    std::uint64_t session() const noexcept;

private:
    friend class ByteStore;
    explicit StoreLane(std::shared_ptr<const detail::StoreReservation> reservation);
    std::shared_ptr<const detail::StoreReservation> reservation_;
};

// Opaque allocation state lives through the last extent reference, including worker jobs.
class StoreBacking {
public:
    virtual ~StoreBacking() = default;
};

struct StoreRange {
    std::size_t offset, bytes;
};

// Implements only storage operations. The ByteStore owner manages bounded jobs,
// versioned extents, issue gates, terminal results and staging-buffer lifetime.
class ByteMedium {
public:
    virtual ~ByteMedium() = default;
    virtual std::filesystem::path open(const std::filesystem::path& path, std::uint64_t logical_bytes) = 0;
    virtual void close() noexcept = 0;
    virtual std::shared_ptr<std::uint8_t> make_transfer_buffer() = 0;
    virtual std::size_t transfer_granule() const noexcept = 0;
    virtual std::size_t read(const StoreExtent&, StoreRange, std::uint8_t*) = 0;
    virtual std::size_t write(const StoreExtent&, StoreRange, const std::uint8_t*) = 0;

    // nullopt refuses admission. A present empty pointer needs no per-allocation backing.
    virtual std::optional<std::shared_ptr<StoreBacking>> reserve(ExtentId, StoreRegion, bool /* guaranteed write capacity */) {
        return std::shared_ptr<StoreBacking>{};
    }
    virtual bool valid(const StoreExtent&, StoreRange) const { return true; }
    virtual bool prepare_write(const StoreExtent&) { return true; }
    // A direct copy completes the same full page and applies the received mask.
    // SSD uses its native read/write pair through the reserved transfer buffer.
    virtual bool supports_direct_copy() const noexcept { return false; }
    virtual std::size_t copy(const StoreExtent&, const StoreExtent&, std::uint64_t) {
        throw std::logic_error("direct store copy unavailable");
    }
    virtual bool can_renew(const StoreExtent&) const noexcept { return true; }
    virtual void renewed(const StoreExtent&) noexcept {}

protected:
    static StoreBacking* backing(const StoreExtent&) noexcept;
};

class ByteStore {
public:
    virtual ~ByteStore();
    ByteStore(const ByteStore&) = delete;
    ByteStore& operator=(const ByteStore&) = delete;

    std::optional<StoreExtent> allocate(StoreRegion region);
    // The lifecycle preflights capacity before it accepts model work. A raw
    // registration may instead defer this credit to its first write submission.
    std::optional<StoreExtent> allocate_writable(StoreRegion region);
    // Transfer two exclusively held allocations to new generations without
    // exposing their reserved slots to another allocator. Busy references
    // include issued physical I/O and consumers of a published result.
    bool try_renew_pair(StoreExtent&, StoreExtent&);
    bool try_renew(StoreExtent&);
    std::optional<StoreLane> try_reserve_lane();
    std::shared_ptr<StoreWorkingPage> try_working_page();
    std::optional<StoreJob> try_write(const StoreExtent&, const std::uint8_t*,
        std::size_t bytes = 4096, std::size_t extent_offset = 0, StoreFault = StoreFault::None);
    std::optional<StoreJob> try_write(const StoreLane&, const StoreExtent&, const std::uint8_t*,
        std::size_t bytes = 4096, std::size_t extent_offset = 0, StoreFault = StoreFault::None);
    std::optional<StoreJob> try_read(const StoreExtent&, std::size_t bytes = 4096,
        std::size_t extent_offset = 0, StoreFault = StoreFault::None);
    std::optional<StoreJob> try_read(const StoreLane&, const StoreExtent&, std::size_t bytes = 4096,
        std::size_t extent_offset = 0, StoreFault = StoreFault::None);
    std::optional<StoreJob> try_copy(const StoreExtent& source, const StoreExtent& destination,
        StoreFault = StoreFault::None);
    std::optional<StoreJob> try_copy(const StoreLane&, const StoreExtent& source,
        const StoreExtent& destination, StoreFault = StoreFault::None);
    // Input bytes are immutable once captured. Snapshot only the received
    // and ready 64-byte slots into a Pending page, using the same transfer
    // buffer for the native input read and Pending write.
    std::optional<StoreJob> try_pending_snapshot(const StoreLane&, const StoreExtent& input,
        const StoreExtent& pending, std::uint64_t fragment_mask);

    // An absent target explicitly discards a successful read. A short target
    // is rejected before consuming the completion. Each job is taken once.
    StoreCompletion wait(StoreJob, std::uint8_t* target = nullptr, std::size_t capacity = 0);
    std::optional<StoreCompletion> try_take(StoreJob, std::uint8_t* target = nullptr,
                                          std::size_t capacity = 0);
    bool cancel(StoreJob);
    bool abandon(StoreJob) noexcept;
    void close();
    bool failed() const;
    std::optional<StoreCompletion> stop_reason() const;
    std::uint64_t session() const noexcept;
    const std::filesystem::path& trace_base() const noexcept;
    StoreRange read_window(std::size_t offset, std::size_t bytes) const;
    const StoreConfig& config() const noexcept;
    const std::filesystem::path& audit_path() const noexcept;
    StoreUsage usage() const;
    StoreUsage peak() const;
    StagingCopies staging_copies() const;

    // Controls act before physical data access. step admits one whole queued
    // operation; pause_after_issue holds an already issued job until released.
    void pause();
    void resume();
    void step();
    bool can_step() const;
    // Wait for issued work and all currently dispatchable jobs to finish.
    // Paused jobs without their own step permission can remain queued.
    void wait_dispatch_idle();
    void pause_after_issue(bool hold);
    bool wait_issued(StoreJob);

protected:
    ByteStore(const std::filesystem::path& trace_prefix, const StoreConfig&, std::unique_ptr<ByteMedium>);
    const ByteMedium& medium() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace hbf_eventlab::data
