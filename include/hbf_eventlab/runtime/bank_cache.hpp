#pragma once
#include "hbf_eventlab/runtime/device_runtime_state.hpp"
#include "hbf_eventlab/interfaces/read_result_storage.hpp"
#include "hbf_eventlab/interfaces/assembly_storage.hpp"
#include <map>
#include <vector>

namespace hbf_eventlab {
struct CacheFill { BankKey bank; std::uint32_t slot; Generation generation; };
// 4KiB slots per physical Bank. Invalidating a tag preserves pinned results.
class BankCache final : public IReadResultStorage {
public:
    explicit BankCache(std::uint32_t pages_per_bank=2);
    bool contains(PhysicalNandAddress) const;
    bool can_fill(BankKey) const;
    std::optional<CacheFill> begin_fill(PhysicalNandAddress,const PageData*);
    // A reservation excludes competing fills but leaves the old tag readable until close.
    std::optional<CacheFill> reserve_victim(BankKey);
    void close_victim(CacheFill);
    std::optional<CacheFill> replace_reserved(CacheFill,PhysicalNandAddress,const PageData*);
    void finish_fill(CacheFill);
    bool cancel_reservation(CacheFill);
    void cancel_fill(CacheFill);
    std::optional<ReadResultLease> pin(PhysicalNandAddress,bool* reserved_hit=nullptr);
    ReadResultLease pin_fill(CacheFill,std::uint32_t byte_offset);
    void invalidate(PhysicalBlockKey) noexcept;
    void invalidate_page(PhysicalNandAddress) noexcept;
    void invalidate_all() noexcept;
    std::size_t protected_slots() const { return protected_; }
    std::size_t filling_slots() const { return filling_; }
    // Unaddressed reservations are forbidden. pin()/pin_fill() establish ownership.
    std::optional<ReadResultId> reserve() override { throw std::logic_error("Cache reservation needs an address"); }
    void store(ReadResultId,DataToken) override;
    DataToken load(ReadResultId) const override;
    void release(ReadResultId) noexcept override;
    std::size_t used_bytes() const override; // physical slot storage, shared by any number of result handles
    std::size_t capacity_bytes() const override { return banks_.size()*pages_per_bank_*dlu_bytes; }
private:
    struct Slot {
        std::optional<PhysicalNandAddress> tag;
        PageData data{};
        Generation generation{};
        std::uint64_t age=0,prior_age=0;
        std::size_t references=0;
        bool reserved=false, closed=false, filling=false, fill_valid=false;
    };
    struct Ref { CacheFill slot; std::uint32_t fragment; };
    Slot& get(CacheFill);
    const Slot& get(CacheFill) const;
    ReadResultLease reference(CacheFill,std::uint32_t);
    std::uint32_t pages_per_bank_;
    std::map<BankKey,std::vector<Slot>> banks_;
    std::map<ReadResultId,Ref> refs_;
    std::uint64_t next_=0,age_=0;
    std::size_t protected_=0,filling_=0;
};
} // namespace hbf_eventlab

