#include "hbf_eventlab/data/byte_store.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace hbf_eventlab::data {
namespace detail {

struct StoreAllocation {
    ExtentId id;
    StoreRegion region;
    std::shared_ptr<StoreBacking> backing;
};

struct StoreReservation {
    std::uint64_t session;
    std::size_t slot, buffer;
};

} // namespace detail

namespace {

constexpr std::size_t page_bytes = dlu_bytes;
constexpr std::size_t no_slot = std::numeric_limits<std::size_t>::max();
using Clock = std::chrono::steady_clock;
enum class Operation { Read, Write, Copy };
enum class Phase { Free, Queued, Issued, Done };

struct RegionLayout {
    explicit RegionLayout(const StoreConfig& config) {
        if (!config.jobs || !config.buffers)
            throw std::invalid_argument("byte store jobs and buffers must both have positive capacity");
        for (std::size_t i = 0; i < config.region_pages.size(); ++i) {
            if (config.region_pages[i] > no_slot - first[i])
                throw std::length_error("byte store region layout exceeds address space");
            first[i + 1] = first[i] + config.region_pages[i];
        }
        if (!first.back() || first.back() > std::numeric_limits<std::int64_t>::max() / page_bytes)
            throw std::length_error("unsupported byte store backing length");
    }
    std::array<std::size_t, 6> first{};
    std::uint64_t file_bytes() const { return std::uint64_t(first.back()) * page_bytes; }
};

const char* region_name(StoreRegion region) {
    constexpr std::array<const char*, 5> names{"InputRetention", "Pending", "Nand", "Cache", "Temporary"};
    return names.at(static_cast<std::size_t>(region));
}

const char* status_name(StoreStatus status) {
    switch (status) {
        case StoreStatus::Ok: return "Ok";
        case StoreStatus::Cancelled: return "Cancelled";
        case StoreStatus::ShortIo: return "ShortIo";
        default: return "Error";
    }
}

int io_error_code() { return std::make_error_code(std::errc::io_error).value(); }

void complete_count(StoreCompletion& result, std::size_t count) {
    result.actual_bytes = count;
    result.status = count == result.expected_bytes ? StoreStatus::Ok : StoreStatus::ShortIo;
    result.system_error = result.status == StoreStatus::Ok ? 0 : io_error_code();
}

std::uint64_t next_generation(std::uint64_t& generation) {
    if (generation == std::numeric_limits<std::uint64_t>::max())
        throw std::overflow_error("byte store generation exhausted");
    return ++generation;
}

struct ExtentSlot {
    std::weak_ptr<const detail::StoreAllocation> owner;
    std::uint64_t generation = 0;
};

struct Buffer {
    explicit Buffer(std::shared_ptr<std::uint8_t> bytes) : page(std::move(bytes)) {}
    std::shared_ptr<std::uint8_t> page;
    std::weak_ptr<const detail::StoreReservation> lane;
    bool in_use = false;
};

struct Job {
    std::weak_ptr<const detail::StoreReservation> lane;
    StoreCompletion result;
    StoreExtent source, destination;
    std::size_t buffer = no_slot;
    Operation op = Operation::Read;
    std::uint64_t fragment_mask = UINT64_MAX;
    StoreRange range{};
    StoreFault fault = StoreFault::None;
    Phase phase = Phase::Free;
    bool cancelled = false, abandoned = false;
    bool step_permitted = false;
};

} // namespace

StoreExtent::StoreExtent(std::shared_ptr<const detail::StoreAllocation> value)
    : allocation_(std::move(value)) {}
ExtentId StoreExtent::id() const {
    if (!allocation_) throw std::invalid_argument("empty byte store extent");
    return allocation_->id;
}
StoreRegion StoreExtent::region() const {
    if (!allocation_) throw std::invalid_argument("empty byte store extent");
    return allocation_->region;
}
std::uint64_t StoreExtent::offset() const { return std::uint64_t(id().slot) * page_bytes; }
StoreLane::StoreLane(std::shared_ptr<const detail::StoreReservation> value)
    : reservation_(std::move(value)) {}
std::uint64_t StoreLane::session() const noexcept { return reservation_ ? reservation_->session : 0; }

StoreBacking* ByteMedium::backing(const StoreExtent& extent) noexcept {
    return extent ? extent.allocation_->backing.get() : nullptr;
}

