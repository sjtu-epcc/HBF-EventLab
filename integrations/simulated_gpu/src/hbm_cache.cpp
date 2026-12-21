#include "hbf_eventlab/gpu/hbm_cache.hpp"
#include <algorithm>
#include <deque>
#include <random>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace hbf_eventlab::hbm {
struct Cache::Impl {
    struct Request { U id, address, bytes; };
    struct Way {
        U block=0, order=0, readers=0;
        bool valid=false, reserved=false;
    };
    struct MissEntry {
        U slot;
        std::vector<Request> waiting;
        bool fetched=false;
    };
    struct Batch {
        Transfer next;
        U remaining;
        Done done;
    };
    struct Lookup { U ready; Request request; };
    const Config c;
    const Layout l;
    Ports port;
    Stats stats;
    std::mt19937_64 rng;
    U sequence=0, active=0, outstanding=0, lookups=0;
    // Sparse sets keep simulation memory proportional to touched addresses.
    std::unordered_map<U,std::vector<Way>> sets;
    std::unordered_map<U,MissEntry> pending;
    std::deque<Request> incoming, resolved;
    std::deque<Lookup> pipeline;
    std::deque<U> fetched, fills;
    std::deque<std::shared_ptr<Batch>> hbm, hbf;

    Impl(Config cfg, U required, Ports ports)
        : c(cfg), l(layout(c,required)), port(std::move(ports)), rng(c.seed) {
        if (!c.ratio || !port.issue || !port.reply)
            throw std::invalid_argument("cache requires enabled configuration and both ports");
    }
    U index(U block) const {
        return (c.mapping==Mapping::modulo ? block : block^(block/l.sets))%l.sets;
    }
    U data(U slot) const { return l.ordinary+l.padding+slot*c.line; }
    U tags(U set) const { return data(l.sets*c.ways)+set*(l.metadata/l.sets); }
    Way& way(U slot) { return sets.at(slot/c.ways).at(slot%c.ways); }

