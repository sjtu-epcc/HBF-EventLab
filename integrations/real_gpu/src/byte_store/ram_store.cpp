#include "hbf_eventlab/data/ram_store.hpp"
#include "hbf_eventlab/data/read_transfer_probe.hpp"
#include "hbf_eventlab/data/ssd_store.hpp"

#include <algorithm>
#include <bitset>
#include <chrono>
#include <cstring>
#include <fstream>
#include <mutex>

namespace hbf_eventlab::data {
namespace {

struct RamLedger {
    explicit RamLedger(std::size_t bytes) : limit(bytes) {
        if (!limit || limit % dlu_bytes) throw std::invalid_argument("RAM backing budget must contain whole pages");
    }
    void record(const char* event, ExtentId id, StoreRegion region, StoreRange range) noexcept {
        const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        audit << now << '\t' << event << '\t' << id.session << '\t' << id.slot << '\t' << id.generation
              << '\t' << static_cast<unsigned>(region) << '\t' << range.offset << '\t' << range.bytes
              << '\t' << counters.registered_bytes << '\t' << counters.reserved_bytes
              << '\t' << counters.backing_bytes << '\t' << counters.valid_bytes << '\t' << counters.staging_bytes
              << '\t' << counters.read_bytes << '\t' << counters.write_bytes << '\t' << counters.copy_bytes
              << '\t' << counters.zero_bytes << '\n';
        if (!audit) counters.audit_failed = true;
    }
    const std::size_t limit;
    RamUsage counters;
    std::mutex mutex;
    std::ofstream audit;
    bool closed = false;
};

struct RamPage final : StoreBacking {
    RamPage(std::shared_ptr<RamLedger> owner, ExtentId identity, StoreRegion area)
        : ledger(std::move(owner)), id(identity), region(area) {}
    ~RamPage() override {
        if (!registered) return;
        std::lock_guard<std::mutex> guard(ledger->mutex);
        auto& usage = ledger->counters;
        if (payload) {
            payload.reset();
            usage.backing_bytes -= dlu_bytes;
            usage.valid_bytes -= valid.count();
            ++usage.releases;
            ledger->record("release-backing", id, region, {0,dlu_bytes});
        }
        if (credited) usage.reserved_bytes -= dlu_bytes;
        usage.registered_bytes -= dlu_bytes;
        ledger->record("unregister", id, region, {0,dlu_bytes});
    }
    bool contains(StoreRange range) const {
        if (!payload) return false;
        if (valid.all()) return true;
        for (std::size_t i = range.offset; i < range.offset + range.bytes; ++i)
            if (!valid.test(i)) return false;
        return true;
    }
    void mark_valid(StoreRange range) {
        const auto before = valid.count();
        if (range.bytes == dlu_bytes) valid.set();
        else for (std::size_t i = range.offset; i < range.offset + range.bytes; ++i) valid.set(i);
        ledger->counters.valid_bytes += valid.count() - before;
    }
    std::shared_ptr<RamLedger> ledger;
    ExtentId id;
    StoreRegion region;
    bool registered = false, credited = false;
    std::unique_ptr<std::uint8_t[]> payload;
    std::bitset<dlu_bytes> valid;
};

class RamMedium final : public ByteMedium {
public:
    RamMedium(std::size_t limit, std::shared_ptr<ReadTransferProbe> probe)
        : ledger_(std::make_shared<RamLedger>(limit)), probe_(std::move(probe)) {}

    std::filesystem::path open(const std::filesystem::path& prefix, std::uint64_t logical_bytes) override {
        const auto path = prefix.native() + std::filesystem::path(".memory.tsv").native();
        if (std::filesystem::exists(path)) throw std::invalid_argument("RAM memory audit already exists");
        ledger_->audit.open(path);
        ledger_->audit << "wall_ns\tevent\tsession\tslot\tgeneration\tregion\toffset\tbytes"
            "\tregistered_bytes\treserved_bytes\tbacking_bytes\tvalid_bytes\tstaging_bytes"
            "\tread_bytes\twrite_bytes\tcopy_bytes\tzero_bytes\n";
        if (!ledger_->audit) throw std::runtime_error("cannot open RAM memory audit");
        ledger_->counters.logical_bytes = static_cast<std::size_t>(logical_bytes);
        ledger_->record("open", {}, StoreRegion::Temporary, {0,static_cast<std::size_t>(logical_bytes)});
        return prefix;
    }
    std::size_t transfer_granule() const noexcept override { return 1; }

