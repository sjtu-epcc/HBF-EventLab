#include "gpu_ra/platform_c.h"
#include "region_session.hpp"
#include "page_session.hpp"
#ifdef GPU_RA_HOST_CUDA_BYTES
#include "cuda_weight_bindings.hpp"
#include "../runtime/selected_delivery.hpp"
#endif
#include "calibration.hpp"
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <thread>

using namespace gpu_ra::core;
namespace fs=std::filesystem;
static_assert(sizeof(void*)==8 && sizeof(gpu_ra_binding_v1)==80);
static_assert(offsetof(gpu_ra_binding_v1,storage_id_utf8)==24 && offsetof(gpu_ra_binding_v1,device_base)==56);
namespace {
enum class State {Created,Planned,Initialized,Epoch,Closed,Finished,Failed};
struct Host {
    std::thread::id owner=std::this_thread::get_id();
    State state=State::Created;
    Json config,plan,context=Json::object();
    std::map<std::string,RegionBinding> planned;
    std::set<std::string> bound;
    std::map<std::string,U64> addresses;
#ifdef GPU_RA_HOST_CUDA_BYTES
    std::unique_ptr<gpu_ra::CudaWeightBindings> external;
    std::unique_ptr<gpu_ra::SelectedDelivery> selected_source;
#endif
    std::set<U64> handles;
    std::map<std::string,Derived> derived;
    std::unique_ptr<RegionSession> region;
    std::unique_ptr<PageSession> pages;
    U64 consumer_seq=0;
    U64 epoch=0,ticket=0,cursor=0;
    std::string snapshot=R"({"status":"created"})";
    int error=0;
};
std::mutex registry_mutex;
std::map<void*,std::shared_ptr<Host>> registry;
thread_local std::string open_error=R"({"status":"no_open_error"})";
std::string text(const char* buf,U64 size) {
    if(!buf || !size || size>std::numeric_limits<size_t>::max() || std::memchr(buf,0,size)) fail("NONCANONICAL_OR_INVALID_FIELD",2);
    return std::string(buf,static_cast<size_t>(size));
}
Json doc(const char* buf,U64 size) {return parse(text(buf,size));}
Json failure(const Error& e,const Json& context) {
    return {{"status","failed"},{"error_code",e.code},{"error_category",e.category},{"exit_code",std::to_string(e.exit_code)},{"context",context}};
}
void state(const Host& h,std::initializer_list<State> allowed) {
    for(auto s:allowed) if(h.state==s) return;
    fail("SESSION_STATE_MISMATCH",6);
}
std::shared_ptr<Host> find(void* handle) {
    std::lock_guard<std::mutex> lock(registry_mutex);
    auto it=registry.find(handle);
    return it==registry.end()?nullptr:it->second;
}
template<typename Fn> int mutate(void* handle,Fn fn) {
    auto ptr=find(handle);
    if(!ptr || ptr->owner!=std::this_thread::get_id()) return 6;
    auto& s=*ptr;
    if(s.state==State::Failed) return s.error;
    try {fn(s);return 0;}
    catch(const Error& e){s.error=e.exit_code;s.snapshot=failure(e,s.context).dump();}
    catch(const Json::exception&){Error e("NONCANONICAL_OR_INVALID_FIELD","INVALID_CONFIGURATION",2);s.error=2;s.snapshot=failure(e,s.context).dump();}
    catch(const std::exception& e){s.error=6;s.snapshot=Json({{"status","failed"},{"error_code","BACKEND_FAILURE"},{"error_category","RUNTIME_CONTRACT_FAILURE"},{"message",e.what()},{"exit_code","6"}}).dump();}
    s.state=State::Failed;s.ticket=0;
    return s.error;
}
fs::path absolute_path(const Json& value) {
    auto p=fs::u8path(value.get<std::string>());
    if(!p.is_absolute()) fail("NONCANONICAL_OR_INVALID_FIELD",2);return p;
}
void schema(const Json& j,const std::string& id){if(j.at("schema")!=id) fail("UNKNOWN_SCHEMA",2);}
}
extern "C" int gpu_ra_open_v1(const char* data,U64 bytes,void** out) {
    if(!out) return 2;
    *out=nullptr;
    try {
        auto h=std::make_shared<Host>();
        h->config=doc(data,bytes);schema(h->config,"gpu_ra.session_config.v1");
        if(number(h->config.at("abi_version"))!=1) fail("ABI_VERSION_MISMATCH",2);
        clock_capability(h->config.at("access_semantics"),h->config.at("clock"));
        if(!gpu_ra::has_media_ini(h->config)) (void)absolute_path(h->config.at("media_config"));
        std::lock_guard<std::mutex> lock(registry_mutex);registry.emplace(h.get(),h);*out=h.get();return 0;
    } catch(const Error& e){open_error=failure(e,Json::object()).dump();return e.exit_code;}
    catch(...){open_error=failure(Error("NONCANONICAL_OR_INVALID_FIELD","INVALID_CONFIGURATION",2),Json::object()).dump();return 2;}
}
extern "C" int gpu_ra_load_plan_v1(void* raw,const char* data,U64 bytes) {
    return mutate(raw,[&](Host& h){
        state(h,{State::Created});auto p=doc(data,bytes);schema(p,"gpu_ra.host_plan.v1");
        auto copy=p;const auto digest=copy.at("plan_sha256");copy.erase("plan_sha256");if(hash(copy)!=digest) fail("PLAN_IDENTITY_MISMATCH",5);
        if(p.at("clock")!=h.config.at("clock")) fail("UNSUPPORTED_CLOCK_COMBINATION",3);
        if(p.contains("profile_file")) {
            auto profile=gpu_ra::profiling::acquire_profile(p.at("compute_identity"),absolute_path(p.at("profile_file")),{},{});
            if(profile.at("rows")!=p.at("rows") || profile.at("rows_sha256")!=p.at("rows_sha256")) fail("PROFILE_IDENTITY_MISMATCH",5);
        }
        std::set<std::string> boundaries;
        for(const auto& r:p.at("rows")) {
            if(!boundaries.insert(r.at("boundary")).second || r.at("path").get<std::string>().empty()) fail("PROFILE_BOUNDARY_MISMATCH",8);
            if((number(r.at("duration_ps"))!=0)!=r.at("activity_present").get<bool>()) fail("PROFILE_INVALID_INTERVAL",6);
        }
        for(const auto& s:p.at("selected")) {
            RegionBinding b{s.at("storage_id"),number(s.at("logical")),number(s.at("valid_bytes")),number(s.at("generation"))};
            if(!b.valid || !h.planned.emplace(b.id,b).second) fail("UNKNOWN_ALIAS_OVERLAP",3);
        }
        if(h.planned.empty()) fail("UNEXERCISED_REQUIRED_STORAGE",6);
        h.plan=std::move(p);h.state=State::Planned;h.snapshot=R"({"status":"plan_accepted"})";
    });
}
extern "C" int gpu_ra_bind_storage_v1(void* raw,const gpu_ra_binding_v1* b) {
    return mutate(raw,[&](Host& h){
        if(!b) fail("ABI_STRUCT_SIZE",2);
        if(b->abi_version!=1) fail("ABI_VERSION_MISMATCH",2);
        if(b->struct_size<sizeof(*b)) fail("ABI_STRUCT_SIZE",2);
        state(h,{State::Planned});const auto id=text(b->storage_id_utf8,b->storage_id_bytes);
        const auto it=h.planned.find(id);
        if(it==h.planned.end() || !b->context_token || !b->device_base || b->device_ordinal || b->flags!=1 || b->reserved ||
           !b->binding_id || it->second.valid!=b->valid_bytes || it->second.generation!=b->generation ||
           !h.bound.insert(id).second || !h.handles.insert(b->binding_id).second) fail("BINDING_IDENTITY_MISMATCH",5);
        (void)add(b->device_base,b->valid_bytes-1);h.addresses.emplace(id,b->device_base);
    });
}
extern "C" int gpu_ra_initialize_v1(void* raw,U64* origin) {
    if(origin) *origin=0;
    return mutate(raw,[&](Host& h){
        state(h,{State::Planned});if(!origin || h.bound.size()!=h.planned.size()) fail("BINDING_IDENTITY_MISMATCH",5);
        std::vector<RegionBinding> selected;std::vector<CostRow> costs;
        for(const auto& s:h.plan.at("selected")) selected.push_back(h.planned.at(s.at("storage_id").get<std::string>()));
        for(const auto& r:h.plan.at("rows")) costs.push_back({r.at("boundary"),number(r.at("duration_ps")),r.value("tile",false)});
        TraceOptions opt;opt.header=h.plan;opt.run=h.config.value("run_id",std::string("host"));
        if(h.config.contains("trace_dir")) opt.directory=absolute_path(h.config.at("trace_dir"));
        const auto file=h.config.contains("media_config")?absolute_path(h.config.at("media_config")):fs::path{};
        auto options=gpu_ra::platform_media(file,h.config);
        auto* settings=options?&*options:nullptr;
        DeliverWeights deliver;
        if(settings && settings->data_mode!="timing_only") {
#ifdef GPU_RA_HOST_CUDA_BYTES
            const auto kind=h.config.value("delivery_contract",std::string("fixed_image_v1"));
            if(kind=="model_selected_immutable_v1") {
                h.selected_source=std::make_unique<gpu_ra::SelectedDelivery>();
                for(const auto& s:selected)h.selected_source->capture(*settings,s.logical,
                    reinterpret_cast<void*>(h.addresses.at(s.id)),s.valid);
                settings->data_port=h.selected_source.get();
                deliver=[&h](const std::string& id,U64 at,U64 bytes) {
                    auto& b=h.planned.at(id);
                    if(at>b.valid||bytes>b.valid-at)fail("INVALID_SELECTED_RANGE",3);
                    h.selected_source->deliver(b.logical+at,reinterpret_cast<void*>(h.addresses.at(id)+at),bytes);
                };
            } else {
                if(kind!="fixed_image_v1")fail("UNKNOWN_DELIVERY_CONTRACT",3);
                std::vector<gpu_ra::CudaWeightBindings::Binding> bindings;
                for(const auto& s:selected) bindings.push_back({s.id,h.addresses.at(s.id),s.valid});
                h.external=std::make_unique<gpu_ra::CudaWeightBindings>(*settings,bindings);
                deliver=[&h](const std::string& id,U64 at,U64 bytes){h.external->deliver(id,at,bytes);};
            }
#else
            fail("CUDA_BYTE_DELIVERY_UNAVAILABLE",4);
#endif
        }
        if(h.config.at("clock")=="serialized_target_v1") {
            h.region=std::make_unique<RegionSession>(file,std::move(selected),std::move(costs),
                number(h.config.value("hold_ns",Json("0"))),std::move(opt),settings,deliver);*origin=h.region->origin();
        }else if(h.config.at("clock")=="ptx_serial_tile_target_v1" && selected.size()==1){
            h.pages=std::make_unique<PageSession>(file,selected.front(),h.plan,std::move(costs),std::move(opt),settings,deliver);
            *origin=h.pages->origin();
        }else fail("UNSUPPORTED_PTX_TARGET_EXECUTION",3);
        h.state=State::Initialized;h.snapshot=Json({{"status","initialized"},{"origin_ps",std::to_string(*origin)}}).dump();
    });
}
extern "C" int gpu_ra_begin_epoch_v1(void* raw,const char* data,U64 bytes) {
    return mutate(raw,[&](Host& h){state(h,{State::Initialized,State::Closed});
        const auto e=doc(data,bytes);const auto id=number(e.at("epoch"));
        if(id!=h.epoch+1 || id>number(h.plan.at("epochs"))) fail("EPOCH_MISMATCH",6);
        h.epoch=id;if(h.region)h.region->begin(id);else h.pages->begin(id);h.state=State::Epoch;h.derived.clear();
    });
}
extern "C" int gpu_ra_before_consumer_v1(void* raw,const char* data,U64 bytes,U64* ticket) {
    if(ticket) *ticket=0;
    return mutate(raw,[&](Host& h){state(h,{State::Epoch});const auto c=doc(data,bytes);h.context=c;
        if(!ticket || h.ticket || c.at("readiness_kind")!=(h.pages?"PAGE_GATE_ARMED":"REGION_READY") || number(c.at("epoch"))!=h.epoch ||
           c.value("native_reference",false)) fail("UNKNOWN_SELECTED_DISPATCH",3);
        const std::string path=c.at("path");auto it=h.plan.at("allowed_paths").find(path);
        if(it==h.plan.at("allowed_paths").end() || c.at("storage_ids")!=*it) fail("UNKNOWN_SELECTED_DISPATCH",3);
        if(h.region) h.ticket=h.region->admit(c.at("occurrence"),c.at("storage_ids").get<std::vector<std::string>>());
        else {h.ticket=++h.consumer_seq;h.pages->consumer(c.at("occurrence"),h.ticket);}*ticket=h.ticket;
    });
}
extern "C" int gpu_ra_before_tile_v1(void* raw,U64 ticket,const char* data,U64 bytes,U64* out) {
    if(out) *out=0;
    return mutate(raw,[&](Host& h){state(h,{State::Epoch});h.context=doc(data,bytes);
        if(!ticket || ticket!=h.ticket) fail("PTX_TARGET_DEPENDENCY_MISMATCH",8);
        if(!out || !h.pages) fail("UNSUPPORTED_CLOCK_COMBINATION",3);
        *out=h.pages->arm(h.context);
    });
}
extern "C" int gpu_ra_observe_tile_v1(void* raw,U64 ticket,const char* data,U64 bytes) {
    return mutate(raw,[&](Host& h){state(h,{State::Epoch});if(!h.pages || !h.ticket) fail("UNSUPPORTED_CLOCK_COMBINATION",3);
        h.pages->observe(ticket,doc(data,bytes));});
}
extern "C" int gpu_ra_after_tile_v1(void* raw,U64 ticket,const char* data,U64 bytes) {
    return mutate(raw,[&](Host& h){state(h,{State::Epoch});h.context=doc(data,bytes);
        if(!h.pages || !h.ticket || h.cursor>=h.plan.at("rows").size() || !h.plan.at("rows").at(h.cursor).value("tile",false)) fail("PROFILE_BOUNDARY_MISMATCH",8);
        h.pages->done(ticket,h.context);++h.cursor;});
}
extern "C" int gpu_ra_register_derived_v1(void* raw,const char* data,U64 bytes) {
    return mutate(raw,[&](Host& h){state(h,{State::Epoch});const auto d=doc(data,bytes);
        Derived x{d.at("source"),number(d.at("generation")),number(d.at("epoch")),number(d.at("producer_stream")),d.at("produced"),d.at("ordered")};
        auto it=h.planned.find(x.source);if(it==h.planned.end() || !h.ticket || !h.region || !h.region->permitted(x.source)) fail("UNKNOWN_SELECTED_DISPATCH",3);
        admit_derived(x,it->second.generation,h.epoch,number(d.at("consuming_stream")));
        if(!h.derived.emplace(d.at("derived_id"),x).second) fail("BINDING_IDENTITY_MISMATCH",5);
    });
}
extern "C" int gpu_ra_consume_compute_v1(void* raw,const char* data,U64 bytes) {
    return mutate(raw,[&](Host& h){state(h,{State::Epoch});const auto b=doc(data,bytes);
        if(h.cursor>=h.plan.at("rows").size()) fail("PROFILE_BOUNDARY_MISMATCH",8);
        const auto& row=h.plan.at("rows").at(h.cursor);
        if(row.at("boundary")!=b.at("boundary") || row.at("path")!=b.at("path") ||
           row.at("activity_present")!=b.at("activity_present") || b.contains("duration_ps")) fail("PROFILE_BOUNDARY_MISMATCH",8);
        if(h.region) h.region->compute(b.at("boundary"));else h.pages->compute(b.at("boundary"));++h.cursor;
    });
}
extern "C" int gpu_ra_after_consumer_v1(void* raw,U64 ticket,const char* data,U64 bytes) {
    return mutate(raw,[&](Host& h){state(h,{State::Epoch});auto b=doc(data,bytes);
        if(!ticket || h.ticket!=ticket || !b.at("synchronized").get<bool>() || number(b.at("epoch"))!=h.epoch) fail("MISSING_SERVICE_EVIDENCE",6);
        if(h.region) h.region->complete(ticket);else h.pages->complete(ticket);h.ticket=0;h.context=Json::object();
    });
}
extern "C" int gpu_ra_end_epoch_v1(void* raw,U64 epoch) {
    return mutate(raw,[&](Host& h){state(h,{State::Epoch});if(epoch!=h.epoch || h.ticket) fail("PENDING_REQUESTS_REMAIN",6);
        if(h.region){h.region->end();h.snapshot=h.region->snapshot().dump();}else{h.pages->end();h.snapshot=h.pages->snapshot().dump();}
        h.state=State::Closed;});
}
extern "C" int gpu_ra_finish_v1(void* raw) {
    return mutate(raw,[&](Host& h){state(h,{State::Closed});
        if(h.epoch!=number(h.plan.at("epochs"))) fail("MISSING_SERVICE_EVIDENCE",6);
        auto result=h.region?h.region->finish():h.pages->finish();
#ifdef GPU_RA_HOST_CUDA_BYTES
        if(h.external||h.selected_source) {
            result["data_delivery"]=h.selected_source?h.selected_source->statistics():h.external->statistics();
            if(result.contains("media_statistics")) result["media_statistics"]["data_delivery"]=result["data_delivery"];
        }
#endif
        h.snapshot=result.dump();h.state=State::Finished;});
}
extern "C" int gpu_ra_read_result_v1(void* raw,char* buf,U64 cap,U64* required) {
    auto h=find(raw);if(raw && (!h || h->owner!=std::this_thread::get_id())) return 6;
    if(!required) return 2;
    const auto& snapshot=h?h->snapshot:open_error;*required=snapshot.size()+1;
    if(!buf) return cap?2:0;
    if(cap<*required) return 100;
    std::memcpy(buf,snapshot.c_str(),*required);return 0;
}
extern "C" int gpu_ra_abort_v1(void* raw) {
    return mutate(raw,[&](Host& h){state(h,{State::Created,State::Planned,State::Initialized,State::Epoch,State::Closed});fail("SESSION_ABORTED",6);});
}
extern "C" int gpu_ra_close_v1(void** raw) {
    if(!raw) return 2;if(!*raw) return 0;
    std::lock_guard<std::mutex> lock(registry_mutex);auto it=registry.find(*raw);
    if(it==registry.end() || it->second->owner!=std::this_thread::get_id()) return 6;
    registry.erase(it);*raw=nullptr;return 0;
}