    // One callback per complete range. Each HBM transaction is exactly one
    // sector, while the EventLab page controller splits reads into 64B units.
    void send(Operation op, U addr, U size, Done done) {
        auto& q=op==Operation::hbf_read ? hbf : hbm;
        q.push_back(std::make_shared<Batch>(Batch{{op,addr,size},size,std::move(done)}));
    }
    void pump(std::deque<std::shared_ptr<Batch>>& q, U& budget) {
        while (!q.empty()) {
            auto b=q.front();
            auto t=b->next;
            t.bytes=t.op==Operation::hbf_read ? std::min<U>(64,t.bytes) : 32;
            if (budget<t.bytes) { ++stats.bandwidth_stalls; break; }
            if (!port.issue(t,[b,n=t.bytes] {
                    if (b->remaining<n) throw std::logic_error("duplicate memory completion");
                    b->remaining-=n;
                    if (!b->remaining) b->done();
                })) { ++stats.port_stalls; break; }
            switch (t.op) {
                case Operation::tag_read: stats.tag_read_bytes+=t.bytes; break;
                case Operation::tag_write: stats.tag_write_bytes+=t.bytes; break;
                case Operation::fill: stats.fill_bytes+=t.bytes; break;
                case Operation::reread: stats.reread_bytes+=t.bytes; break;
                case Operation::hit: stats.hit_bytes+=t.bytes; break;
                case Operation::hbf_read: stats.hbf_bytes+=t.bytes; break;
            }
            budget-=t.bytes;
            b->next.address+=t.bytes;
            b->next.bytes-=t.bytes;
            if (!b->next.bytes) q.pop_front();
        }
    }
    void reply(Request r, bool hit) {
        --outstanding;
        ++stats.replies;
        stats.last_reply=stats.ticks;
        port.reply(r.id,hit);
    }
    void read_data(U slot, Request r, bool hit) {
        ++way(slot).readers;
        send(hit ? Operation::hit : Operation::reread,data(slot)+r.address%c.line,r.bytes,
             [this,slot,r,hit] { --way(slot).readers; reply(r,hit); });
    }
    void publish(U block) {
        auto& m=pending.at(block);
        auto& w=way(m.slot);
        w.valid=true;
        w.reserved=false;
        w.order=++sequence;
        for (auto r:m.waiting) read_data(m.slot,r,false);
        pending.erase(block);
        --active;
        ++stats.fills;
        stats.last_fill=stats.ticks;
    }
    void start_fill(U block) {
        ++active;
        stats.max_active_fills=std::max(active,stats.max_active_fills);
        auto slot=pending.at(block).slot;
        send(Operation::fill,data(slot),c.line,[this,slot,block] {
            if (c.tag==Tag::sram) publish(block);
            else send(Operation::tag_write,tags(slot/c.ways)+(slot%c.ways/2)*32,32,
                      [this,block] { publish(block); });
        });
    }
    void arrive(U block) {
        auto& m=pending.at(block);
        m.fetched=true;
        if (c.miss==Miss::forward) {
            for (auto r:m.waiting) reply(r,false);
            m.waiting.clear();
        }
        // Completed reads wait in their MSHR until the bounded queue accepts them.
        fetched.push_back(block);
    }
    bool resolve(Request r) {
        const U block=r.address/c.line, set=index(block);
        auto it=pending.find(block);
        if (it!=pending.end()) {
            ++stats.merged;
            if (it->second.fetched && c.miss==Miss::forward) reply(r,false);
            else it->second.waiting.push_back(r);
            return true;
        }
        auto& lines=sets[set];
        if (lines.empty()) lines.resize(c.ways);
        U victim=c.ways, choices=0;
        for (U i=0;i<c.ways;++i) {
            auto& w=lines[i];
            if (w.valid && w.block==block) {
                ++stats.hits;
                if (c.replacement==Replacement::lru) w.order=++sequence;
                read_data(set*c.ways+i,r,true);
                return true;
            }
            if (w.reserved || w.readers) continue;
            if (!w.valid) {
                if (victim==c.ways || lines[victim].valid) victim=i;
            } else if (victim==c.ways || (lines[victim].valid &&
                       c.replacement!=Replacement::random && w.order<lines[victim].order)) {
                victim=i;
            }
            ++choices;
        }
        if (pending.size()>=c.mshrs) { ++stats.mshr_stalls; return false; }
        if (victim==c.ways) { ++stats.way_stalls; return false; }
        if (lines[victim].valid && c.replacement==Replacement::random) {
            U pick=rng()%choices;
            for (U i=0;i<c.ways;++i)
                if (!lines[i].reserved && !lines[i].readers && pick--==0) { victim=i; break; }
        }
        if (lines[victim].valid) ++stats.evictions;
        lines[victim]=Way{block,0,0,false,true};
        pending.emplace(block,MissEntry{set*c.ways+victim,{r},false});
        ++stats.misses;
        send(Operation::hbf_read,block*c.line,c.line,[this,block] { arrive(block); });
        return true;
    }
    void tick() {
        ++stats.ticks;
        for (U i=0;i<c.tags_per_cycle && !incoming.empty();++i) {
            auto r=incoming.front();
            incoming.pop_front();
            ++stats.tag_lookups;
            pipeline.push_back({stats.ticks+c.tag_cycles,r});
        }
        while (!pipeline.empty() && pipeline.front().ready<=stats.ticks) {
            auto r=pipeline.front().request;
            pipeline.pop_front();
            if (c.tag==Tag::sram) resolved.push_back(r);
            else send(Operation::tag_read,tags(index(r.address/c.line)),l.metadata/l.sets,
                      [this,r] { resolved.push_back(r); });
        }
        for (U i=0;i<c.tags_per_cycle && !resolved.empty();++i) {
            if (!resolve(resolved.front())) break;
            resolved.pop_front();
            --lookups;
        }
        while (!fetched.empty() && fills.size()<c.fill_queue) {
            fills.push_back(fetched.front());
            fetched.pop_front();
        }
        if (!fetched.empty()) ++stats.fill_stalls;
        stats.fill_queue_sum+=fills.size();
        stats.max_fill_queue=std::max<U>(stats.max_fill_queue,fills.size());
        while (!fills.empty() && active<c.concurrent_fills) {
            start_fill(fills.front());
            fills.pop_front();
        }
        stats.mshr_sum+=pending.size();
        stats.max_mshr=std::max<U>(stats.max_mshr,pending.size());
        U budget=c.bytes_per_cycle;
        pump(hbm,budget);
        // HBF link throughput is separately governed by EventLab.
        U backend=64*std::min<U>(c.bytes_per_cycle/32,1024);
        pump(hbf,backend);
    }
};
Cache::Cache(Config c,U required,Ports port) : p(new Impl(c,required,std::move(port))) {}
Cache::~Cache()=default;
bool Cache::full() const { return p->lookups>=p->c.request_queue; }
void Cache::read(U id,U addr,U n) {
    if (full()) throw std::logic_error("cache request queue overflow");
    if (addr%32 || !n || n%32 || n>p->c.line-addr%p->c.line)
        throw std::invalid_argument("expected aligned GPU sectors within one cache line");
    p->incoming.push_back({id,addr,n});
    ++p->lookups;
    ++p->outstanding;
    ++p->stats.accesses;
    p->stats.demand_bytes+=n;
}
void Cache::tick() { p->tick(); }
bool Cache::busy() const { return p->outstanding || !p->pending.empty(); }
void Cache::clear() {
    if (busy()) throw std::logic_error("cannot invalidate outstanding cache requests");
    p->sets.clear();
    ++p->stats.clears;
}
void Cache::kernel_boundary() { if (p->c.clear_each_kernel) clear(); }
const Stats& Cache::stats() const { return p->stats; }
void Cache::hint(U,U,bool) { throw std::logic_error("software placement is unsupported"); }
void Cache::write(U,U,Done) { throw std::logic_error("read-only HBF cache"); }
}
