#include "calibration.hpp"
#include "replay.hpp"
#include "region_session.hpp"
#include "tile_evidence_fixture.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
using namespace gpu_ra::core;
namespace fs=std::filesystem;
Json document(const fs::path& f){std::ifstream in(f,std::ios::binary);if(!in) fail("TRACE_TRUNCATED",9);return parse(std::string(std::istreambuf_iterator<char>(in),{}));}
int main(int n,char** a) try {
    if(n==4 && std::string(a[1])=="bridge-run"){std::cout<<record_configured(fs::u8path(a[2]),fs::u8path(a[3])).dump()<<'\n';return 0;}
    if((n==3 || n==4) && std::string(a[1])=="bridge-replay"){std::cout<<replay_configured(fs::u8path(a[2]),n==4?fs::u8path(a[3]):fs::path{}).dump()<<'\n';return 0;}
    if(n==2 && std::string(a[1])=="capabilities"){std::cout<<R"({"method":"host","abi_version":"1","vocabulary":"platform_target_events_v2"})"<<'\n';return 0;}
    if(n==4 && std::string(a[1])=="replay" && std::string(a[2])=="--trace"){std::cout<<replay(fs::u8path(a[3])).dump()<<'\n';return 0;}
    if(n==4 && std::string(a[1])=="region-evidence-fixture"){
        TraceOptions trace;trace.directory=fs::u8path(a[3]);trace.run="region-fixture-v1";trace.chunk=5;
        RegionSession s(fs::u8path(a[2]),{{"fixture",0,4096,1}},{{"first",10000},{"last",20000}},0,trace);
        s.begin(1);s.compute("first");auto t=s.admit("fixture_read",{"fixture"});s.compute("last");s.complete(t);s.end();
        std::cout<<s.finish().dump()<<'\n';return 0;
    }
    if(n==4 && std::string(a[1])=="tile-evidence-fixture"){
        std::cout<<gpu_ra::tile_evidence_fixture(document(fs::u8path(a[2])),fs::u8path(a[3])).dump()<<'\n';return 0;
    }
    if(n==4 && std::string(a[1])=="freeze-profile"){
        auto capture=document(fs::u8path(a[2]));auto table=gpu_ra::profiling::acquire_profile(capture.at("identity"),{},fs::u8path(a[3]),[&](bool active,unsigned i){return active?capture.at("samples").at(i):capture.at("warmup");});
        std::cout<<Json({{"status","passed"},{"rows_sha256",table.at("rows_sha256")},{"sample_sha256",table.at("sample_sha256")}}).dump()<<'\n';return 0;
    }
    fail("NONCANONICAL_OR_INVALID_FIELD",2);
} catch(const Error& e){std::cerr<<Json({{"status","failed"},{"error_code",e.code},{"error_category",e.category},{"exit_code",std::to_string(e.exit_code)},{"replay_complete",false},{"target_valid",false},{"target_gpu_media_time_ps",nullptr}}).dump()<<'\n';return e.exit_code;}
catch(const std::exception& e){std::cerr<<Json({{"status","failed"},{"error",e.what()}}).dump()<<'\n';return 1;}
