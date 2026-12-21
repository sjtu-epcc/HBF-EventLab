#include "hbf_eventlab/gpu/hbm_cache.hpp"
#include <iostream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <vector>
using namespace hbf_eventlab::hbm;
#define CHECK(x) do { if (!(x)) throw std::runtime_error("check failed: " #x); } while (false)
template<class F> void rejects(F f) {
    try { f(); } catch (const std::logic_error&) { return; }
    throw std::runtime_error("expected rejection");
}
Config small() {
    Config c;
    c.total_bytes=512;
    c.ratio=Config::scale/2;
    c.line=128;
    c.ways=2;
    return c;
}
struct Rig {
    Layout l;
    U now=0, issued=0;
    bool blocked=false;
    std::multimap<U,Done> events;
    std::map<U,bool> replies;
    Cache cache;
    explicit Rig(Config c) : l(layout(c,0)),cache(c,0,{
        [this,c](Transfer t, Done done) {
            if (blocked) return false;
            U delay=3;
            if (t.op==Operation::hbf_read) {
                CHECK(t.bytes==64 && t.address%64==0);
                delay=5;
            } else {
                CHECK(t.address>=l.ordinary+l.padding && t.address+32<=c.total_bytes);
                CHECK(t.bytes==32 && t.address%32==0);
                CHECK((t.address>=l.ordinary+l.padding+l.data)==
                      (t.op==Operation::tag_read || t.op==Operation::tag_write));
                if (t.op==Operation::fill) delay=9-(t.address/32)%4;
            }
            events.emplace(now+delay,std::move(done));
            return true;
        },
        [this](U id,bool hit) { CHECK(id>0 && id<=issued && replies.emplace(id,hit).second); }
    }) {}
    void tick() {
        CHECK(++now<100000);
        while (!events.empty() && events.begin()->first<=now) {
            auto event=events.extract(events.begin());
            event.mapped()();
        }
        cache.tick();
    }
    void drain() {
        while (cache.busy()) tick();
        CHECK(events.empty() && issued==replies.size());
        auto s=cache.stats();
        CHECK(s.accesses==s.hits+s.misses+s.merged && s.misses==s.fills);
    }
    void send(U addr) { cache.read(++issued,addr,32); }
    bool run(U addr) { send(addr); drain(); return replies.at(issued); }
};
void configuration() {
    std::istringstream in("hbm_cache_ratio=0.25\ntotal_bytes=4096\nline=128\nways=2\ntag=hbm\n");
    auto c=read_config(in);
    auto l=layout(c,3072);
    CHECK(l.region==1024 && l.data==768 && l.metadata==96 && l.padding==160);
    rejects([&]{layout(c,3073);});
    c.ratio=Config::scale;
    CHECK(layout(c,0).ordinary==0);
    rejects([&]{layout(c,1);});
    c.ratio=0;
    CHECK(layout(c,4096).sets==0);
    for (auto row:{"line=129","ways=0","hbm_cache_ratio=1.1","hbm_cache_ratio=-1",
                   "hbm_cache_ratio=0.000000001","tag=bad","mshrs=0","mapping=unknown",
                   "bytes_per_cycle=16","miss=forward\nmiss=reread","a=1"}) {
        rejects([&]{std::istringstream text(row); read_config(text);});
    }
}
void replacement() {
    for (auto policy:{Replacement::lru,Replacement::fifo,Replacement::random}) {
        auto c=small();
        c.replacement=policy;
        Rig r(c), repeat(c);
        for (auto a:{0,128,32,256,64,128,384,128,0}) {
            CHECK(r.run(a)==repeat.run(a));
        }
        CHECK(!r.replies.at(1) && !r.replies.at(2) && r.replies.at(3) && !r.replies.at(4));
        if (policy==Replacement::lru) CHECK(r.replies.at(5) && !r.replies.at(6));
        if (policy==Replacement::fifo) CHECK(!r.replies.at(5) && !r.replies.at(6));
        CHECK(r.cache.stats().evictions==r.cache.stats().fills-2);
    }
    auto c=small(); c.ways=1;
    Rig direct(c);
    CHECK(!direct.run(0) && !direct.run(256) && !direct.run(0));
    c.mapping=Mapping::xor_fold;
    Rig folded(c);
    CHECK(!folded.run(0) && !folded.run(256) && folded.run(0));
}
void lifecycle() {
    for (auto miss:{Miss::forward,Miss::reread}) {
        auto c=small(); c.miss=miss;
        Rig r(c);
        r.send(0); r.send(32);
        rejects([&]{r.cache.clear();});
        while (!r.cache.stats().fill_bytes) r.tick();
        CHECK(r.replies.size()==(miss==Miss::forward ? 2u : 0u));
        CHECK(r.cache.busy() && !r.cache.stats().fills);
        r.send(64);
        r.drain();
        r.cache.kernel_boundary();
        CHECK(r.run(96));
        auto s=r.cache.stats();
        CHECK(s.hbf_bytes==128 && s.fill_bytes==128 && s.hit_bytes==32);
        CHECK(s.misses==1 && s.merged==2 && s.hits==1 && s.evictions==0);
        CHECK(s.reread_bytes==(miss==Miss::forward ? 0u : 96u));
        r.cache.clear();
        CHECK(!r.run(0));
    }
    auto c=small(); c.clear_each_kernel=true;
    Rig r(c);
    CHECK(!r.run(0)); r.cache.kernel_boundary(); CHECK(!r.run(0));
    rejects([&]{r.cache.write(0,32,[]{});});
    rejects([&]{r.cache.read(1,96,64);});
}
void pressure() {
    auto c=small();
    c.request_queue=2; c.mshrs=1; c.bytes_per_cycle=32;
    Rig r(c);
    r.blocked=true;
    r.send(0); r.send(128);
    CHECK(r.cache.full());
    rejects([&]{r.cache.read(3,32,32);});
    for (int i=0;i<8;i++) r.tick();
    r.blocked=false;
    r.drain();
    auto s=r.cache.stats();
    CHECK(s.mshr_stalls && s.port_stalls && s.bandwidth_stalls && s.max_mshr==1);
    c.mshrs=8; c.ways=1;
    Rig conflict(c);
    conflict.send(0); conflict.send(256); conflict.drain();
    CHECK(conflict.cache.stats().way_stalls);
    c.total_bytes=4096; c.bytes_per_cycle=1024; c.request_queue=8;
    c.fill_queue=1; c.concurrent_fills=1;
    Rig q(c);
    for (int i=0;i<8;++i) q.send(128*i);
    q.drain();
    s=q.cache.stats();
    CHECK(s.fill_stalls && s.max_fill_queue==1 && s.max_active_fills==1 && s.fills==8);
}
void granularities() {
    for (U line=128;line<=65536;line*=2) {
        auto c=small(); c.total_bytes=8*line; c.line=line;
        c.tag=Tag::hbm;
        Rig r(c);
        CHECK(!r.run(0) && r.run(line-32));
        auto s=r.cache.stats();
        CHECK(s.tag_read_bytes==64 && s.tag_write_bytes==32);
        CHECK(s.fill_bytes==line && s.hbf_bytes==line);
    }
}
void bandwidth() {
    auto c=small();
    c.total_bytes=4096;
    c.ways=1;
    c.fill_queue=8;
    c.concurrent_fills=4;
    c.tags_per_cycle=2;
    c.tag_cycles=4;
    Rig limited(c);
    for (U i=0;i<8;++i) limited.send(128*i);
    for (U i=1;i<=4;++i) {
        limited.tick();
        CHECK(limited.cache.stats().tag_lookups==2*i);
        CHECK(limited.cache.stats().misses==0);
    }
    limited.tick();
    CHECK(limited.cache.stats().misses==2);
    limited.drain();
    CHECK(limited.cache.stats().max_active_fills==4);
    c.tags_per_cycle=8;
    c.tag_cycles=0;
    c.bytes_per_cycle=64;
    Rig narrow(c);
    for (U i=0;i<8;++i) narrow.send(128*i);
    narrow.tick();
    CHECK(narrow.cache.stats().tag_lookups==8 && narrow.cache.stats().misses==8);
    CHECK(narrow.cache.stats().hbf_bytes==128 && narrow.cache.stats().bandwidth_stalls==1);
    narrow.drain();
    for (U i=0;i<8;++i) narrow.send(128*i);
    narrow.tick();
    CHECK(narrow.cache.stats().hit_bytes==64);
    narrow.drain();
    CHECK(narrow.cache.stats().hits==8 && narrow.cache.stats().hit_bytes==256);
}
void seeded_policy() {
    Config c=small();
    c.replacement=Replacement::random;
    Rig first(c);
    c.seed=42;
    Rig other(c);
    bool different=false;
    for (U i=0;i<64;++i) {
        const auto addr=128*(i%3);
        if (first.run(addr)!=other.run(addr)) different=true;
    }
    CHECK(different);
}
int main() {
    bandwidth(); seeded_policy();
    configuration(); replacement(); lifecycle(); pressure(); granularities();
    std::cout<<"HBM cache controller checks passed\n";
}