struct ByteStore::Impl {
    Impl(const std::filesystem::path& path, const StoreConfig& config, std::unique_ptr<ByteMedium> storage)
        : config_at_open(config), layout(config), extents(layout.first.back()), jobs(config.jobs),
          working(config.working_pages), medium(std::move(storage)),
          audit_file(path.native() + std::filesystem::path(".io.tsv").native()), paused(config.paused) {
        if (std::filesystem::exists(audit_file))
            throw std::invalid_argument("byte store audit file already exists");
        if (!medium || !medium->transfer_granule() || page_bytes % medium->transfer_granule())
            throw std::invalid_argument("unsupported byte-store transfer granularity");
        trace_prefix = medium->open(path, layout.file_bytes());
        buffers.reserve(config.buffers);
        for (std::size_t n = 0; n < config.buffers; ++n) buffers.emplace_back(medium->make_transfer_buffer());
        audit.open(audit_file);
        audit << "wall_ns\tsession\tjob\tjob_slot\tevent\taction\tregion\textent\tgeneration\t"
                 "offset\texpected_bytes\tactual_bytes\tstatus\tsystem_error\n";
        audit.flush();
        if (!audit) throw std::runtime_error("could not open byte store audit file");
        worker = std::thread([this] { run(); });
    }

    StoreUsage usage_locked() const {
        StoreUsage usage;
        for (const auto& slot : extents) usage.extents += !slot.owner.expired();
        for (const auto& job : jobs) {
            usage.jobs += job.phase != Phase::Free || !job.lane.expired();
            usage.outstanding_jobs += job.phase == Phase::Queued || job.phase == Phase::Issued;
        }
        for (const auto& buf : buffers) usage.buffers += buf.in_use || !buf.lane.expired();
        for (const auto& page : working) usage.working_pages += !page.expired();
        return usage;
    }

    void record_peak() {
        const auto usage = usage_locked();
        high.extents = std::max(high.extents, usage.extents);
        high.jobs = std::max(high.jobs, usage.jobs);
        high.buffers = std::max(high.buffers, usage.buffers);
        high.working_pages = std::max(high.working_pages, usage.working_pages);
        high.outstanding_jobs = std::max(high.outstanding_jobs, usage.outstanding_jobs);
    }

    void require_accepting() const {
        if (stopping || backend_failed) throw StoreStopped();
    }

    std::optional<StoreExtent> allocate(StoreRegion region, bool guarantee_write) {
        std::lock_guard<std::mutex> lock(mutex);
        require_accepting();
        const auto r = static_cast<std::size_t>(region);
        if (r >= layout.first.size() - 1) throw std::invalid_argument("unknown byte store region");
        for (auto i = layout.first[r]; i < layout.first[r + 1]; ++i) {
            auto& s = extents[i];
            if (!s.owner.expired() || s.generation == std::numeric_limits<std::uint64_t>::max())
                continue;
            const ExtentId id{session, i, s.generation + 1};
            auto backing = medium->reserve(id, region, guarantee_write);
            if (!backing) return std::nullopt;
            auto lease = std::make_shared<detail::StoreAllocation>(
                detail::StoreAllocation{id, region, std::move(*backing)});
            ++s.generation;
            s.owner = lease;
            record_peak();
            return StoreExtent(std::move(lease));
        }
        return std::nullopt;
    }

    std::pair<std::size_t, std::size_t> free_pair() const {
        std::size_t j = 0, b = 0;
        while (j < jobs.size() && (jobs[j].phase != Phase::Free || !jobs[j].lane.expired())) ++j;
        while (b < buffers.size() && (buffers[b].in_use || !buffers[b].lane.expired())) ++b;
        return {j, b};
    }
    bool renew(StoreExtent& a, StoreExtent* b) {
        std::lock_guard<std::mutex> lock(mutex);
        require_accepting();
        validate(a);
        if (b) {
            validate(*b);
            if (a.id().slot == b->id().slot) throw std::invalid_argument("distinct byte store reservations required");
        }
        if (a.allocation_.use_count() != 1 || (b && b->allocation_.use_count() != 1)) return false;
        if (!medium->can_renew(a) || (b && !medium->can_renew(*b))) return false;
        auto renewed = [](const StoreExtent& prior) {
            auto id = prior.id();
            next_generation(id.generation);
            return std::make_shared<detail::StoreAllocation>(detail::StoreAllocation{id,prior.region(),prior.allocation_->backing});
        };
        auto first = renewed(a), second = b ? renewed(*b) : nullptr;
        auto install = [this](StoreExtent& target, std::shared_ptr<const detail::StoreAllocation> value) {
            auto& slot = extents[value->id.slot];
            slot.owner = value;
            slot.generation = value->id.generation;
            target = StoreExtent(std::move(value));
            medium->renewed(target);
        };
        install(a,std::move(first));
        if (b) install(*b,std::move(second));
        return true;
    }