    std::optional<std::shared_ptr<StoreBacking>> reserve(ExtentId id, StoreRegion region, bool guaranteed) override {
        auto page = std::make_shared<RamPage>(ledger_, id, region);
        std::lock_guard<std::mutex> guard(ledger_->mutex);
        auto& usage = ledger_->counters;
        if (guaranteed && usage.reserved_bytes == ledger_->limit) return std::nullopt;
        if (guaranteed) {
            page->credited = true;
            usage.reserved_bytes += dlu_bytes;
        }
        page->registered = true;
        usage.registered_bytes += dlu_bytes;
        ledger_->record("register", id, region, {0,dlu_bytes});
        return page;
    }
    bool prepare_write(const StoreExtent& extent) override {
        auto& p = page(extent);
        std::lock_guard<std::mutex> guard(ledger_->mutex);
        if (p.payload) return true;
        auto& usage = ledger_->counters;
        if (!p.credited && usage.reserved_bytes == ledger_->limit) return false;
        // Allocation alone grants no valid bytes. The worker publishes validity
        // only after the corresponding host write/copy executes.
        p.payload.reset(new std::uint8_t[dlu_bytes]);
        if (!p.credited) {
            p.credited = true;
            usage.reserved_bytes += dlu_bytes;
        }
        usage.backing_bytes += dlu_bytes;
        usage.peak_backing_bytes = std::max(usage.peak_backing_bytes, usage.backing_bytes);
        ++usage.allocations;
        ledger_->record("allocate-backing", p.id, p.region, {0,dlu_bytes});
        return true;
    }
    void renewed(const StoreExtent& extent) noexcept override {
        auto& p = page(extent);
        std::lock_guard<std::mutex> guard(ledger_->mutex);
        ledger_->counters.valid_bytes -= p.valid.count();
        p.valid.reset();
        p.id = extent.id();
        ledger_->record("renew", p.id, p.region, {0,dlu_bytes});
    }
    bool valid(const StoreExtent& extent, StoreRange range) const override {
        if (!range.bytes || range.offset >= dlu_bytes || range.bytes > dlu_bytes - range.offset)
            throw std::out_of_range("RAM validity range crosses page boundary");
        auto& p = page(extent);
        std::lock_guard<std::mutex> guard(ledger_->mutex);
        return p.contains(range);
    }
    std::size_t read(const StoreExtent& extent, StoreRange range, std::uint8_t* dst) override {
        auto& p = page(extent);
        std::lock_guard<std::mutex> guard(ledger_->mutex);
        if (!p.contains(range)) throw std::logic_error("uninitialized RAM read");
        const auto source = p.payload.get() + range.offset;
        if (probe_ && extent.region() == StoreRegion::Nand && range.bytes > 1) {
            const auto half = range.bytes / 2;
            std::memset(dst + half, 0xd3, range.bytes - half);
            std::memcpy(dst, source, half);
            probe_->observe({extent.offset()+range.offset,range.bytes,half,dst,source,nullptr,0});
            if (probe_->fail_partial_ram_read()) {
                ledger_->counters.read_bytes += half;
                ledger_->record("read-partial-error",p.id,p.region,{range.offset,half});
                throw std::runtime_error("injected inside RAM read after partial copy");
            }
            std::memcpy(dst + half, source + half, range.bytes - half);
        } else std::memcpy(dst, source, range.bytes);
        ledger_->counters.read_bytes += range.bytes;
        ledger_->record("read", p.id, p.region, range);
        return range.bytes;
    }
    std::size_t write(const StoreExtent& extent, StoreRange range, const std::uint8_t* src) override {
        auto& p = page(extent);
        std::lock_guard<std::mutex> guard(ledger_->mutex);
        std::memcpy(p.payload.get() + range.offset, src, range.bytes);
        p.mark_valid(range);
        ledger_->counters.write_bytes += range.bytes;
        ledger_->record("write", p.id, p.region, range);
        return range.bytes;
    }
    bool supports_direct_copy() const noexcept override { return true; }
    std::size_t copy(const StoreExtent& source, const StoreExtent& destination, std::uint64_t mask) override {
        auto& src = page(source);
        auto& dst = page(destination);
        std::lock_guard<std::mutex> guard(ledger_->mutex);
        if (!src.valid.all()) throw std::logic_error("incomplete RAM page copy source");
        ledger_->record("copy-source", src.id, src.region, {0,dlu_bytes});
        auto& usage = ledger_->counters;
        if (mask == UINT64_MAX) {
            std::memmove(dst.payload.get(), src.payload.get(), dlu_bytes);
            usage.copy_bytes += dlu_bytes;
        } else {
            for (std::size_t i = 0; i < fragments_per_dlu; ++i) {
                const auto offset = i * host_unit_bytes;
                if (mask & (std::uint64_t{1} << i)) {
                    std::memmove(dst.payload.get()+offset, src.payload.get()+offset, host_unit_bytes);
                    usage.copy_bytes += host_unit_bytes;
                } else {
                    std::memset(dst.payload.get()+offset, 0, host_unit_bytes);
                    usage.zero_bytes += host_unit_bytes;
                }
            }
        }
        dst.mark_valid({0,dlu_bytes});
        ledger_->record("copy-destination", dst.id, dst.region, {0,dlu_bytes});
        return dlu_bytes;
    }
    std::shared_ptr<std::uint8_t> make_transfer_buffer() override {
        // The deleter keeps accounting alive even if the owner closes before a
        // completed read has been taken. Allocation failure leaves no debit.
        auto bytes = std::make_unique<std::uint8_t[]>(dlu_bytes);
        {
            std::lock_guard<std::mutex> guard(ledger_->mutex);
            auto& usage = ledger_->counters;
            usage.staging_bytes += dlu_bytes;
            usage.peak_staging_bytes = std::max(usage.peak_staging_bytes, usage.staging_bytes);
            ledger_->record("allocate-staging", {}, StoreRegion::Temporary, {0,dlu_bytes});
        }
        return {bytes.release(), [owner=ledger_](std::uint8_t* ptr) {
            delete[] ptr;
            std::lock_guard<std::mutex> guard(owner->mutex);
            owner->counters.staging_bytes -= dlu_bytes;
            owner->record("release-staging", {}, StoreRegion::Temporary, {0,dlu_bytes});
        }};
    }
    RamUsage memory() const {
        std::lock_guard<std::mutex> guard(ledger_->mutex);
        return ledger_->counters;
    }
    void close() noexcept override {
        std::lock_guard<std::mutex> guard(ledger_->mutex);
        if (ledger_->closed) return;
        ledger_->closed = true;
        ledger_->record("close", {}, StoreRegion::Temporary, {0,0});
        ledger_->audit.flush();
        ledger_->counters.audit_failed |= !ledger_->audit;
    }

private:
    RamPage& page(const StoreExtent& extent) const {
        auto* p = static_cast<RamPage*>(backing(extent));
        if (!p || p->ledger != ledger_) throw std::invalid_argument("foreign RAM extent");
        return *p;
    }
    std::shared_ptr<RamLedger> ledger_;
    std::shared_ptr<ReadTransferProbe> probe_;
};

} // namespace

RamStore::RamStore(const std::filesystem::path& path, const StoreConfig& config, std::size_t limit)
    : ByteStore(path, config, std::make_unique<RamMedium>(limit,config.nand_read_probe)) {}
RamUsage RamStore::memory() const { return static_cast<const RamMedium&>(medium()).memory(); }
bool RamStore::valid(const StoreExtent& extent, std::size_t offset, std::size_t bytes) const {
    if (!extent || extent.id().session != session()) throw std::invalid_argument("foreign RAM extent");
    return medium().valid(extent, {offset,bytes});
}

std::unique_ptr<ByteStore> open_byte_store(const std::string& backend, const std::string& location,
    const std::filesystem::path& path, const StoreConfig& config, std::size_t limit) {
    if (location != "Host") throw std::invalid_argument("unsupported payload location");
    if (backend == "host-ram") return std::make_unique<RamStore>(path, config, limit);
    if (backend == "physical-ssd") return std::make_unique<SsdStore>(path, config);
    throw std::invalid_argument("unknown byte-store backend");
}

} // namespace hbf_eventlab::data
