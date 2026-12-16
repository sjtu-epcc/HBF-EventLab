#include "mutable_session.hpp"
#ifdef GPU_RA_COMPARE_EVENTS
#include "event_capture.hpp"
#endif
#ifdef GPU_RA_DA_AUDIT
#include "scope_probe.hpp"
#endif
#include <algorithm>
#include <cstring>
#include <utility>

namespace gpu_ra::rw {
using namespace hbf_eventlab;
using namespace hbf_eventlab::data;
namespace {
struct Ext {
    StoreExtent data;
    bool ready=false;
};
using Ref=std::shared_ptr<Ext>;
using Input=std::tuple<ChannelId,U64,U64>; // local DLU plus immutable content
struct Page {
    StoreWorkingPage bytes{};
    std::bitset<64> supplied,accepted;
    Ref pending,nand;
    U64 generation=0,operation=0,epoch=0;
    PhysicalNandAddress physical{};
    bool assembling=false, published=false, copying=false;
};
struct Slot {
    Ref backing,source;
    PhysicalNandAddress physical{};
    U64 generation=0,epoch=0;
};
struct Ticket {
    Result result;
    Ref pin,spare,fill_source;
    U64 offset=0;
    bool write=false,consumed=false;
    std::vector<Input> writes;
};
struct Work { U64 work,id; };
struct Attempt {
    U64 number;
    HostCommand command;
    U64 content=0,id=0;
    bool replay=false;
};
bool samepage(PhysicalNandAddress a,PhysicalNandAddress b) {
    return block_of(a)==block_of(b) && a.page==b.page;
}
template<class V,class F> auto lookup(V& v,F f) {
    auto i=std::find_if(v.begin(),v.end(),f);
    return i==v.end()?nullptr:&*i;
}
}
struct MutableSession::State final: IStatisticsSink {
    EventQueue events;
    std::unique_ptr<ByteStore> store;
    // Keep the final reference outside the observer. Destroying a RAM extent
    // can lock its accounting ledger and append an audit record.
    std::vector<Ref> owners;
    void reclaim() noexcept {
        owners.erase(std::remove_if(owners.begin(),owners.end(),
            [](const Ref& p){return p.use_count()==1;}),owners.end());
    }
    std::map<Input,Page> pages;
    std::map<U64,Ticket> tickets;
    std::vector<Slot> slots;
    std::vector<Work> works;
    std::vector<Attempt> attempts;
    Counters stats;
    const char* error=nullptr;
    std::size_t limit;
    unsigned dies,banks,perbank;
    bool dirty=false,defer=false,closed=false,observe_sources;
    U64 last_id=0,last_selection=0;
    StoreFault fault=StoreFault::None,program_fault=StoreFault::None;
    ConfiguredGpuBackend backend;
    State(const MediaSettings& m,std::size_t bound,bool observe):
        limit(bound),observe_sources(observe),backend(resolved_media(m),events,parse_gpu_remap(m.remap)) {
        if(!bound||bound>65536||(!observe&&m.data_mode!="timing_only"))
            throw std::invalid_argument("invalid DA admission or observer configuration");
        const auto& cfg=backend.configuration.values();
        const auto& g=cfg.device.geometry;
        dies=g.dies_per_channel;banks=g.banks_per_die;perbank=cfg.execution.bank_cache_pages_per_bank;
        stats.cache_slots=checked_mul(checked_mul(g.host_channels,dies),checked_mul(banks,perbank));
        slots.resize(stats.cache_slots);
        works.reserve(bound);attempts.reserve(bound*2+g.host_channels*256);
        if(m.data_mode!="timing_only") {
            StoreConfig plan;
            plan.region_pages={1,bound,bound,slots.size()+bound*2,1};
            plan.jobs=plan.buffers=4;
            store=open_byte_store(m.data_mode=="ram_store"?"host-ram":"physical-ssd","Host",m.store_path,plan,
                                  checked_mul(checked_add(slots.size(),checked_mul(4,bound)),dlu_bytes));
        }
        if(observe) {
            backend.host.set_statistics_sink(*this);
            backend.device.set_statistics_sink(*this);
        }
        backend.host.set_completion_handler([this](const GlobalCompletion& e){
            auto& t=tickets.at(e.result.id.value);
            t.result.finished=true;t.result.tick=e.at.value;
            t.result.success=e.result.state==LogicalResult::Success;
        });
        backend.host.start_incremental();
    }
    Ref reserve(StoreRegion r) {
        auto p=std::make_shared<Ext>();
        if(store) {
            auto e=store->allocate_writable(r);
            if(!e)return {};
            p->data=std::move(*e);
        }
        owners.push_back(p);
        return p;
    }
    void check() const {
        if(error)throw std::runtime_error(error);
        if(closed)throw std::logic_error("closed session");
    }
    void fail(const char* text) noexcept {if(!error)error=text;}
    // Only lookups and pre-reserved slots in this synchronous, non-reentrant path.
    void observe(const StatisticsEvent& event) noexcept override {
#ifdef GPU_RA_DA_AUDIT
        AuditScope audit;
#endif
#ifdef GPU_RA_COMPARE_EVENTS
        compare_events.observe(event);
#endif
        if(error)return;
        if(auto e=std::get_if<StatWorkDefined>(&event)) {
            if(!e->content) {
                if(works.size()==works.capacity())return fail("read work budget");
                works.push_back({e->id.value,e->parent.value});
            }
        } else if(auto e=std::get_if<StatAttemptStarted>(&event)) {
            if(attempts.size()==attempts.capacity())return fail("attempt budget");
            attempts.push_back({e->id.value,e->command}); ++stats.attempts;
        } else if(auto e=std::get_if<StatAttemptLinked>(&event)) {
            auto a=lookup(attempts,[&](auto& x){return x.number==e->id.value;});
            if(!a)return fail("missing link");
            a->content=e->content.value_or(0);
            a->replay=e->replay;
            if(e->replay)++stats.replay;
            if(a->command.op==Op::Read) {
                if(e->work.size()!=1)return fail("unexpected read size");
                auto w=lookup(works,[&](auto& x){return x.work==e->work.front().value;});
                if(!w)return fail("missing parent");
                a->id=w->id;
            }
        } else if(auto e=std::get_if<StatAttemptDelivered>(&event)) {
            if(e->op==Op::Read&&e->status==unsigned(ReadStatus::PendingWriteMissing))++stats.missing;
            if(e->op==Op::Write&&e->status) {
                auto a=lookup(attempts,[&](auto& t){return t.number==e->id.value;});
                if(a&&a->replay) {
                    if(e->status==unsigned(WriteStatus::PendingDluLimit))++stats.replay_pending;
                    if(e->status==unsigned(WriteStatus::AssemblyTimeout))++stats.replay_timeout;
                }
            }
        } else if(auto e=std::get_if<StatAttemptAssessed>(&event)) {
            auto a=lookup(attempts,[&](auto& x){return x.number==e->id.value;});
            if(!a)return fail("unknown assessment");
            if(a->id&&!e->success) {
                auto it=tickets.find(a->id);
                if(it!=tickets.end()){it->second.pin.reset();it->second.result.selection=0;}
            }
            *a=attempts.back();attempts.pop_back();
        } else if(auto e=std::get_if<StatWorkFinished>(&event)) {
            auto w=lookup(works,[&](auto& x){return x.work==e->id.value;});
            if(w){*w=works.back();works.pop_back();}
        } else if(auto e=std::get_if<StatDluObserved>(&event)) assembly(e->observation);
        else if(auto e=std::get_if<StatProgramTransition>(&event)) program(*e);
        else if(auto e=std::get_if<StatBlockErased>(&event)) {
            ++stats.erased;
            for(auto& pair:pages) {
                auto& p=pair.second;
                if(p.published&&block_of(p.physical)==e->block)p.published=false;
            }
            for(auto& x:slots)if(x.backing&&block_of(x.physical)==e->block)x={};
        } else if(auto e=std::get_if<StatReadSourceSelected>(&event)) select(*e);
    }
    void assembly(const AssemblyObservation& o) noexcept {
        if(o.change==AssemblyChange::PhaseChanged)return;
        if(o.change==AssemblyChange::Retired) {
            ++stats.retired;
            for(auto& pair:pages)if(pair.second.generation==o.generation.value)pair.second.assembling=false;
            return;
        }
        auto a=lookup(attempts,[&](auto& t){
            return o.command&&t.command.id==*o.command&&t.command.address.channel==o.key.channel;
        });
        if(!a)return fail("unmatched accepted fragment");
        auto i=pages.find({o.key.channel,o.key.dlu.value,a->content});
        if(i==pages.end())return fail("missing retained bytes");
        auto& p=i->second;
        if(o.change==AssemblyChange::Opened) {
            p.accepted.reset();p.generation=o.generation.value;p.assembling=true;
        }
        if(p.generation!=o.generation.value)return fail("write generation changed");
        // A full burst is atomic after WriteAssembly preflight. Never infer an
        // individual slot from the progress counter or assume fragment order.
        if(a->command.size_bytes==4096) {
            if(o.received_fragments==64) {
                if(!p.supplied.all()||p.accepted.any())return fail("invalid burst");
                p.accepted.set();stats.fragments+=64;
            }
            return;
        }
        if(a->command.size_bytes!=64)return fail("unsupported write command");
        const auto slot=a->command.address.local.value%4096/64;
        if(slot>=64||!p.supplied[slot]||p.accepted[slot])return fail("fragment mismatch");
        p.accepted[slot]=true;++stats.fragments;
    }
    void program(const StatProgramTransition& e) noexcept {
        auto i=lookup(pages,[&](auto& v){return v.second.generation==e.generation.value&&
             std::get<0>(v.first)==e.dlu.channel&&std::get<1>(v.first)==e.dlu.dlu.value;});
        if(!i)return fail("program without accepted generation");
        auto& p=i->second;
        if(!e.outcome) {
            if(!p.accepted.all())return fail("partial program");
            ++stats.issue;p.operation=e.operation.value;return;
        }
        if(p.operation!=e.operation.value)return fail("stale program");
        p.operation=0;
        for(auto& x:slots)if(x.backing&&(*e.outcome==ProgramOutcome::Success?
            samepage(x.physical,e.physical):block_of(x.physical)==block_of(e.physical)))x={};
        if(*e.outcome!=ProgramOutcome::Success){++stats.failed;return;}
        p.epoch=e.erase_epoch;p.physical=e.physical;p.published=true;p.copying=!p.nand->ready;dirty=true;
        ++stats.programmed;
    }
    void select(const StatReadSourceSelected& e) noexcept {
        if(e.bytes!=64||e.selection_id<=last_selection)return fail("invalid selection");
        last_selection=e.selection_id;
        auto a=lookup(attempts,[&](auto& x){return x.command.id==e.command.second&&x.command.address.channel==e.command.first;});
        if(!a)return fail("unbound selection");
        auto it=tickets.find(a->id);
        if(it==tickets.end())return fail("missing read ticket");
        auto& t=it->second;
        auto& r=t.result;
        r.selection=e.selection_id;++stats.reads;
        if(auto p=std::get_if<PendingSourceIdentity>(&e.source)) {
            auto i=lookup(pages,[&](auto& v){return v.second.generation==p->generation.value&&
                std::get<0>(v.first)==p->dlu.channel&&std::get<1>(v.first)==p->dlu.dlu.value;});
            if(!i||!i->second.assembling||p->slot>=64||!i->second.accepted[p->slot])return fail("invalid pending");
            t.pin=i->second.pending;t.offset=p->slot*64;
            r.origin=Origin::Pending;r.generation=p->generation.value;++stats.pending;
            return;
        }
        auto n=std::get_if<NandSourceIdentity>(&e.source);
        auto c=std::get_if<CacheSourceIdentity>(&e.source);
        auto f=n?n->fill:c->fill;
        auto pos=((U64(f.bank.channel)*dies+f.bank.die)*banks+f.bank.bank)*perbank+f.slot;
        if(f.slot>=perbank||pos>=slots.size())return fail("cache out of bounds");
        auto& slot=slots[pos];
        r.generation=f.generation.value;
        if(n) {
            dirty=true;++stats.nand;r.origin=Origin::Nand;
            if(!n->written){slot={};return;}
            auto i=lookup(pages,[&](auto& v){auto& p=v.second;
                return p.published&&p.epoch==n->erase_epoch&&samepage(p.physical,n->physical);});
            if(!i||!t.spare)return fail("missing NAND version or cache lease");
            t.pin=i->second.nand;t.offset=n->physical.byte_offset;r.epoch=n->erase_epoch;
            slot={std::move(t.spare),t.pin,n->physical,f.generation.value,n->erase_epoch};
        } else {
            if(!slot.backing||slot.generation!=f.generation.value)return fail("stale cache");
            t.pin=slot.backing;t.fill_source=slot.source;
            t.offset=c->page_byte_offset;r.epoch=slot.epoch;
            ++stats.cache;r.origin=Origin::Cache;
        }
    }
    void completed(std::optional<StoreJob> j,std::uint8_t* dest=nullptr) {
        if(!j){fail("reserved transfer unavailable");check();}
        auto c=store->wait(*j,dest,dest?4096:0);
        if(c.status!=StoreStatus::Ok||c.actual_bytes!=4096){fail("incomplete DA transfer");check();}
    }
    void flush() {
        check();
        if(defer||!observe_sources||!dirty)return;
        dirty=false;
        for(auto& v:pages) {
            auto& p=v.second;
            if(!p.pending->ready) {
                if(store)completed(store->try_write(p.pending->data,p.bytes.data(),4096,0,
                    std::exchange(fault,StoreFault::None)));
                p.pending->ready=true;
            }
            if(p.copying) {
                if(store)completed(store->try_copy(p.pending->data,p.nand->data,std::exchange(program_fault,StoreFault::None)));
                p.nand->ready=true;p.copying=false;
            }
        }
        for(auto& x:slots)if(x.source&&x.source->ready) {
            if(store)completed(store->try_copy(x.source->data,x.backing->data));
            x.backing->ready=true;x.source.reset();
        }
        // A pinned hit can survive eviction while its transfer is held.
        for(auto& entry:tickets) {
            auto& t=entry.second;
            if(t.pin&&!t.pin->ready&&t.fill_source&&t.fill_source->ready) {
                if(store)completed(store->try_copy(t.fill_source->data,t.pin->data));
                t.pin->ready=true;
            }
        }
    }
    // Retire only when the model has drained and the previous content is superseded.
    void collect() {
        if(events.next_time()||!backend.host.activity().drained())return;
        for(auto i=pages.begin();i!=pages.end();) {
            auto& p=i->second;
            bool used=false;
            if(!p.assembling&&!p.published&&!p.operation) {
                for(auto& t:tickets)
                    if(std::find(t.second.writes.begin(),t.second.writes.end(),i->first)!=t.second.writes.end()){used=true;break;}
                if(!used){i=pages.erase(i);continue;}
            }
            ++i;
        }
    }
};
MutableSession::MutableSession(const MediaSettings& m,std::size_t n,bool observe)
    :s(std::make_unique<State>(m,n,observe)){}
MutableSession::~MutableSession()=default;
U64 MutableSession::now()const{return s->events.now().value;}
const ConfiguredGpuBackend& MutableSession::model() const{return s->backend;}
Counters MutableSession::counters()const{return s->stats;}
void MutableSession::hold(bool value){s->check();s->defer=value;if(!value)s->flush();}
void MutableSession::next_write_fault(Fault f){s->fault=f;}
void MutableSession::next_program_fault(Fault f){s->program_fault=f;}
void MutableSession::program_policy(std::function<Outcome(const ProgramOperation&)> f){s->backend.device.set_program_outcome(std::move(f));}
bool MutableSession::submit(const std::vector<Request>& batch) {
    s->check();s->collect();s->reclaim();
    // Reclaim rolled-back leases after all provisional tables go out of scope.
    struct OnExit { State& state; ~OnExit(){state.reclaim();} } cleanup{*s};
    auto refused=[&](){++s->stats.rejected;return false;};
    if(batch.empty()||s->tickets.size()+batch.size()>s->limit)return refused();
    std::map<U64,Ticket> prepared;
    std::map<Input,Page> edits;
    U64 last=s->last_id;
    std::vector<GlobalRequest> commands;
    const auto& g=s->backend.configuration.values().device.geometry;
    for(const auto& r:batch) {
        bool write=!r.write.empty();
        if(r.id<=last||r.address%64||!r.size||r.size%64||
           checked_add(r.address,r.size)>checked_mul(g.host_channels,g.channel_bytes())||
           (write?(r.write.size()!=r.size||!r.content||r.expected.has_value()):r.size!=64))
            throw std::invalid_argument("invalid DA input");
        last=r.id;
        auto& t=prepared[r.id];t.write=write;
        GlobalRequest in{GlobalRequestId{r.id},write?Op::Write:Op::Read,GlobalByteAddress{r.address},r.size,r.content};
        in.not_before=Tick{checked_add(s->events.now().value,r.delay_ps)};in.expected_content=r.expected;commands.push_back(in);
        if(!s->observe_sources)continue;
        if(!write) {t.spare=s->reserve(StoreRegion::Cache);if(!t.spare)return refused();continue;}
        for(U64 off=0;off<r.size;off+=64) {
            auto local=s->backend.interleaver.map(GlobalByteAddress{r.address+off});
            Input k{local.channel,local.local.value/4096,r.content};
            auto [p,insert]=edits.try_emplace(k);
            auto& x=p->second;
            if(insert) {
                auto old=s->pages.find(k);
                if(old!=s->pages.end())x=old->second;
                else x.nand=s->reserve(StoreRegion::Nand);
                // A deferred same-generation append must also fulfill earlier pins.
                // Published extents are immutable. Unpublished ones share their future.
                if(!x.pending||x.pending->ready)x.pending=s->reserve(StoreRegion::Pending);
                if(!x.pending||!x.nand)return refused();
            }
            if(std::find(t.writes.begin(),t.writes.end(),k)==t.writes.end())t.writes.push_back(k);
            const auto slot=local.local.value%4096/64;
            if(x.supplied[slot])throw std::invalid_argument("duplicate content fragment");
            std::memcpy(x.bytes.data()+64*slot,r.write.data()+off,64);x.supplied.set(slot);
        }
    }
    // try_submit publishes definitions synchronously, but sends on subsequent events.
    // Keep callbacks provisioned and roll back only prior to ownership transfer.
    s->tickets.merge(prepared);
    auto rollback=[&]{for(auto& r:batch)s->tickets.erase(r.id);};
    try {
        if(s->backend.host.try_submit(commands).disposition!=InputDisposition::Registered){rollback();return refused();}
    } catch(...) {rollback();throw;}
    for(auto& p:edits) {
        auto old=s->pages.find(p.first);
        if(old!=s->pages.end())old->second=std::move(p.second);
    }
    if(!edits.empty())s->dirty=true;
    s->pages.merge(edits);s->last_id=last;s->flush();return true;
}
bool MutableSession::step(){
    s->check();auto tick=s->events.next_time();if(!tick)return false;
    s->backend.check_time(*tick);s->events.run_next();s->flush();return true;
}
void MutableSession::drain(){
    while(step()){}
    if(!s->backend.host.activity().drained()||!s->backend.device.activity().drained())
        throw std::runtime_error("undrained session: "+s->backend.host.waiting_reason());
    s->collect();s->reclaim();
}
Result MutableSession::result(U64 id)const{
    auto& t=s->tickets.at(id);auto r=t.result;
    if(s->error||r.cancelled)r.success=false;
    if(s->observe_sources&&r.success) {
        if(!t.write) {
            if(!t.pin)throw std::logic_error("unbound successful read");
            if(!t.pin->ready)r.finished=r.success=false;
        }
        for(auto& k:t.writes)if(!s->pages.at(k).nand->ready)r.finished=r.success=false;
    }
    return r;
}
std::vector<std::optional<Bytes>> MutableSession::consume_many(const std::vector<U64>& ids,bool reuse,Fault fault){
    s->check();
    std::set<U64> seen;
    using Key=std::tuple<const Ext*,Origin,U64,U64>;
    std::map<Key,StoreWorkingPage> loaded;
    std::vector<std::optional<Bytes>> out(ids.size());
    for(U64 i=0;i<ids.size();++i) {
        auto id=ids[i];auto& t=s->tickets.at(id);
        if(!seen.insert(id).second)throw std::invalid_argument("duplicate ticket in transfer");
        if(t.write||t.consumed||!s->store||!result(id).success)continue;
        if(!t.pin||t.offset>4032)throw std::logic_error("invalid versioned transfer");
        if(!reuse)loaded.clear();
        // The ticket pins the Ext until release, so slot/allocator reuse cannot
        // alias an older version. Use the actual pin, never the virtual address.
        // For NAND the observed generation names the destination cache fill.
        // The immutable NAND extent and erase epoch survive cache replacement.
        auto generation=t.result.origin==Origin::Nand?U64(0):t.result.generation;
        auto [it,first]=loaded.try_emplace({t.pin.get(),t.result.origin,generation,t.result.epoch});
        auto& page=it->second;
        if(first){
            s->completed(s->store->try_read(t.pin->data,4096,0,fault),page.data());
            auto& stats=s->stats;
            switch(t.pin->data.region()){
                case StoreRegion::Pending:stats.pending_bytes+=4096;break;
                case StoreRegion::Cache:stats.cache_bytes+=4096;break;
                case StoreRegion::Nand:stats.nand_bytes+=4096;break;
                default:throw std::logic_error("unexpected transfer source");
            }
        }
        out[i]=Bytes(page.begin()+t.offset,page.begin()+t.offset+64);
    }
    // Publish only after every required I/O succeeded.
    for(U64 i=0;i<ids.size();++i)if(out[i]){
        s->tickets.at(ids[i]).consumed=true;++s->stats.delivered;
    }
    return out;
}
std::optional<Bytes> MutableSession::consume(U64 id,Fault fault){
    return std::move(consume_many({id},false,fault).front());
}
void MutableSession::cancel(U64 id){
    auto& t=s->tickets.at(id);
    if(t.consumed||t.result.cancelled)throw std::logic_error("invalid cancellation");
    t.result.cancelled=true;
}
void MutableSession::release(U64 id){
    if(!result(id).finished)throw std::logic_error("release before completion");
    s->tickets.erase(id);
}
void MutableSession::damage_nand_for_test(U64 id) {
    auto& t=s->tickets.at(id);
    if(!s->store||!t.pin||t.pin->data.region()!=StoreRegion::Nand)throw std::logic_error("expected NAND read");
    StoreWorkingPage page{};page.fill(0x5a);s->completed(s->store->try_write(t.pin->data,page.data()));
}
StoreUsage MutableSession::close_failed(){
    if(s->closed||!s->error||s->events.next_time()||!s->backend.host.activity().drained()||
       !s->backend.device.activity().drained()||!s->works.empty()||!s->attempts.empty())
        throw std::logic_error("expected a failed, logically drained session");
    s->tickets.clear();s->pages.clear();s->slots.clear();s->reclaim();s->closed=true;
    if(!s->store)return {};
    auto usage=s->store->usage();s->store->close();return usage;
}
StoreUsage MutableSession::close(){
    s->check();drain();
    if(!s->tickets.empty()||!s->works.empty()||!s->attempts.empty())throw std::logic_error("live requests on close");
    s->slots.clear();s->pages.clear();s->reclaim();s->closed=true;
    if(!s->store)return {};
    auto usage=s->store->usage();s->store->close();return usage;
}
}
