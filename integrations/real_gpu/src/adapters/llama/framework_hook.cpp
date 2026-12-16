#include "gpu_ra_hook.h"
#include <atomic>
#include <mutex>
#include <shared_mutex>
namespace {
std::shared_mutex binding_lock;
std::atomic<gpu_ra_dispatch_fn> handler{nullptr};
void* context=nullptr;
}
// One model/session owns the binding. The adapter synchronizes before detach.
extern "C" int gpu_ra_bind_dispatch(gpu_ra_dispatch_fn fn,void* user) {
    std::unique_lock<std::shared_mutex> lock(binding_lock);
    if(fn && handler.load(std::memory_order_acquire)) return 1;
    if(!fn) { handler.store(nullptr,std::memory_order_release); context=nullptr; return 0; }
    context=user;
    handler.store(fn,std::memory_order_release);
    return 0;
}
extern "C" int gpu_ra_emit_dispatch(const gpu_ra_dispatch* e) {
    if(!handler.load(std::memory_order_acquire)) return 0;
    std::shared_lock<std::shared_mutex> lock(binding_lock);
    auto fn=handler.load(std::memory_order_acquire);
    return fn ? fn(context,e) : 0;
}
