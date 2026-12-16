#include "activity.hpp"
#include "hbflab/platform.hpp"
#include <cupti.h>
#include <cupti_version.h>
extern "C" {
#include <hash/sha256/sha256.h>
}
#include <algorithm>
#include <array>
#include <atomic>
#include <fstream>
#include <limits>
#include <mutex>
#include <unordered_set>
#include <cstdio>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace gpu_ra::profiling {
namespace {
using U64=std::uint64_t;
[[noreturn]] void error(const char* message) {throw ActivityError(message);}
void ok(CUptiResult rc) { if(rc!=CUPTI_SUCCESS) throw ActivityError("CUPTI_CALL_FAILED_"+std::to_string(static_cast<int>(rc))); }
struct Library {
#ifdef _WIN32
    HMODULE handle;
    explicit Library(const std::filesystem::path& path):handle(LoadLibraryW(path.c_str())) {if(!handle) error("CUPTI_LIBRARY_UNAVAILABLE");}
    ~Library(){if(handle) FreeLibrary(handle);}
    void* symbol(const char* name) {return reinterpret_cast<void*>(GetProcAddress(handle,name));}
#else
    void* handle;
    // The CUDA driver can retain a CUPTI trampoline until the last framework CUDA allocation is freed.
    // End collection and unsubscribe normally, keeping only the verified code mapping for process teardown.
    explicit Library(const std::filesystem::path& path):handle(dlopen(path.c_str(),RTLD_NOW|RTLD_LOCAL|RTLD_NODELETE)) {if(!handle) error("CUPTI_LIBRARY_UNAVAILABLE");}
    ~Library(){if(handle) dlclose(handle);}
    void* symbol(const char* name) {return dlsym(handle,name);}
#endif
    template<class T>T get(const char* name) {auto address=symbol(name);if(!address) error("CUPTI_API_MISMATCH");return reinterpret_cast<T>(address);}
};
std::string digest(const std::filesystem::path& p) {
    std::ifstream f(p,std::ios::binary);if(!f) error("CUPTI_LIBRARY_UNAVAILABLE");
    sha256_t s{};sha256_init(&s);std::array<unsigned char,65536> buf;
    while(f) {f.read(reinterpret_cast<char*>(buf.data()),buf.size());if(f.gcount()) sha256_update(&s,buf.data(),f.gcount());}
    if(!f.eof() || f.bad()) error("CUPTI_LIBRARY_UNAVAILABLE");
    unsigned char out[32];sha256_final(&s,out);std::string h;constexpr char digits[]="0123456789abcdef";
    for(unsigned char c:out) {h+=digits[c/16];h+=digits[c%16];}return h;
}
#if CUPTI_API_VERSION >= 130200 && CUPTI_API_VERSION < 130300
using KernelRecord=CUpti_ActivityKernel11;
#elif CUPTI_API_VERSION >= 130000 && CUPTI_API_VERSION < 130100
using KernelRecord=CUpti_ActivityKernel10;
#else
#error A supported CUPTI activity record decoder is required for this API
#endif
constexpr CUpti_ActivityKind kinds[]={CUPTI_ACTIVITY_KIND_CONCURRENT_KERNEL,CUPTI_ACTIVITY_KIND_MEMCPY,CUPTI_ACTIVITY_KIND_MEMSET,
                                    CUPTI_ACTIVITY_KIND_DRIVER,CUPTI_ACTIVITY_KIND_RUNTIME};
const std::filesystem::path& verified(const std::filesystem::path& p,const std::string& expected) {
    if(!p.is_absolute() || digest(p)!=expected) error("CUPTI_LIBRARY_IDENTITY_MISMATCH");
    return p;
}
}
unsigned header_api() {return CUPTI_API_VERSION;}
U64 union_ps(std::vector<Span> spans) {
    std::sort(spans.begin(),spans.end());
    U64 ns=0,last=0;
    for(auto [lo,hi]:spans) {
        if(hi<=lo) error("PROFILE_INVALID_INTERVAL");
        if(hi>last) {const auto delta=hi-std::max(lo,last);if(delta>UINT64_MAX-ns) error("PROFILE_INVALID_INTERVAL");ns+=delta;last=hi;}
    }
    if(ns>UINT64_MAX/1000) error("PROFILE_INVALID_INTERVAL");return ns*1000;
}
void validate_records(U64 dropped,std::uint32_t device,std::uint32_t context,std::uint32_t actual_dev,std::uint32_t actual_context) {
    if(dropped) error("PROFILE_ACTIVITY_DROPPED");
    if(device!=actual_dev || context!=actual_context) error("PROFILE_ACTIVITY_CONTEXT_MISMATCH");
}
struct Collector::Impl {
    static std::atomic<Impl*> current;
    Library lib;
    decltype(&cuptiActivityGetNextRecord) next;
    decltype(&cuptiActivityGetNumDroppedRecords) dropped;
    decltype(&cuptiActivityFlushAll) flush;
    decltype(&cuptiActivityDisable) disable;
    decltype(&cuptiGetTimestamp) timestamp;
    decltype(&cuptiUnsubscribe) unsubscribe;
    CUpti_SubscriberHandle subscriber=nullptr;
    std::mutex mutex;
    std::vector<Span> spans;
    std::vector<ActivityDetail> detail;
    bool keep_detail=false;
    std::string failure;
    U64 begin_timestamp=0;
    std::array<U64,3> counts{};
    std::vector<std::string> paths;
    std::unordered_set<std::uint32_t> entered;
    std::uint32_t device,context=0;
    unsigned enabled=0;
    bool listening=false;
    Impl(const std::filesystem::path& path,const std::string& expected,unsigned api,std::uint32_t dev,void* ctx):lib(verified(path,expected)),
        next(lib.get<decltype(next)>("cuptiActivityGetNextRecord")),dropped(lib.get<decltype(dropped)>("cuptiActivityGetNumDroppedRecords")),
        flush(lib.get<decltype(flush)>("cuptiActivityFlushAll")),disable(lib.get<decltype(disable)>("cuptiActivityDisable")),
        timestamp(lib.get<decltype(timestamp)>("cuptiGetTimestamp")),unsubscribe(lib.get<decltype(unsubscribe)>("cuptiUnsubscribe")),device(dev) {
        auto version=lib.get<decltype(&cuptiGetVersion)>("cuptiGetVersion");
#ifdef _WIN32
        std::vector<wchar_t> loaded(32768);
        DWORD length=GetModuleFileNameW(lib.handle,loaded.data(),static_cast<DWORD>(loaded.size()));
        if(!length || length>=loaded.size() || !std::filesystem::equivalent(path,std::wstring(loaded.data(),length)))
            error("CUPTI_LIBRARY_IDENTITY_MISMATCH");
#else
        Dl_info loaded{};if(!dladdr(reinterpret_cast<void*>(version),&loaded) ||
            !std::filesystem::equivalent(path,loaded.dli_fname)) error("CUPTI_LIBRARY_IDENTITY_MISMATCH");
#endif
        std::uint32_t runtime=0;ok(version(&runtime));
        if(api!=CUPTI_API_VERSION || runtime!=api) error("CUPTI_API_MISMATCH");
        ok(lib.get<decltype(&cuptiGetContextId)>("cuptiGetContextId")(static_cast<CUcontext>(ctx),&context));
        Impl* empty=nullptr;if(!current.compare_exchange_strong(empty,this)) error("PROFILE_WINDOW_OVERLAP");
        try {
            auto subscribe=lib.get<decltype(&cuptiSubscribe)>("cuptiSubscribe");
            if(subscribe(&subscriber,on_api,this)!=CUPTI_SUCCESS) error("CUPTI_SUBSCRIBER_UNAVAILABLE");
            auto enable_domain=lib.get<decltype(&cuptiEnableDomain)>("cuptiEnableDomain");
            ok(enable_domain(1,subscriber,CUPTI_CB_DOMAIN_DRIVER_API));ok(enable_domain(1,subscriber,CUPTI_CB_DOMAIN_RUNTIME_API));
            ok(lib.get<decltype(&cuptiActivityRegisterCallbacks)>("cuptiActivityRegisterCallbacks")(allocate,complete));
            auto enable=lib.get<decltype(&cuptiActivityEnable)>("cuptiActivityEnable");
            for(auto k:kinds) {ok(enable(k));++enabled;}
            ok(flush(0));
        } catch(...) {release();throw;}
    }
    void release() {
        while(enabled) disable(kinds[--enabled]);
        flush(0);if(subscriber){unsubscribe(subscriber);subscriber=nullptr;}current.store(nullptr);
    }
    static void CUPTIAPI on_api(void* opaque,CUpti_CallbackDomain domain,CUpti_CallbackId,const void* raw) noexcept {
        if(domain!=CUPTI_CB_DOMAIN_DRIVER_API && domain!=CUPTI_CB_DOMAIN_RUNTIME_API) return;
        const auto* api=static_cast<const CUpti_CallbackData*>(raw);
        if(!api || api->callbackSite!=CUPTI_API_ENTER) return;
        auto& s=*static_cast<Impl*>(opaque);
        std::lock_guard<std::mutex> lock(s.mutex);
        if(s.listening) {try{s.entered.insert(api->correlationId);}catch(...){s.failure="PROFILE_ACTIVITY_DROPPED";}}
    }
    ~Impl() {release();}
    static void CUPTIAPI allocate(std::uint8_t** buffer,size_t* size,size_t* maximum) {
        *size=4*1024*1024;*maximum=0;*buffer=static_cast<std::uint8_t*>(hbflab::platform::aligned_allocate(*size,8));
        if(!*buffer) { *size=0;if(auto* s=current.load()) {std::lock_guard<std::mutex> lock(s->mutex);s->failure="PROFILE_ACTIVITY_DROPPED";} }
    }
    template<class Record>void collect(const CUpti_Activity* raw) {
        const auto* rec=reinterpret_cast<const Record*>(raw);
        validate_records(0,device,context,rec->deviceId,rec->contextId);
        // The synchronous CUDA API entry identifies the launching window, including across host threads.
        // Independent CPU and GPU timestamp markers are not a launch identity.
        if(!rec->start || rec->end<=rec->start || !entered.count(rec->correlationId)) {
            std::fprintf(stderr,"CUPTI interval rejected kind=%u correlation=%u begin_ns=%llu start_ns=%llu end_ns=%llu\n",
                static_cast<unsigned>(raw->kind),rec->correlationId,static_cast<unsigned long long>(begin_timestamp),
                static_cast<unsigned long long>(rec->start),static_cast<unsigned long long>(rec->end));
            error(!entered.count(rec->correlationId)?"PROFILE_ACTIVITY_WINDOW_MISMATCH":"PROFILE_INVALID_INTERVAL");
        }
        spans.emplace_back(U64(rec->start),U64(rec->end));
        if(keep_detail) {
            if(detail.size()>=100000) error("PROFILE_ACTIVITY_AUDIT_LIMIT");
            ActivityDetail d{rec->correlationId,rec->deviceId,rec->contextId,rec->streamId,
                             U64(rec->start),U64(rec->end),raw->kind==kinds[0]?"kernel":raw->kind==kinds[1]?"memcpy":"memset",{}};
            if(raw->kind==kinds[0]) {
                auto k=reinterpret_cast<const KernelRecord*>(raw);
                d.name=k->name?k->name:"";
                d.grid[0]=k->gridX;d.grid[1]=k->gridY;d.grid[2]=k->gridZ;
                d.block[0]=k->blockX;d.block[1]=k->blockY;d.block[2]=k->blockZ;
            }
            detail.push_back(std::move(d));
        }
    }
    static void CUPTIAPI complete(CUcontext ctx,std::uint32_t stream,std::uint8_t* buffer,size_t,size_t valid) noexcept {
        auto* s=current.load();
        if(s) {
            std::lock_guard<std::mutex> lock(s->mutex);
            try {
                CUpti_Activity* r=nullptr;CUptiResult rc;
                while((rc=s->next(buffer,valid,&r))==CUPTI_SUCCESS) {
                    if(!s->listening) continue;
                    if(r->kind==kinds[0]) {
                        s->collect<KernelRecord>(r);++s->counts[0];
                        const char* name=reinterpret_cast<const KernelRecord*>(r)->name;
                        s->paths.push_back(std::string("kernel/")+(name?name:""));
                    } else if(r->kind==kinds[1]) {
                        s->collect<CUpti_ActivityMemcpy6>(r);++s->counts[1];
                        s->paths.push_back("memcpy/"+std::to_string(reinterpret_cast<const CUpti_ActivityMemcpy6*>(r)->copyKind));
                    } else if(r->kind==kinds[2]) {
                        s->collect<CUpti_ActivityMemset4>(r);++s->counts[2];s->paths.push_back("memset");
                    }
                }
                if(rc!=CUPTI_ERROR_MAX_LIMIT_REACHED) error("CUPTI_RECORD_DECODE_FAILED");
                size_t n=0;ok(s->dropped(ctx,stream,&n));validate_records(n,s->device,s->context,s->device,s->context);
            } catch(const std::exception& e) {s->failure=e.what();}
        }
        hbflab::platform::aligned_release(buffer);
    }
};
std::atomic<Collector::Impl*> Collector::Impl::current{nullptr};
Collector::Collector(const std::filesystem::path& p,const std::string& sha,unsigned api,std::uint32_t dev,void* ctx):
    impl_(std::make_unique<Impl>(p,sha,api,dev,ctx)) {}
