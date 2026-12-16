#include "replay.hpp"
#include "configured_media.hpp"
#include <fstream>
#include <set>

namespace gpu_ra::core {
namespace {
Json load_json(const std::filesystem::path& path) {
    std::ifstream in(path);
    if(!in) throw std::runtime_error("cannot open "+path.u8string());
    return Json::parse(in);
}
Json execute(const MediaSettings& options,const Json& workload) {
    ConfiguredMedia media(options);
    std::set<U64> pages;
    for(const auto& batch:workload.at("batches")) for(const auto& req:batch) {
        const U64 at=req.at(0), bytes=req.at(1);
        if(!bytes || bytes>4096 || req.size()!=2) throw std::invalid_argument("invalid recorded read");
        const U64 last=hbf_eventlab::checked_add(at,bytes-1)/4096;
        for(U64 page=at/4096;page<=last;++page) pages.insert(page);
    }
    if(pages.empty()) throw std::invalid_argument("empty workload");
    for(auto page:pages) media.preload(page*4096,4096);
    media.begin_reads(); U64 id=0;
    Json ends=Json::array();
    for(const auto& batch:workload.at("batches")) {
        const U64 start=media.now(), first=id+1;
        for(const auto& req:batch) media.enqueue(++id,start,req.at(0),req.at(1));
        media.drain();
        for(U64 parent=first;parent<=id;++parent) {
            const auto result=media.completions().at(parent);
            if(!result.success || result.pending) throw std::runtime_error("unsuccessful recorded read");
            ends.push_back(result.at);media.retire(parent);
        }
    }
    auto result=media.result();result["parent_completion_ps"]=std::move(ends);
    return result;
}
}
Json record_configured(const std::filesystem::path& session,const std::filesystem::path& input) {
    const auto options=read_media_settings(load_json(session),session.parent_path());
    const auto workload=load_json(input);
    return {{"schema","gpu_ra_configured_reads_v1"},{"header",media_header(options)},{"workload",workload},{"result",execute(options,workload)}};
}
Json replay_configured(const std::filesystem::path& trace,const std::filesystem::path& override_path) {
    const auto record=load_json(trace);
    if(record.at("schema")!="gpu_ra_configured_reads_v1") throw std::invalid_argument("unknown configured trace schema");
    Json header=record.at("header");
    if(!override_path.empty()) {
        const auto overrides=load_json(override_path);
        if(overrides.contains("eventlab_ini") || overrides.contains("eventlab_ini_text")) header.erase("effective_ini");
        if(overrides.contains("issue_limit")) header.erase("gpu_max_outstanding");
        if(overrides.contains("gpu_max_outstanding")) header.erase("issue_limit");
        header.update(overrides);
    }
    auto result=execute(read_media_settings(header,override_path.parent_path()),record.at("workload"));
    if(override_path.empty()) {
        auto reference_view=result;
        if(!header.contains("time") && !header.contains("sector_requests")) {
            // Earlier v1 timing-only exports used distinct-page repeat accounting and fewer columns.
            reference_view["repeated_senses"]=reference_view.at("senses").get<std::int64_t>()-
                reference_view.at("unique_accessed_pages").get<std::int64_t>();
            for(const auto* key:{"sector_requests","write_buffers","write_deadline_ps","hbf_elapsed_ps",
                "backend_read_bytes","nand_sensed_bytes","unique_sensed_page_versions","total_banks",
                "pages_per_bank","total_cache_bytes","cache_denominator","per_channel_unit"}) reference_view.erase(key);
        }
        if(reference_view!=record.at("result")) throw std::runtime_error("configured replay result or completion tick mismatch");
    }
    return {{"status","passed"},{"exact_replay",override_path.empty()},{"media_statistics",result},{"result",std::move(result)}};
}
}
