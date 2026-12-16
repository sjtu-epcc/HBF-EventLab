#pragma once
#include "page_service.hpp"
#include "hbflab/backend.hpp"
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace gpu_ra {
enum class ReservationLayout { block_groups, selected_pages };
inline constexpr char selected_page_layout[] = "selected_pages_v1";
inline bool has_media_ini(const nlohmann::json& j) {
    return j.contains("eventlab_ini") || j.contains("eventlab_ini_text") || j.contains("effective_ini");
}
inline void configure_backend(hbflab::BackendOptions& options,const nlohmann::json& j,const std::filesystem::path& directory={}) {
    options.media=read_media_settings(j,directory);
    options.geometry=resolved_media(options.media).values().device.geometry;
}
inline hbflab::BackendOptions backend_options(const page_service::PlatformConfig& cfg) {
    hbflab::BackendOptions options;
    options.geometry.pages_per_block=cfg.pages_per_block;
    options.geometry.blocks_per_bank=cfg.blocks_per_bank;
    options.max_events_per_batch=cfg.max_events;
    options.resident_fragments=256;
    if(cfg.session_file) {
        const std::filesystem::path path(cfg.session_file);
        std::ifstream input(path);
        if(!input) throw std::invalid_argument("cannot open GPU_RA media session");
        configure_backend(options,nlohmann::json::parse(input),path.parent_path());
    } else if(cfg.session_text) configure_backend(options,nlohmann::json::parse(cfg.session_text));
    options.coalesce_capacity_feedback=true;
    return options;
}
inline void reserve_layout(hbflab::TimingBackend& backend,const hbflab::BackendOptions& options,
                           const std::vector<std::pair<uint64_t,uint64_t>>& layout,
                           ReservationLayout policy=ReservationLayout::block_groups) {
    uint64_t next=0, group=options.media.configured()?4096:uint64_t(options.geometry.block_group_dlus())*4096;
    const bool exact=policy==ReservationLayout::selected_pages;
    if(exact && layout.size()!=1) throw std::runtime_error("selected page layout requires one range");
    for(auto [logical,bytes]:layout) {
        if(logical<next || logical%group || !bytes || bytes>UINT64_MAX-(group-1)) throw std::runtime_error("invalid media layout");
        if(exact && bytes%4096) throw std::runtime_error("selected range must comprise whole pages");
        const auto reserved=exact ? bytes : (bytes+group-1)/group*group;
        if(logical>UINT64_MAX-reserved) throw std::runtime_error("media layout overflow");
        if(logical>next) backend.reserve_gap(logical-next);
        const auto base=exact ? backend.reserve_selected_pages(reserved) : backend.reserve(reserved);
        if(base!=logical) throw std::runtime_error("media reservation mismatch");
        next=logical+reserved;
    }
    if(options.target_parent_yield) {
        const auto origin=backend.target_frontier();
        if(!origin.causal_continuation) throw std::runtime_error("TARGET_ADMISSION_FLOOR_CLOSED");
    } else if(!backend.drained()) throw std::runtime_error("media initialization did not drain");
}
template<class Complete>
void service_cohort(hbflab::TimingBackend& backend, const std::vector<hbflab::TimedRead>& reads, Complete complete, uint64_t id_base=0) {
    if(reads.empty() || reads.size()>16) throw std::runtime_error("invalid cohort size");
    backend.begin_stream(16);
    if(id_base>UINT64_MAX-reads.size()) throw std::overflow_error("cohort ticket overflow");
    for(std::size_t i=0;i<reads.size();++i) backend.submit_read(id_base+i+1,reads[i]);
    std::size_t finished=0;
    bool advanced;
    do {
        advanced=backend.advance_before(UINT64_MAX);
        for(const auto& item:backend.take_completed()) {
            if(item.id<=id_base || item.id-id_base>reads.size()) throw std::runtime_error("unknown completion");
            complete(std::size_t(item.id-id_base-1),item.result);
            ++finished;
        }
    } while(advanced);
    if(finished!=reads.size()) throw std::runtime_error("incomplete cohort");
    backend.end_stream();
}
}
