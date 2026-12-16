#include "calibration.hpp"
#include <algorithm>
#include <array>
#include <fstream>

namespace gpu_ra::profiling {
using core::Json;
static Json reduce_samples(const Json& warm,const Json& samples) {
    if(warm.at("collector_enabled").get<bool>() || samples.size()!=3) core::fail("PROFILE_BOUNDARY_MISMATCH",8);
    Json rows=Json::array();
    for(unsigned i=0;i<3;++i) {
        const auto& s=samples.at(i);
        if(!s.at("collector_enabled").get<bool>() || s.at("witness")!=warm.at("witness") || s.at("rows").size()!=warm.at("rows").size())
            core::fail("NATIVE_BASELINE_UNSTABLE",7);
        for(size_t j=0;j<s.at("rows").size();++j) {
            const auto& r=s.at("rows").at(j);const auto& w=warm.at("rows").at(j);
            if(r.at("boundary")!=w.at("boundary") || r.at("path")!=w.at("path")) core::fail("NATIVE_BASELINE_UNSTABLE",7);
            const auto n=core::number(r.at("records")),v=core::number(r.at("duration_ps"));
            if((n!=0)!=(v!=0)) core::fail("PROFILE_INVALID_INTERVAL",6);
            if(i && ((n!=0)!=(core::number(samples.at(0).at("rows").at(j).at("records"))!=0)))
                core::fail("NATIVE_BASELINE_UNSTABLE",7);
            if(i && r.value("gpu_path_sha256",std::string{})!=samples.at(0).at("rows").at(j).value("gpu_path_sha256",std::string{}))
                core::fail("NATIVE_BASELINE_UNSTABLE",7);
        }
    }
    for(size_t j=0;j<samples.at(0).at("rows").size();++j) {
        std::array<core::U64,3> costs;
        for(size_t i=0;i<3;++i) costs[i]=core::number(samples.at(i).at("rows").at(j).at("duration_ps"));
        std::sort(costs.begin(),costs.end());
        const auto& first=samples.at(0).at("rows").at(j);
        rows.push_back({{"boundary",first.at("boundary")},{"path",first.at("path")},{"duration_ps",std::to_string(costs[1])},
            {"activity_present",costs[1]!=0},{"minimum_ps",std::to_string(costs[0])},{"maximum_ps",std::to_string(costs[2])}});
        if(first.contains("gpu_path_sha256")) rows.back()["gpu_path_sha256"]=first.at("gpu_path_sha256");
    }
    return rows;
}
Json acquire_profile(const Json& identity,const std::filesystem::path& input,const std::filesystem::path& output,
                     const SampleFn& sample) {
    const auto attached=core::hash(identity);
    if(!input.empty()) {
        std::ifstream stream(input,std::ios::binary);
        if(!stream) core::fail("PROFILE_IDENTITY_MISMATCH",5);
        std::string text((std::istreambuf_iterator<char>(stream)),{});
        auto profile=core::parse(text);
        if(profile.at("schema")!="gpu_ra.frozen_compute.v1" || profile.at("identity")!=identity ||
           profile.at("identity_sha256")!=attached || profile.at("rows_sha256")!=core::hash(profile.at("rows")) ||
           profile.at("sample_sha256")!=core::hash(profile.at("samples")) || profile.at("collector_schema")!="cupti_activity_union_v1" ||
           profile.at("rows")!=reduce_samples(profile.at("warmup"),profile.at("samples"))) core::fail("PROFILE_IDENTITY_MISMATCH",5);
        return profile;
    }
    const auto warm=sample(false,0);
    Json samples=Json::array();
    for(unsigned i=0;i<3;++i) samples.push_back(sample(true,i));
    const auto rows=reduce_samples(warm,samples);
    Json profile={{"schema","gpu_ra.frozen_compute.v1"},{"engine_origin_commit_full_sha","082e41bfc3926e6d0085b4c37ed01ca15c4359a4"},
        {"identity",identity},{"identity_sha256",attached},{"warmup",warm},{"samples",samples},{"sample_sha256",core::hash(samples)},
        {"rows",rows},{"rows_sha256",core::hash(rows)},{"collector_schema","cupti_activity_union_v1"},
        {"compatibility_result","matched_native_identity"}};
    if(!output.empty()) {
        if(std::filesystem::exists(output)) core::fail("PROFILE_ALREADY_EXISTS",2);
        std::ofstream out;out.exceptions(std::ios::failbit|std::ios::badbit);out.open(output,std::ios::binary);out<<profile.dump(2)<<'\n';out.close();
    }
    return profile;
}
}