    std::optional<StoreLane> reserve_lane() {
        std::lock_guard<std::mutex> lock(mutex);
        require_accepting();
        auto [j, b] = free_pair();
        if (j == jobs.size() || b == buffers.size()) return std::nullopt;
        auto lane = std::make_shared<detail::StoreReservation>(detail::StoreReservation{session, j, b});
        jobs[j].lane = lane;
        buffers[b].lane = lane;
        record_peak();
        return StoreLane(std::move(lane));
    }

    std::shared_ptr<StoreWorkingPage> acquire_working() {
        std::lock_guard<std::mutex> lock(mutex);
        require_accepting();
        ++staging.working_page_requests;
        for (auto& slot : working) {
            if (!slot.expired()) continue;
            auto page = std::make_shared<StoreWorkingPage>();
            ++staging.working_page_allocations;
            slot = page;
            record_peak();
            return page;
        }
        return {};
    }

    void validate(const StoreExtent& extent) const {
        auto id = extent.id();
        if (id.session != session || id.slot >= extents.size() ||
            extents[id.slot].owner.lock() != extent.allocation_)
            throw std::invalid_argument("foreign or stale byte store extent");
    }

    std::optional<StoreJob> enqueue(Operation op, const StoreLane* lane, StoreExtent source,
        StoreExtent destination, const std::uint8_t* input, std::size_t bytes,
        std::size_t offset, StoreFault fault, std::uint64_t fragment_mask = UINT64_MAX) {
        std::lock_guard<std::mutex> lock(mutex);
        require_accepting();
        if (op != Operation::Read) validate(destination);
        if (op != Operation::Write) validate(source);
        if (offset > page_bytes || bytes > page_bytes - offset)
            throw std::out_of_range("byte store job crosses extent boundary");
        const auto granule = medium->transfer_granule();
        if (!bytes || bytes % granule || offset % granule)
            throw std::invalid_argument("byte store operations require one complete aligned page");
        if (op == Operation::Write && !input) throw std::invalid_argument("missing byte store write source");
        if ((op == Operation::Write && fault == StoreFault::ShortRead) ||
            (op == Operation::Read && fault == StoreFault::ShortWrite))
            throw std::invalid_argument("injected byte store fault does not match operation");
        std::size_t j, b;
        if (lane) {
            const auto& owner = lane->reservation_;
            if (!owner || owner->session != session || jobs.at(owner->slot).lane.lock() != owner)
                throw std::invalid_argument("foreign or expired byte store lane");
            j = owner->slot;
            b = owner->buffer;
            if (jobs[j].phase != Phase::Free) return std::nullopt;
        } else {
            auto slots = free_pair();
            j = slots.first;
            b = slots.second;
            if (j == jobs.size() || b == buffers.size()) return std::nullopt;
        }
        if (source && !medium->valid(source, {offset, bytes}))
            throw std::invalid_argument("byte-store read covers uninitialized bytes");
        auto generation = last_job;
        next_generation(generation);
        if (destination && !medium->prepare_write(destination)) return std::nullopt;
        last_job = generation;
        StoreJob id{session, generation, j};
        auto& job = jobs[j];
        job.result = {id, StoreStatus::Ok, bytes, 0, 0};
        job.source = std::move(source);
        job.destination = std::move(destination);
        job.op = op;
        job.fragment_mask = fragment_mask;
        job.range = {offset, bytes};
        job.fault = fault;
        job.buffer = b;
        job.phase = Phase::Queued;
        job.step_permitted = false;
        job.cancelled = false;
        job.abandoned = false;
        buffers[b].in_use = true;
        if (input) {
            std::memcpy(buffers[b].page.get(), input, bytes);
            staging.captured_bytes += bytes;
            ++staging.captured_calls;
        }
        record_peak();
        observe(job, StoreProfileEvent::Queued, bytes);
        changed.notify_all();
        return id;
    }