Collector::~Collector()=default;
std::uint32_t Collector::context_id() const {return impl_->context;}
void Collector::flush_idle() {
    auto& s=*impl_;
    {std::lock_guard<std::mutex> guard(s.mutex);if(s.listening) error("PROFILE_WINDOW_OVERLAP");}
    // Account for records generated between two framework windows while the listener is closed.
    ok(s.flush(0));
    std::lock_guard<std::mutex> guard(s.mutex);if(s.listening) error("PROFILE_WINDOW_OVERLAP");
    if(!s.failure.empty()) throw ActivityError(s.failure);
}
void Collector::begin() {
    flush_idle();auto& s=*impl_;std::lock_guard<std::mutex> guard(s.mutex);
    s.spans.clear();s.paths.clear();s.detail.clear();s.entered.clear();s.counts={};ok(s.timestamp(&s.begin_timestamp));s.listening=true;
}
void Collector::enable_details(bool enabled) {
    auto& s=*impl_;std::lock_guard<std::mutex> guard(s.mutex);
    if(s.listening) error("PROFILE_WINDOW_OVERLAP");
    s.keep_detail=enabled;
}
std::vector<ActivityDetail> Collector::details() const {
    auto& s=*impl_;std::lock_guard<std::mutex> guard(s.mutex);
    if(s.listening) error("PROFILE_WINDOW_OVERLAP");
    return s.detail;
}
ActivityWindow Collector::end_after_framework_sync() {
    auto& s=*impl_;ok(s.flush(0));
    std::lock_guard<std::mutex> guard(s.mutex);if(!s.listening) error("PROFILE_WINDOW_OVERLAP");s.listening=false;
    if(!s.failure.empty()) throw ActivityError(s.failure);
    std::sort(s.paths.begin(),s.paths.end());sha256_t state{};sha256_init(&state);
    for(const auto& name:s.paths) sha256_update(&state,reinterpret_cast<const unsigned char*>(name.c_str()),name.size()+1);
    unsigned char digest[32];sha256_final(&state,digest);std::string path;constexpr char hex[]="0123456789abcdef";
    for(auto b:digest){path+=hex[b/16];path+=hex[b%16];}
    return {s.spans.size(),union_ps(s.spans),0,s.counts[0],s.counts[1],s.counts[2],path};
}
}
