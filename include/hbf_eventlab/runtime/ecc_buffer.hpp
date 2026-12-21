#pragma once
#include "hbf_eventlab/common/types.hpp"
#include <map>
#include <optional>

namespace hbf_eventlab {
// reserved includes pages already received. Integrals are page-ps, full_time_ps
// is elapsed time. Use snapshot() to include the open interval at a pause.
struct EccBufferStatistics {
    std::uint64_t reserved=0,occupied=0,peak_reserved=0,peak_occupied=0,
                  reserved_page_ps=0,occupied_page_ps=0,full_time_ps=0,
                  buffer_wait_pages=0,buffer_wait_ps=0,max_wait_ps=0,
                  holding_time_ps=0,released=0;
    std::uint32_t capacity=0;
    Tick updated{};
    EccBufferStatistics snapshot(Tick at) const;
    double mean_reserved(Tick at) const {
        return at.value?double(snapshot(at).reserved_page_ps)/at.value:0;
    }
    double mean_occupied(Tick at) const {
        return at.value?double(snapshot(at).occupied_page_ps)/at.value:0;
    }
};

// No second payload copy. PendingFill owns the page, this pool owns its credit.
class EccBufferPool {
public:
    bool full() const {return capacity_ && entries_.size()>=capacity_;}
    explicit EccBufferPool(std::uint32_t capacity):capacity_(capacity) {}
    void reserve(std::uint64_t,Tick,std::uint64_t,EccBufferStatistics&);
    void arrive(std::uint64_t,Tick,EccBufferStatistics&);
    void release(std::uint64_t,Tick,EccBufferStatistics&);
private:
    struct Entry {Tick at;bool arrived=false;};
    std::uint32_t capacity_;
    std::map<std::uint64_t,Entry> entries_;
};
} // namespace hbf_eventlab