    Job* lookup(StoreJob id) {
        if (id.session != session || id.slot >= jobs.size()) return nullptr;
        auto& job = jobs[id.slot];
        return job.phase != Phase::Free && job.result.job.generation == id.generation ? &job : nullptr;
    }

    Job& checked(StoreJob id) {
        auto* found = lookup(id);
        if (!found) throw std::invalid_argument("foreign, stale or already reaped byte store job");
        return *found;
    }

    std::optional<StoreCompletion> take(StoreJob id, bool block, std::uint8_t* target,
                                      std::size_t capacity) {
        std::unique_lock<std::mutex> lock(mutex);
        auto& job = checked(id);
        if (target && (job.op != Operation::Read || capacity < job.result.expected_bytes))
            throw std::invalid_argument("invalid byte store read result target");
        if (block) changed.wait(lock, [&] { return checked(id).phase == Phase::Done; });
        if (job.phase != Phase::Done) return std::nullopt;
        const auto result = job.result;
        if (target && result.status == StoreStatus::Ok) {
            std::memcpy(target, buffers[job.buffer].page.get(), result.actual_bytes);
            staging.returned_bytes += result.actual_bytes;
            ++staging.returned_calls;
        }
        observe(job, StoreProfileEvent::Consumed, result.actual_bytes);
        reap(job);
        return result;
    }

    void reap(Job& job) {
        buffers[job.buffer].in_use = false;
        if (stopping) buffers[job.buffer].page.reset();
        job.buffer = no_slot;
        job.phase = Phase::Free;
        job.step_permitted = false;
        changed.notify_all();
    }

    void finish(Job& job, StoreCompletion result, const char* event) {
        if (job.source)
            audit_action(job, event, false, job.source, result.actual_bytes, result.status, result.system_error);
        if (job.destination)
            audit_action(job, event, true, job.destination, result.actual_bytes, result.status, result.system_error);
        job.result = result;
        job.source = {};
        job.destination = {};
        job.phase = Phase::Done;
        job.step_permitted = false;
        observe(job, StoreProfileEvent::Published, result.actual_bytes);
        if (job.abandoned) reap(job);
        changed.notify_all();
    }

    bool cancel(StoreJob id, bool abandon) {
        std::lock_guard<std::mutex> lock(mutex);
        Job* found = lookup(id);
        if (!found) return false;
        Job& job = *found;
        if (job.phase == Phase::Done) {
            if (abandon) reap(job);
            return abandon;
        }
        job.abandoned |= abandon;
        const bool first = !job.cancelled;
        job.cancelled = true;
        if (job.phase == Phase::Queued) {
            auto result = job.result;
            result.status = StoreStatus::Cancelled;
            finish(job, result, "cancelled_queued");
        }
        return first || abandon;
    }

    // Scan only preallocated slots. Submission sequence imposes FIFO on both
    // ends of a copy as well as on reads and writes of the same allocation.
    Job* next_queued(bool unpermitted_only = false) {
        Job* next = nullptr;
        for (auto& job : jobs) {
            if (job.phase != Phase::Queued || (unpermitted_only && job.step_permitted)) continue;
            if (!next || job.result.job.generation < next->result.job.generation)
                next = &job;
        }
        return next;
    }

    Job* next_dispatchable() {
        auto* next = next_queued();
        if (next && (stopping || !paused || next->step_permitted)) return next;
        return nullptr;
    }

