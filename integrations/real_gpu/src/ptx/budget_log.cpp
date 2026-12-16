#include "budget_log.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cmath>

namespace gpu_ra {
using J=nlohmann::json;
using U64=std::uint64_t;
namespace {
J serialize(const hbflab::BudgetInterval& e) {
    return {{"refresh_reason",e.reason},{"parent_or_cohort_id",std::to_string(e.id)},{"interval_start_executed",std::to_string(e.start)},
        {"interval_end_executed",std::to_string(e.end)},{"executed_delta",std::to_string(e.end-e.start)},
        {"absolute_limit",std::to_string(e.ceiling)},{"peak_events_per_tick",std::to_string(e.peak_events)},
        {"peak_rounds_per_tick",std::to_string(e.peak_rounds)},{"wall_ns",std::to_string(e.wall_ns)},{"terminal_status",e.status},
        {"globals",std::to_string(e.globals)},{"fragments",std::to_string(e.fragments)},{"ingress_attempts",std::to_string(e.attempts)}};
}
J statistics(std::vector<U64> values,U64 total_pages) {
    if(values.empty()) return nullptr;
    std::sort(values.begin(),values.end());
    long double sum=0;for(auto v:values) sum+=v;
    const auto n=values.size();const double mean=double(sum/n);
    const double median=double(values[(n-1)/2])/2+double(values[n/2])/2;
    const U64 p95=values[(95*n+99)/100-1];
    return {{"mean",mean},{"median",median},{"p95",std::to_string(p95)},{"maximum",std::to_string(values.back())},
        {"forecast_mean",mean*total_pages},{"forecast_p95_scenario",double(sum)+(total_pages-n)*double(p95)}};
}
}
BudgetLog::BudgetLog(const std::filesystem::path& dir,const std::vector<page_service::RangeSpec>& specs,U64 granule_pages):dir_(dir) {
    if(!granule_pages) throw std::invalid_argument("reservation granule must contain at least one page");
    for(const auto& r:specs) {
        const auto pages=r.bytes/4096+(r.bytes%4096!=0);
        valid_bytes_=hbf_eventlab::checked_add(valid_bytes_,r.bytes);valid_pages_+=pages;
        reserved_pages_+=(pages+granule_pages-1)/granule_pages*granule_pages;
    }
    intervals_.exceptions(std::ios::failbit|std::ios::badbit);intervals_.open(dir_/"budget-intervals.jsonl",std::ios::binary);
}
void BudgetLog::observe(const hbflab::BudgetInterval& e) {
    const auto delta=e.end-e.start;
    if(e.start!=end_ || e.end<e.start || e.ceiling<e.end) throw std::runtime_error("EventLab budget interval did not conserve its counter");
    end_=e.end;allowance_=std::max(allowance_,e.ceiling-e.start);
    smallest_headroom_=std::min(smallest_headroom_,e.ceiling-e.end);
    if(delta>peak_delta_) {peak_delta_=delta;peak_id_=e.id;}
    peak_tick_=std::max(peak_tick_,e.peak_events);peak_rounds_=std::max(peak_rounds_,e.peak_rounds);
    intervals_<<serialize(e).dump()<<'\n';
    if(e.reason=="initialization_write" && e.status=="completed") {
        ++writes_;init_ns_+=e.wall_ns;init_events_+=delta;
        if(prefix_.size()<256) prefix_.push_back(e);
        if(writes_==std::min<U64>(256,reserved_pages_) || writes_==reserved_pages_) {intervals_.flush();save();}
    }
    if(e.reason=="finish_tail") {tail_events_=delta;tail_ns_=e.wall_ns;intervals_.flush();save();}
    if(e.status!="completed") {intervals_.flush();save();}
}
void BudgetLog::save() const {
    J prefix=J::array(); std::vector<U64> events,walls;
    for(const auto& e:prefix_) {prefix.push_back(serialize(e));events.push_back(e.end-e.start);walls.push_back(e.wall_ns);}
    J report={{"schema","gpu_ra.initialization_budget.v1"},{"valid_bytes",std::to_string(valid_bytes_)},
        {"valid_pages",std::to_string(valid_pages_)},{"reservation_pages",std::to_string(reserved_pages_)},
        {"padding_pages",std::to_string(reserved_pages_-valid_pages_)},{"initialization_write_parents",std::to_string(writes_)},
        {"prefix_intervals",prefix},{"prefix_wall_ns",statistics(walls,reserved_pages_)},{"prefix_events",statistics(events,reserved_pages_)},
        {"initialization_wall_ns",std::to_string(init_ns_)},{"initialization_executed_events",std::to_string(init_events_)},
        {"cumulative_executed_events",std::to_string(end_)},{"observed_interval_max",std::to_string(peak_delta_)},
        {"peak_interval_id",std::to_string(peak_id_)},{"max_events_per_batch",std::to_string(allowance_)},
        {"smallest_interval_headroom",std::to_string(smallest_headroom_)},{"peak_events_per_tick",std::to_string(peak_tick_)},
        {"peak_rounds_per_tick",std::to_string(peak_rounds_)},{"finish_events",std::to_string(tail_events_)},{"finish_wall_ns",std::to_string(tail_ns_)}};
    const auto tmp=dir_/"initialization-budget.partial.json";
    std::ofstream out;out.exceptions(std::ios::badbit|std::ios::failbit);out.open(tmp,std::ios::binary);out<<report.dump(2)<<'\n';out.close();
    std::filesystem::copy_file(tmp,dir_/"initialization-budget.json",std::filesystem::copy_options::overwrite_existing);
    std::filesystem::remove(tmp);
}
}
