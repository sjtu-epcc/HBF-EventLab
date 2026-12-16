#include "hbf_eventlab/data/resources.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

namespace hbf_eventlab::data {
std::uint64_t allocate_session_id() {
    static std::atomic<std::uint64_t> last{0};
    auto previous = last.load(std::memory_order_relaxed);
    do {
        if (previous == std::numeric_limits<std::uint64_t>::max()) {
            throw std::overflow_error("data session identity exhausted");
        }
    } while (!last.compare_exchange_weak(previous, previous + 1, std::memory_order_relaxed));
    return previous + 1;
}

namespace {
std::size_t slab_bytes(std::size_t count, std::size_t size) {
    if (count && !size) throw std::invalid_argument("an extent requires positive capacity");
    if (count && size > std::numeric_limits<std::size_t>::max() / count) {
        throw std::length_error("extent slab exceeds addressable storage");
    }
    return count * size;
}

std::uint64_t next_identity(std::uint64_t& last) {
    if (last == std::numeric_limits<std::uint64_t>::max()) {
        throw std::overflow_error("data identity sequence exhausted");
    }
    return ++last;
}

} // namespace

namespace detail {

struct PoolState {
    PoolState(Demand limit, std::size_t size)
        : session(allocate_session_id()), limits(limit), extent_bytes(size),
          slab(slab_bytes(limit.extents, size)), generations(limit.extents) {
        free_slots.reserve(limit.extents);
        for (std::size_t n = limit.extents; n > 0; --n) free_slots.push_back(n - 1);
    }

    const std::uint64_t session;
    const Demand limits;
    const std::size_t extent_bytes;
    std::vector<std::uint8_t> slab;
    std::vector<std::uint64_t> generations;
    std::vector<std::size_t> free_slots;
    std::size_t retired_slots = 0;
    std::uint64_t last_payload = 0;
    std::uint64_t last_job = 0;
    Demand used, peak;
};

struct ExtentAllocation {
    ExtentAllocation(std::shared_ptr<PoolState> owner, ExtentId identity)
        : state(std::move(owner)), id(identity) {}

    ~ExtentAllocation() {
        if (!committed) return;
        --state->used.extents;
        if (id.generation == std::numeric_limits<std::uint64_t>::max()) {
            ++state->retired_slots;
        } else {
            // Capacity was allocated at pool creation and slots return exactly once.
            state->free_slots.push_back(id.slot);
        }
    }

    std::uint8_t* byte_range(std::size_t offset, std::size_t count) const {
        if (offset > state->extent_bytes || count > state->extent_bytes - offset) {
            throw std::out_of_range("I/O range exceeds its extent");
        }
        return state->slab.data() + id.slot * state->extent_bytes + offset;
    }