    bool audit_action(const Job& job, const char* event, bool write, const StoreExtent& extent,
                      std::size_t actual, StoreStatus status, int system_error) {
        std::lock_guard<std::mutex> guard(audit_mutex);
        const auto time = std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now().time_since_epoch()).count();
        audit << time << '\t' << session << '\t' << job.result.job.generation << '\t' << job.result.job.slot << '\t'
              << event << '\t' << (write ? "write" : "read") << '\t' << region_name(extent.region())
              << '\t' << extent.id().slot << '\t' << extent.id().generation << '\t' << extent.offset() + job.range.offset
              << '\t' << job.range.bytes << '\t' << actual << '\t' << status_name(status)
              << '\t' << system_error << '\n';
        audit.flush();
        return bool(audit);
    }

    void observe(const Job& job, StoreProfileEvent event, std::size_t bytes) noexcept {
        if (!config_at_open.profile_sink) return;
        const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
        config_at_open.profile_sink->record({static_cast<std::uint64_t>(now),job.result.job,event,bytes});
    }

    StoreCompletion transfer(const Job& job, bool write, const StoreExtent& extent) {
        auto result = job.result;
        auto* page = buffers[job.buffer].page.get();
        if (job.fault == StoreFault::Error) {
            result.status = StoreStatus::Error;
            result.system_error = io_error_code();
            audit_action(job, "injected", write, extent, 0, result.status, result.system_error);
            return result;
        }
        if (!audit_action(job, "submit", write, extent, 0, StoreStatus::Ok, 0)) {
            result.status = StoreStatus::Error;
            result.system_error = io_error_code();
            return result;
        }
        try {
            observe(job, write ? StoreProfileEvent::WriteBegin : StoreProfileEvent::ReadBegin, job.range.bytes);
            const auto count = write ? medium->write(extent, job.range, page)
                                     : medium->read(extent, job.range, page);
            observe(job, write ? StoreProfileEvent::WriteEnd : StoreProfileEvent::ReadEnd, count);
            complete_count(result, count);
        } catch (const std::system_error& error) {
            result.status = StoreStatus::Error;
            result.system_error = error.code().value();
        } catch (const std::exception&) {
            result.status = StoreStatus::Error;
            result.system_error = io_error_code();
        }
        if (!audit_action(job, "complete", write, extent, result.actual_bytes, result.status, result.system_error)) {
            result.status = StoreStatus::Error;
            result.system_error = io_error_code();
        }
        // Sector alignment constrains the native request. Override only the
        // completion count for injection, keeping the original OS count in the
        // complete record. Both counts go through the production length check.
        if (result.status == StoreStatus::Ok &&
            job.fault == (write ? StoreFault::ShortWrite : StoreFault::ShortRead)) {
            complete_count(result, job.range.bytes / 2);
            audit_action(job, "injected", write, extent, result.actual_bytes, result.status, result.system_error);
        }
        return result;
    }

    StoreCompletion direct_copy(const Job& job) {
        auto result = job.result;
        const auto audit = [&](const char* event, std::size_t bytes) {
            const bool src = audit_action(job, event, false, job.source, bytes, result.status, result.system_error);
            const bool dst = audit_action(job, event, true, job.destination, bytes, result.status, result.system_error);
            return src && dst;
        };
        if (audit("submit", 0)) {
            try {
                observe(job, StoreProfileEvent::CopyBegin, job.range.bytes);
                const auto bytes = medium->copy(job.source, job.destination, job.fragment_mask);
                observe(job, StoreProfileEvent::CopyEnd, bytes);
                complete_count(result, bytes);
            } catch (const std::exception&) {
                result.status = StoreStatus::Error;
                result.system_error = io_error_code();
            }
            if (audit("complete", result.actual_bytes)) return result;
        }
        result.status = StoreStatus::Error;
        result.system_error = io_error_code();
        return result;
    }

    void run() {
        std::unique_lock<std::mutex> lock(mutex);
        for (;;) {
            changed.wait(lock, [&] { return stopping || next_dispatchable(); });
            auto* job = next_dispatchable();
            if (!job) return;  // signalled by close, after draining
            job->phase = Phase::Issued;
            observe(*job, StoreProfileEvent::Dispatched, job->range.bytes);
            job->step_permitted = false;
            changed.notify_all();
            changed.wait(lock, [&] { return !hold_issued || stopping; });
            lock.unlock();
            StoreCompletion result;
            if (job->op == Operation::Copy && medium->supports_direct_copy() && job->fault == StoreFault::None) {
                result = direct_copy(*job);
            } else if (job->op == Operation::Write) {
                result = transfer(*job, true, job->destination);
            } else {
                result = transfer(*job, false, job->source);
                if (job->op == Operation::Copy && result.status == StoreStatus::Ok) {
                    if (job->fragment_mask != UINT64_MAX) {
                        static_assert(page_bytes == 64 * 64);
                        auto* data = buffers[job->buffer].page.get();
                        for (unsigned i=0; i<64; ++i)
                            if (!(job->fragment_mask & (std::uint64_t{1} << i)))
                                std::fill_n(data + i*64, 64, std::uint8_t{});
                    }
                    result = transfer(*job, true, job->destination);
                }
            }
            lock.lock();
            if (result.status != StoreStatus::Ok) {
                backend_failed = true;
                first_error = result;
                for (auto& queued : jobs) {
                    if (queued.phase != Phase::Queued) continue;
                    auto failed = queued.result;
                    failed.status = StoreStatus::Error;
                    failed.system_error = result.system_error;
                    finish(queued, failed, "failed_queued");
                }
            } else if (job->cancelled) {
                result.status = StoreStatus::Cancelled;
            }
            finish(*job, result, "terminal");
        }
    }

    void close() {
        std::lock_guard<std::mutex> close_lock(closer);
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
            changed.notify_all();
        }
        if (worker.joinable()) worker.join();
        std::lock_guard<std::mutex> lock(mutex);
        // A completed read can still be reaped after close. Its staging page
        // remains pinned until take/abandon; all idle pool backing returns now.
        for (auto& buffer : buffers) if (!buffer.in_use) buffer.page.reset();
        medium->close();
    }

    const std::uint64_t session = ResourcePool(Demand{}, 0).session();
    const StoreConfig config_at_open;
    const RegionLayout layout;
    std::vector<ExtentSlot> extents;
    std::vector<Job> jobs;
    std::vector<Buffer> buffers;
    std::vector<std::weak_ptr<StoreWorkingPage>> working;
    std::unique_ptr<ByteMedium> medium;
    std::filesystem::path trace_prefix;
    const std::filesystem::path audit_file;
    std::ofstream audit;
    std::mutex mutex, closer, audit_mutex;
    std::condition_variable changed;
    std::thread worker;
    std::uint64_t last_job = 0;
    StoreUsage high;
    StagingCopies staging;
    std::optional<StoreCompletion> first_error;
    bool paused, hold_issued = false, stopping = false, backend_failed = false;
};

