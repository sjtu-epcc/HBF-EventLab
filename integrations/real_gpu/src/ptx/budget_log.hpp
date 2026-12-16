#pragma once
#include "hbflab/backend.hpp"
#include "page_service.hpp"
#include <filesystem>
#include <fstream>
#include <limits>

namespace gpu_ra {
class BudgetLog {
public:
    BudgetLog(const std::filesystem::path&,const std::vector<page_service::RangeSpec>&,std::uint64_t granule_pages=8);
    void observe(const hbflab::BudgetInterval&);
    void save() const;
private:
    const std::filesystem::path dir_;
    std::ofstream intervals_;
    using U64=std::uint64_t;
    U64 valid_bytes_=0,valid_pages_=0,reserved_pages_=0,writes_=0,init_ns_=0,init_events_=0,end_=0,tail_events_=0,tail_ns_=0;
    U64 peak_delta_=0,peak_id_=0,peak_tick_=0,peak_rounds_=0,allowance_=0;
    U64 smallest_headroom_=std::numeric_limits<U64>::max();
    std::vector<hbflab::BudgetInterval> prefix_;
};
}
