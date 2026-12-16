#include "gpu_ra/platform_c.h"
#include "../common/configured_read_write.hpp"
#include <thread>
#include <cstring>
namespace {
using namespace gpu_ra::rw;
struct Owner{
    const std::thread::id thread=std::this_thread::get_id();
    ConfiguredReadWrite session;
    std::map<U64,U64> outputs;
    explicit Owner(const nlohmann::json& cfg):
        session(gpu_ra::read_media_settings(cfg.at("media")),cfg.value("pages",U64(512)),
                cfg.value("merge",true),cfg.value("reuse",true)){}
};
Owner& get(gpu_ra_region_v2 p){
    auto x=static_cast<Owner*>(p);
    if(!x||x->thread!=std::this_thread::get_id())throw std::logic_error("wrong owner");
    return *x;
}
}
int gpu_ra_open_v2(const char* settings,gpu_ra_region_v2* p)try{
    if(!settings||!p||*p)return -1;
    auto cfg=nlohmann::json::parse(settings);
    if(cfg.at("contract")!="versioned_region_v2")return -1;
    *p=new Owner(cfg);return 0;
}catch(...){return -1;}
int gpu_ra_add_v2(gpu_ra_region_v2 p,U64 id,U64 base,U64 bytes)try{
    get(p).session.add(id,base,bytes);return 0;
}catch(...){return -1;}
int gpu_ra_state_v2(gpu_ra_region_v2 p,U64 id,U64* v,U64* now)try{
    if(!now||!v)return -1;
    auto& s=get(p).session;*v=s.version(id);*now=s.now();return 0;
}catch(...){return -1;}
int gpu_ra_submit_v2(gpu_ra_region_v2 p,U64 id,U64 off,U64 n,U64 expected,U64 at,const void* data,U64* ticket)try{
    if(!ticket||!n)return -1;
    auto& owner=get(p);
    Bytes b;
    if(data){b.resize(n);std::memcpy(b.data(),data,n);}
    std::map<U64,U64> node{{0,data?0:n}};
    auto entry=node.extract(0);
    auto t=owner.session.enqueue(id,off,n,expected,at,std::move(b));
    entry.key()=t;owner.outputs.insert(std::move(entry));*ticket=t;return 0;
}catch(...){return -1;}
int gpu_ra_progress_v2(gpu_ra_region_v2 p)try{
    return get(p).session.progress()?0:1;
}catch(...){return -1;}
int gpu_ra_cancel_v2(gpu_ra_region_v2 p,U64 ticket)try{
    get(p).session.cancel(ticket);return 0;
}catch(...){return -1;}
int gpu_ra_collect_v2(gpu_ra_region_v2 p,U64 id,void* data,U64 n,U64* at)try{
    auto& owner=get(p);auto& s=owner.session;
    if(!at||n!=owner.outputs.at(id)||(n&&!data))return -1;
    if(!s.ready(id))return 1;
    auto result=s.take(id);owner.outputs.erase(id);*at=result.tick;
    if(!result.success)return 2;
    if(result.bytes.size()!=n)return -1;
    if(n)std::memcpy(data,result.bytes.data(),n);
    return 0;
}catch(...){return -1;}
int gpu_ra_counters_v2(gpu_ra_region_v2 p,U64 out[8])try{
    if(!out)return -1;
    auto& owner=get(p);auto c=owner.session.media().counters();
    U64 v[]={c.programmed,c.erased,c.nand,c.cache,c.failed,c.missing,c.delivered,owner.outputs.size()};
    std::memcpy(out,v,sizeof(v));return 0;
}catch(...){return -1;}
int gpu_ra_close_v2(gpu_ra_region_v2* p)try{
    if(!p)return -1;
    auto& owner=get(*p);owner.session.close();delete &owner;*p=nullptr;return 0;
}catch(...){return -1;}