ByteStore::ByteStore(const std::filesystem::path& path, const StoreConfig& config, std::unique_ptr<ByteMedium> medium)
    : impl_(nullptr) {
    auto effective = config;
    if (!effective.working_pages) effective.working_pages = effective.buffers;
    impl_ = std::make_unique<Impl>(path, effective, std::move(medium));
}
ByteStore::~ByteStore() { impl_->close(); }
std::optional<StoreExtent> ByteStore::allocate(StoreRegion region) { return impl_->allocate(region, false); }
std::optional<StoreExtent> ByteStore::allocate_writable(StoreRegion region) { return impl_->allocate(region, true); }
bool ByteStore::try_renew_pair(StoreExtent& a, StoreExtent& b) { return impl_->renew(a,&b); }
bool ByteStore::try_renew(StoreExtent& a) { return impl_->renew(a,nullptr); }
std::optional<StoreLane> ByteStore::try_reserve_lane() { return impl_->reserve_lane(); }
std::shared_ptr<StoreWorkingPage> ByteStore::try_working_page() { return impl_->acquire_working(); }
std::optional<StoreJob> ByteStore::try_pending_snapshot(const StoreLane& lane, const StoreExtent& input,
        const StoreExtent& pending, std::uint64_t mask) {
    if (input.region()!=StoreRegion::InputRetention || pending.region()!=StoreRegion::Pending || !mask)
        throw std::invalid_argument("a Pending snapshot needs an Input extent and received bytes");
    return impl_->enqueue(Operation::Copy, &lane, input, pending, nullptr, page_bytes, 0, StoreFault::None, mask);
}

