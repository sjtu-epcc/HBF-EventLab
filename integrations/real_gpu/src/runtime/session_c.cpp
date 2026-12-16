#include "session_c.hpp"
#include "session.hpp"
#include <cstring>
#include <fstream>
#include <limits>

namespace {
using Session=gpu_ra::RuntimeSession;
using U64=uint64_t;
using Json=nlohmann::json;
thread_local std::string error_text,response;
template<class F> int call(F action) {
    try {action();error_text.clear();return 0;}
    catch(const std::exception& e) {error_text=e.what();return -1;}
}
struct Configuration {
    gpu_ra::MediaSettings media;
    Json effective;
    Configuration(const Json& j,const std::filesystem::path& directory)
        :media(gpu_ra::read_media_settings(j,directory)),effective(gpu_ra::media_header(media)) {
        const auto& scope=j.at("workload");
        if((scope.at("semantics")!="immutable_image_v1" && scope.at("semantics")!="versioned_region_v1") ||
           scope.at("object").get<std::string>().empty() ||
           !scope.at("bytes").is_number_unsigned() || scope.at("bytes")==0 ||
           !scope.at("global_base").is_number_unsigned() || scope.at("global_base").get<U64>()%4096)
            throw std::invalid_argument("invalid immutable workload");
        if(media.time.is_null() || media.time.at("arrival_source")!="logical_dependencies")
            throw std::invalid_argument("source session requires logical dependency time");
        if(scope.at("semantics")=="versioned_region_v1" && media.data_mode=="timing_only")
            throw std::invalid_argument("versioned region requires external storage");
        effective["workload"]=scope;
        for(const auto* key:{"ticket_limit","fragment_limit"}) {
            if(!j.at(key).is_number_unsigned() || j.at(key)==0) throw std::invalid_argument("invalid admission limit");
            effective[key]=j.at(key);
        }
        effective["record_selections"]=j.value("record_selections",false);
        effective["observe_sources"]=j.value("observe_sources",true);
        if(!effective.at("observe_sources").get<bool>() && media.data_mode!="timing_only")
            throw std::invalid_argument("data delivery requires source observations");
    }
};
struct State {
    Json config;
    Session runtime;
    State(Configuration parsed,Session::Bytes bytes)
        :config(std::move(parsed.effective)),runtime(std::move(parsed.media),
            config.at("workload").at("global_base").get<U64>(),std::move(bytes),config.at("ticket_limit").get<U64>(),
            config.at("fragment_limit").get<U64>(),config.at("record_selections").get<bool>(),config.at("observe_sources").get<bool>(),
            config.at("workload").at("semantics")=="versioned_region_v1") {}
};
State& state(void* p) {
    if(!p) throw std::invalid_argument("missing session handle");
    return *static_cast<State*>(p);
}
}
extern "C" {
const char* ra_source_error(void) {return error_text.c_str();}
const char* ra_source_resolve_config(const char* json,const char* directory) {
    if(call([&] {
        if(!json || !directory) throw std::invalid_argument("missing configuration or base directory");
        response=Configuration(Json::parse(json),std::filesystem::u8path(directory)).effective.dump();
    })) return nullptr;
    return response.c_str();
}
int ra_source_open(const char* path,const uint8_t* bytes,U64 size,void** handle) {
    if(handle) *handle=nullptr;
    return call([&] {
        if(!path || !bytes || !size || !handle) throw std::invalid_argument("missing source session or image");
        const auto file=std::filesystem::u8path(path);
        std::ifstream in(file);
        Configuration parsed(Json::parse(in),file.parent_path());
        if(parsed.media.data_mode!="timing_only" && parsed.media.store_path.empty()) {
            parsed.media.store_path=file;
            parsed.media.store_path+=".store";
        }
        if(parsed.effective.at("workload").at("bytes")!=size) throw std::invalid_argument("image size differs from workload");
        *handle=new State(std::move(parsed),Session::Bytes(bytes,bytes+size));
    });
}
int ra_source_replace(void* handle,const uint8_t* bytes,U64 size) {
    return call([&] {
        auto& s=state(handle);
        if(!bytes||size!=s.config.at("workload").at("bytes").get<U64>())
            throw std::invalid_argument("invalid replacement");
        s.runtime.replace(Session::Bytes(bytes,bytes+size));
    });
}
void ra_source_close(void* handle) {delete static_cast<State*>(handle);}
int ra_source_now(void* handle,U64* value) {
    return call([&]{
        if(!value) throw std::invalid_argument("missing time destination");
        *value=state(handle).runtime.now();
    });
}
int ra_source_advance(void* handle,U64 tick) {
    return call([&]{state(handle).runtime.advance(tick);});
}
int ra_source_submit(void* handle,U64 address,U64 bytes,U64 arrival,int mismatch,U64* ticket) {
    return call([&] {
        if(!ticket) throw std::invalid_argument("missing ticket destination");
        *ticket=0;
        auto id=state(handle).runtime.try_submit(address,bytes,arrival,mismatch?
            std::optional<U64>(std::numeric_limits<U64>::max()):std::nullopt);
        *ticket=id.value_or(0);
    });
}
int ra_source_cancel(void* handle,U64 ticket) {
    return call([&]{state(handle).runtime.cancel(ticket);});
}
int ra_source_resolve(void* handle,U64 ticket,uint8_t* destination,U64 capacity,
                      U64* completed,U64* returned,int* success) {
    return call([&] {
        if(!completed || !returned || !success) throw std::invalid_argument("missing resolve output");
        *completed=0;*returned=0;*success=0;
        auto result=state(handle).runtime.resolve(ticket);
        *completed=result.completed;
        if(result.cancelled || !result.success) return;
        if(result.payload.size()>capacity || (!result.payload.empty() && !destination))
            throw std::length_error("invalid destination buffer (ticket consumed)");
        if(!result.payload.empty()) std::memcpy(destination,result.payload.data(),result.payload.size());
        *returned=result.payload.size();*success=1;
    });
}
const char* ra_source_stats(void* handle) {
    if(call([&]{
        auto& s=state(handle);
        auto result=s.runtime.snapshot();
        result["resolved_config"]=s.config;
        response=result.dump();
    })) return nullptr;
    return response.c_str();
}
}
