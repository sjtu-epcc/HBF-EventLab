#include "gpu_ra/activity_c.h"
#include "activity.hpp"
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
using namespace gpu_ra::profiling;
namespace {
using U=uint64_t;
struct Activity {
    Collector collector;
    std::thread::id owner=std::this_thread::get_id();
    std::string segment,error;
    Activity(const std::filesystem::path& p,const std::string& sha,uint32_t api,uint32_t dev,U ctx):
        collector(p,sha,api,dev,reinterpret_cast<void*>(static_cast<uintptr_t>(ctx))) {}
};
std::mutex gate;std::map<void*,std::shared_ptr<Activity>> sessions;thread_local std::string last;
std::shared_ptr<Activity> find(void* h){std::lock_guard<std::mutex> lock(gate);auto i=sessions.find(h);return i==sessions.end()?nullptr:i->second;}
std::string copy(const char* p,U n){if(!p || !n || std::memchr(p,0,n)) throw ActivityError("NONCANONICAL_OR_INVALID_FIELD");return {p,static_cast<size_t>(n)};}
template<class F> int with(void* h,F f){
    auto s=find(h);if(!s || s->owner!=std::this_thread::get_id()) return 6;
    if(!s->error.empty()) return 6;
    try{f(*s);return 0;}catch(const std::exception& e){s->error=e.what();return 6;}catch(...){s->error="CUPTI_CALL_FAILED";return 6;}
}
}
extern "C" int gpu_ra_activity_open_v1(const char* path,U pn,const char* sha,U sn,uint32_t api,uint32_t dev,U ctx,void** out){
    if(!out) return 2;*out=nullptr;
    try {
        const auto p=std::filesystem::u8path(copy(path,pn));if(!ctx || !p.is_absolute()) throw ActivityError("CUPTI_LIBRARY_IDENTITY_MISMATCH");
        auto s=std::make_shared<Activity>(p,copy(sha,sn),api,dev,ctx);std::lock_guard<std::mutex> lock(gate);sessions.emplace(s.get(),s);*out=s.get();return 0;
    }catch(const std::exception& e){last=e.what();return 4;}catch(...){last="CUPTI_LIBRARY_UNAVAILABLE";return 4;}
}
extern "C" int gpu_ra_activity_flush_idle_v1(void* h){return with(h,[](auto& a){a.collector.flush_idle();});}
extern "C" int gpu_ra_activity_begin_v1(void* h,const char* p,U n){return with(h,[&](auto& a){
    if(!a.segment.empty()) throw ActivityError("PROFILE_WINDOW_OVERLAP");auto name=copy(p,n);a.collector.begin();a.segment=std::move(name);
});}
extern "C" int gpu_ra_activity_end_v1(void* h,const char* p,U n,gpu_ra_window_v1* out){return with(h,[&](auto& a){
    if(!out || out->abi_version!=1 || out->struct_size<sizeof(*out) || a.segment!=copy(p,n)) throw ActivityError("PROFILE_BOUNDARY_MISMATCH");
    const auto w=a.collector.end_after_framework_sync();a.segment.clear();
    out->kernel_count=w.kernels;out->memcpy_count=w.copies;out->memset_count=w.sets;out->union_duration_ps=w.union_ps;
    out->dropped=w.dropped;out->invalid=0;out->foreign_device=0;std::memcpy(out->path_sha256,w.path_sha256.c_str(),65);
});}
extern "C" int gpu_ra_activity_error_v1(void* h,char* p,U n,U* need){
    auto a=find(h);if(h && (!a || a->owner!=std::this_thread::get_id())) return 6;if(!need) return 2;
    const auto& e=a?a->error:last;*need=e.size()+1;if(!p) return n?2:0;if(n<*need) return 100;std::memcpy(p,e.c_str(),*need);return 0;
}
extern "C" int gpu_ra_activity_close_v1(void** h){
    if(!h) return 2;if(!*h) return 0;auto a=find(*h);if(!a || a->owner!=std::this_thread::get_id()) return 6;
    std::lock_guard<std::mutex> lock(gate);sessions.erase(*h);*h=nullptr;return 0;
}