std::optional<StoreJob> ByteStore::try_write(const StoreExtent& dst, const std::uint8_t* src,
        std::size_t bytes, std::size_t offset, StoreFault fault) {
    return impl_->enqueue(Operation::Write, nullptr, {}, dst, src, bytes, offset, fault);
}
std::optional<StoreJob> ByteStore::try_write(const StoreLane& lane, const StoreExtent& dst,
        const std::uint8_t* src, std::size_t bytes, std::size_t offset, StoreFault fault) {
    return impl_->enqueue(Operation::Write, &lane, {}, dst, src, bytes, offset, fault);
}
std::optional<StoreJob> ByteStore::try_read(const StoreExtent& src, std::size_t bytes,
        std::size_t offset, StoreFault fault) {
    return impl_->enqueue(Operation::Read, nullptr, src, {}, nullptr, bytes, offset, fault);
}
std::optional<StoreJob> ByteStore::try_read(const StoreLane& lane, const StoreExtent& src,
        std::size_t bytes, std::size_t offset, StoreFault fault) {
    return impl_->enqueue(Operation::Read, &lane, src, {}, nullptr, bytes, offset, fault);
}
std::optional<StoreJob> ByteStore::try_copy(const StoreExtent& src, const StoreExtent& dst, StoreFault fault) {
    return impl_->enqueue(Operation::Copy, nullptr, src, dst, nullptr, page_bytes, 0, fault);
}
std::optional<StoreJob> ByteStore::try_copy(const StoreLane& lane, const StoreExtent& src,
        const StoreExtent& dst, StoreFault fault) {
    return impl_->enqueue(Operation::Copy, &lane, src, dst, nullptr, page_bytes, 0, fault);
}
StoreCompletion ByteStore::wait(StoreJob job, std::uint8_t* target, std::size_t capacity) {
    return *impl_->take(job, true, target, capacity);
}
std::optional<StoreCompletion> ByteStore::try_take(StoreJob job, std::uint8_t* target, std::size_t capacity) {
    return impl_->take(job, false, target, capacity);
}
bool ByteStore::cancel(StoreJob job) { return impl_->cancel(job, false); }
bool ByteStore::abandon(StoreJob job) noexcept { return impl_->cancel(job, true); }
void ByteStore::close() { impl_->close(); }
bool ByteStore::failed() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->backend_failed;
}
std::optional<StoreCompletion> ByteStore::stop_reason() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->first_error) return impl_->first_error;
    if (impl_->stopping) return StoreCompletion{{}, StoreStatus::Cancelled, 0, 0, 0};
    return std::nullopt;
}
std::uint64_t ByteStore::session() const noexcept { return impl_->session; }
const ByteMedium& ByteStore::medium() const noexcept { return *impl_->medium; }
const std::filesystem::path& ByteStore::trace_base() const noexcept { return impl_->trace_prefix; }
StoreRange ByteStore::read_window(std::size_t offset, std::size_t bytes) const {
    if (!bytes || offset >= page_bytes || bytes > page_bytes - offset)
        throw std::out_of_range("invalid byte-store read range");
    const auto granule = medium().transfer_granule();
    const auto start = offset - offset % granule;
    const auto end = ((offset + bytes + granule - 1) / granule) * granule;
    return {start, end - start};
}
const StoreConfig& ByteStore::config() const noexcept { return impl_->config_at_open; }
const std::filesystem::path& ByteStore::audit_path() const noexcept { return impl_->audit_file; }
StoreUsage ByteStore::usage() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->usage_locked();
}
StagingCopies ByteStore::staging_copies() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->staging;
}
StoreUsage ByteStore::peak() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->high;
}
void ByteStore::pause() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->paused = true;
    for (auto& job : impl_->jobs) job.step_permitted = false;
    impl_->changed.notify_all();
}
void ByteStore::resume() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->paused = false;
    impl_->changed.notify_all();
}
void ByteStore::step() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->paused) throw std::logic_error("step requires a paused byte store worker");
    if (auto* next = impl_->next_queued(true)) next->step_permitted = true;
    impl_->changed.notify_all();
}
bool ByteStore::can_step() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->paused && impl_->next_queued(true);
}
void ByteStore::wait_dispatch_idle() {
    std::unique_lock<std::mutex> lock(impl_->mutex);
    impl_->changed.wait(lock, [&] {
        return !impl_->next_dispatchable() && std::none_of(impl_->jobs.begin(), impl_->jobs.end(),
            [](const Job& job) { return job.phase == Phase::Issued; });
    });
}
void ByteStore::pause_after_issue(bool hold) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->hold_issued = hold;
    impl_->changed.notify_all();
}
bool ByteStore::wait_issued(StoreJob id) {
    std::unique_lock<std::mutex> lock(impl_->mutex);
    impl_->changed.wait(lock, [&] { return impl_->checked(id).phase != Phase::Queued; });
    return impl_->checked(id).phase == Phase::Issued;
}

} // namespace hbf_eventlab::data