    std::shared_ptr<PoolState> state;
    ExtentId id;
    bool committed = false;
};

} // namespace detail

bool operator==(ExtentId lhs, ExtentId rhs) noexcept {
    return lhs.session == rhs.session && lhs.slot == rhs.slot && lhs.generation == rhs.generation;
}

bool operator!=(ExtentId lhs, ExtentId rhs) noexcept { return !(lhs == rhs); }

Credit::Credit(std::shared_ptr<detail::PoolState> state, Demand amount) noexcept
    : state_(std::move(state)), amount_(amount) {}

void Credit::release() noexcept {
    if (state_) {
        state_->used.payload_bytes -= amount_.payload_bytes;
        state_->used.jobs -= amount_.jobs;
        state_.reset();
    }
}

Credit::~Credit() { release(); }

Credit& Credit::operator=(Credit&& other) noexcept {
    if (this != &other) {
        release();
        state_ = std::move(other.state_);
        amount_ = other.amount_;
    }
    return *this;
}

std::uint64_t Credit::session() const {
    if (!state_) throw std::logic_error("empty resource credit");
    return state_->session;
}

ExtentLease::ExtentLease(std::shared_ptr<detail::ExtentAllocation> allocation) noexcept
    : allocation_(std::move(allocation)) {}

const detail::ExtentAllocation& ExtentLease::checked() const {
    if (!allocation_) throw std::logic_error("empty extent lease");
    return *allocation_;
}

ExtentId ExtentLease::id() const { return checked().id; }
std::size_t ExtentLease::size() const { return checked().state->extent_bytes; }

void ExtentLease::write(std::size_t offset, const std::uint8_t* src, std::size_t count) {
    auto* destination = checked().byte_range(offset, count);
    if (count) {
        if (!src) throw std::invalid_argument("missing extent write source");
        std::memcpy(destination, src, count);
    }
}

void ExtentLease::read(std::size_t offset, std::uint8_t* dst, std::size_t count) const {
    auto* source = checked().byte_range(offset, count);
    if (count) {
        if (!dst) throw std::invalid_argument("missing extent read destination");
        std::memcpy(dst, source, count);
    }
}

Reservation::Reservation(Credit remaining, std::vector<ExtentLease> extents) noexcept
    : remaining_(std::move(remaining)), extents_(std::move(extents)) {}

std::uint64_t Reservation::session() const { return remaining_.session(); }

std::uint64_t Reservation::next_payload_serial() {
    if (!remaining_) throw std::logic_error("empty resource reservation");
    return next_identity(remaining_.state_->last_payload);
}

std::uint64_t Reservation::next_job_generation() {
    if (!remaining_ || !remaining_.amount_.jobs) throw std::logic_error("no job reserved");
    return next_identity(remaining_.state_->last_job);
}

Credit Reservation::take_payload(std::size_t bytes) {
    if (!remaining_ || bytes > remaining_.amount_.payload_bytes) {
        throw std::logic_error("payload exceeds batch reservation");
    }
    remaining_.amount_.payload_bytes -= bytes;
    return Credit(remaining_.state_, {bytes, 0, 0});
}

Credit Reservation::take_job() {
    if (!remaining_ || !remaining_.amount_.jobs) throw std::logic_error("no job reserved");
    --remaining_.amount_.jobs;
    return Credit(remaining_.state_, {0, 0, 1});
}

ExtentLease Reservation::take_extent() {
    if (extents_.empty()) throw std::logic_error("no extent reserved");
    auto lease = std::move(extents_.back());
    extents_.pop_back();
    if (extents_.empty()) std::vector<ExtentLease>().swap(extents_);
    return lease;
}

ResourcePool::ResourcePool(Demand limits, std::size_t extent_bytes)
    : state_(std::make_shared<detail::PoolState>(limits, extent_bytes)) {}

std::uint64_t ResourcePool::session() const noexcept { return state_->session; }
Demand ResourcePool::limits() const noexcept { return state_->limits; }
Demand ResourcePool::used() const noexcept { return state_->used; }
Demand ResourcePool::peak() const noexcept { return state_->peak; }

std::optional<Reservation> ResourcePool::try_reserve(Demand request) {
    auto& state = *state_;
    if (request.payload_bytes > state.limits.payload_bytes || request.extents > state.limits.extents ||
        request.jobs > state.limits.jobs) {
        throw std::length_error("batch exceeds configured resource limit");
    }
    if (request.extents > state.limits.extents - state.retired_slots) {
        throw std::overflow_error("extent allocation generations exhausted");
    }
    if (request.payload_bytes > state.limits.payload_bytes - state.used.payload_bytes ||
        request.extents > state.free_slots.size() || request.jobs > state.limits.jobs - state.used.jobs) {
        return std::nullopt;
    }

    // Prepare every control block before touching generations, counters or data.
    std::vector<ExtentLease> extents;
    extents.reserve(request.extents);
    for (std::size_t i = 0; i < request.extents; ++i) {
        const auto slot = state.free_slots[state.free_slots.size() - 1 - i];
        const ExtentId id{state.session, slot, state.generations[slot] + 1};
        extents.push_back(ExtentLease(std::make_shared<detail::ExtentAllocation>(state_, id)));
    }
    for (auto& lease : extents) {
        auto& allocation = *lease.allocation_;
        state.free_slots.pop_back();
        state.generations[allocation.id.slot] = allocation.id.generation;
        std::fill_n(allocation.byte_range(0, state.extent_bytes), state.extent_bytes, std::uint8_t{0});
        allocation.committed = true;
    }
    state.used.payload_bytes += request.payload_bytes;
    state.used.extents += request.extents;
    state.used.jobs += request.jobs;
    state.peak.payload_bytes = std::max(state.peak.payload_bytes, state.used.payload_bytes);
    state.peak.extents = std::max(state.peak.extents, state.used.extents);
    state.peak.jobs = std::max(state.peak.jobs, state.used.jobs);
    return Reservation(Credit(state_, {request.payload_bytes, 0, request.jobs}), std::move(extents));
}

} // namespace hbf_eventlab::data
