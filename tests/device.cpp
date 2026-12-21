#include "hbf_eventlab/runtime/device_driver.hpp"
#include <iostream>
#include <string>
#include <set>
#include <map>
using namespace hbf_eventlab;
namespace {
std::size_t checks=0;
void check(bool b,const char* why) {++checks;if(!b) throw std::runtime_error(why);}
template<class E=std::exception,class F> void rejects(F f) {
    bool caught=false;try{f();}catch(const E&){caught=true;}check(caught,"expected diagnostic");
}
StaticDeviceDescription profile(std::uint32_t mocs=256,Tick timeout=Tick{10000000},std::uint32_t links=1,std::uint32_t banks=2,std::uint32_t groups=0,std::uint32_t pending=8) {
    Geometry g{2,2,banks,8,4,1};
    return {g,{256,pending,false,true},{mocs,timeout,g.block_group_dlus()},{links,{},groups,{}}};
}
struct Logged { std::string action; Tick at; ChannelId channel; std::uint64_t identity; std::optional<PhysicalNandAddress> target; };
struct Fixture {
    EventQueue events;
    DeviceDriver device;
    std::uint64_t serial=0;
    std::map<CommandId,LocalTransaction> source;
    std::map<CommandId,WaitId> waits;
    std::map<CommandId,DeliveredResponse> replies;
    std::map<CommandId,TransferAttemptId> taken;
    std::vector<CommandId> delivery_order;
    std::vector<Logged> trace;
    explicit Fixture(ExecutionConfiguration c={},std::uint32_t mocs=256,Tick timeout=Tick{10000000},
                     std::unique_ptr<INandSchedulingPolicy> nand=std::make_unique<FcfsNandPolicy>(),
                     std::unique_ptr<IUcieArbitrationPolicy> link=std::make_unique<FifoUciePolicy>(),std::uint32_t links=1,std::uint32_t banks=2,
                     std::uint32_t groups=0,std::uint32_t pending=8)
        :device(profile(mocs,timeout,links,banks,groups,pending),c,events,std::move(nand),std::move(link)) {
        events.set_limits({100000,10000,10000});
        device.set_trace([this](const auto& e){trace.push_back({e.action,e.at,e.channel,e.identity,e.target});});
    }
    LocalTransaction tx(Op op,LogicalBlockKey b={0,0,0,0},PageId page=0,std::uint32_t slot=0,
                        std::uint32_t bytes=64,std::uint64_t token=17,ReadHint hint=ReadHint::Regular,
                        std::optional<ReadGroup> group={}) {
        HostCommand cmd{CommandId{++serial},op,{b.channel,device.layout().encode_logical({b,page,slot*64})},bytes,0,hint,group};
        return {cmd,op==Op::Write?std::vector<DataToken>(bytes/64,DataToken{token}):std::vector<DataToken>{}};
    }
    void offer(CommandId id) {
        const auto result=device.try_submit(source.at(id),[this,id](const DeliveredResponse& r) {
            check(taken.at(id)==r.attempt,"handoff identity preserved");
            check(!replies.count(id),"exactly once final response");
            replies.emplace(id,r);delivery_order.push_back(id);taken.erase(id);
        });
        if(result.disposition==HandoffDisposition::Taken) {
            taken.emplace(id,*result.attempt);source.erase(id);
        } else {
            check(!result.waits.empty(),"NotTaken has wake target");
            std::vector<WaitObservation> observations;
            for(auto key:result.waits) observations.push_back(device.notifications().observe(key));
            waits[id]=device.notifications().subscribe(observations,[this,id]{waits.erase(id);offer(id);});
        }
    }
    CommandId send(LocalTransaction t) {const auto id=t.command.id;source.emplace(id,std::move(t));offer(id);return id;}
    void run() {
        events.run();check(source.empty()&&taken.empty()&&waits.empty(),"source ownership drained");
        check(device.activity().drained(),"temporary Device activity drained");
    }
    CommandId write(LogicalBlockKey b={0,0,0,0},PageId page=0,std::uint64_t token=17) {
        return send(tx(Op::Write,b,page,0,4096,token));
    }
    void warm(LogicalBlockKey b={0,0,0,0},PageId count=1) {
        for(PageId page=0;page<count;++page) {const auto id=write(b,page,100+page);run();check(wr(id).status==WriteStatus::Success,"warm write");}
    }
    const ReadResponse& rr(CommandId id) const {return std::get<ReadResponse>(replies.at(id).response);}
    const WriteResponse& wr(CommandId id) const {return std::get<WriteResponse>(replies.at(id).response);}
    Tick moment(const char* action,std::uint64_t id=0) const {
        for(const auto& e:trace) if(e.action==action && (!id || e.identity==id)) return e.at;
        throw std::runtime_error(std::string("missing trace: ")+action);
    }
    std::size_t count(const char* action) const {std::size_t n=0;for(const auto&e:trace)n+=e.action==action;return n;}
};
void sense_variation() {
    auto replay=[](std::string scope,unsigned seed,bool reverse) {
        ExecutionConfiguration c;
        c.media_variation={"uniform",scope,Tick{20000},seed};
        Fixture f(c);f.warm({},3);
        std::map<PageId,std::vector<std::uint64_t>> samples;
        std::uint64_t sum=0;
        for(unsigned round=0;round<8;++round) for(unsigned i=0;i<3;++i) {
            const PageId page=reverse?2-i:i;
            f.trace.clear();
            const auto id=f.send(f.tx(Op::Read,{},page,round,64,0,ReadHint::Batch));f.run();
            check(f.rr(id).data==DataToken{100+page} && f.count("sense-issue")==1,"eviction and correct data");
            const auto ps=f.moment("sense-finish").value-f.moment("sense-issue").value;
            check(ps>=80000 && ps<=120000,"bounded service");
            samples[page].push_back(ps);sum+=ps;
            if(!reverse) {
                f.trace.clear();f.send(f.tx(Op::Read,{},page,22));f.run();
                check(!f.count("sense-issue"),"no sense on hit");
            }
        }
        const auto& st=f.device.statistics();
        check(st.senses==24 && st.sense_service_ps==sum && st.sense_min_ps>=80000 &&
              st.sense_max_ps<=120000 && st.sense_min_ps<st.sense_max_ps,"sense statistics");
        return samples;
    };
    for(const std::string scope:{"per_page","per_operation"}) {
        const auto a=replay(scope,42,false);
        check(a==replay(scope,42,true),"order and hits do not perturb page-local samples");
        check(a!=replay(scope,43,false),"independent seed");
        for(const auto& entry:a) {
            const auto& s=entry.second;
            check((std::set<std::uint64_t>(s.begin(),s.end()).size()==1)==(scope=="per_page"),"sample scope");
        }
    }
}
void auto_write_read() {
    Fixture f; const auto w=f.write();f.run();check(f.wr(w).status==WriteStatus::Success,"automatic write");
    const auto r=f.send(f.tx(Op::Read));f.run();check(f.rr(r).data==DataToken{17},"automatic NAND read");
    check(f.device.statistics().programs==1&&f.device.statistics().erases==1&&f.device.statistics().senses==1,"all media driven by Device");
    check(f.device.cache().contains({0,0,0,0,0,0}),"persistent cache survives drain");
}
void split_write() {
    Fixture f;
    for(std::uint32_t slot=0;slot<64;++slot) f.send(f.tx(Op::Write,{0,0,0,0},0,slot,64,slot+9));
    f.run();check(f.replies.size()==64&&f.device.statistics().programs==1,"64 commands aggregate one program");
    const auto id=f.send(f.tx(Op::Read,{0,0,0,0},0,31));f.run();check(f.rr(id).data==DataToken{40},"fragment data preserved");
}
void bank_parallel() {
    Fixture f;f.warm();f.warm({0,0,1,0});f.trace.clear();
    f.send(f.tx(Op::Read,{0,0,0,0},0,0,64,0,ReadHint::Batch));
    f.send(f.tx(Op::Read,{0,0,1,0},0,0,64,0,ReadHint::Batch));f.run();
    std::vector<Tick> start,end;for(auto&e:f.trace) {
        if(e.action=="sense-issue")start.push_back(e.at);if(e.action=="sense-finish")end.push_back(e.at);
    }
    check(start.size()==2&&end.size()==2&&start[1]<end[0],"different Banks on SAME die overlap");
}
void bank_serial() {
    Fixture f;f.warm({},3);f.trace.clear();
    for(PageId p=0;p<3;++p)f.send(f.tx(Op::Read,{},p,0,64,0,ReadHint::Batch));
    f.run();std::optional<Tick> finish;bool active=false;
    for(auto&e:f.trace) {
        if(e.action=="sense-issue"){check(!active,"same Bank not double occupied");active=true;if(finish)check(!(e.at<*finish),"serial media order");}
        if(e.action=="sense-finish"){active=false;finish=e.at;}
    }
    check(f.device.statistics().senses==3,"three distinct pages sensed");
}
void mocs_ingress() {
    Fixture f({},1);const auto w=f.write();const auto r=f.send(f.tx(Op::Read,{},0,0,64,0,ReadHint::Batch));
    while(f.device.statistics().accepted<1 || f.device.activity().ingress<1) check(f.events.run_next(),"events until queued RX");
    check(f.device.activity().outstanding==1&&f.device.statistics().accepted==1,"RX resident does not occupy MOCS");
    f.run();check(f.wr(w).status==WriteStatus::Success&&f.rr(r).data==DataToken{17},"credit release retries RX");
    check(f.device.statistics().request_transfers==2,"credit wait does not retransmit link");
}
void rx_reservation() {
    ExecutionConfiguration c;c.buffers.ingress={1,4096};c.ucie.overhead.request_fixed_latency=Tick{50000};Fixture f(c);
    auto a=f.tx(Op::Write);auto b=f.tx(Op::Read);
    const auto first=f.device.try_submit(a,[](auto&){});check(first.disposition==HandoffDisposition::Taken,"first handoff");
    const auto second=f.device.try_submit(b,[](auto&){});check(second.disposition==HandoffDisposition::NotTaken,"RX no oversell");
    check(f.device.ingress(0).entries()==1&&f.device.ingress(0).bytes()==64,"reservation charged before arrival");
    check(f.device.activity().outstanding==0&&f.device.writes().pending(0)==0,"in-flight not formally accepted");
    check(f.device.activity().in_flight_requests==1,"in-flight counted");
}
void window_batch_timer() {
    ExecutionConfiguration c;c.read_dispatch.wait=Tick{50000};c.read_dispatch.threshold=0;Fixture f(c);
    for(auto hint:{ReadHint::Regular,ReadHint::Regular,ReadHint::Batch,ReadHint::Batch,ReadHint::Regular})
        f.send(f.tx(Op::Read,{},0,0,64,0,hint));
    f.run();check(f.device.statistics().window_batches==3&&f.count("window-release")==5,"RRBBR -> RRB/B/R timer");
    check(!(f.moment("sense-issue")<f.moment("window-release")),"sense waits release");
}
void window_threshold() {
    ExecutionConfiguration c;c.read_dispatch.wait=Tick{50000};c.read_dispatch.threshold=2;Fixture f(c);
    f.send(f.tx(Op::Read));f.send(f.tx(Op::Read));f.run();
    check(f.device.statistics().window_batches==1,"threshold one batch");
    check(f.moment("sense-issue").value<50000,"threshold avoids timer wait");
}
void window_channel_isolation() {
    ExecutionConfiguration c;c.read_dispatch.wait=Tick{50000};c.read_dispatch.threshold=0;Fixture f(c);
    const auto a=f.send(f.tx(Op::Read));
    f.send(f.tx(Op::Read,{1,0,0,0},0,0,64,0,ReadHint::Batch));f.run();
    check(f.moment("window-release",a.value).value>=50000,"other channel Batch cannot close window");
}
void batch_pending() {
    ExecutionConfiguration c;c.read_dispatch.wait=Tick{50000};c.read_dispatch.threshold=0;Fixture f(c);
    f.send(f.tx(Op::Write,{0,0,1,0},0,0));
    f.send(f.tx(Op::Read,{0,0,0,0}));
    const auto b=f.send(f.tx(Op::Read,{0,0,1,0},0,0,64,0,ReadHint::Batch));f.run();
    check(f.rr(b).data==DataToken{17},"Pending B forwards");
    check(f.device.statistics().senses==1,"Pending does not sense");
    check(f.moment("window-release").value<50000,"forwarded B releases earlier Regular");
}
void batch_missing() {
    ExecutionConfiguration c;c.read_dispatch.wait=Tick{50000};c.read_dispatch.threshold=0;Fixture f(c);
    f.send(f.tx(Op::Write,{0,0,1,0},0,0));
    f.send(f.tx(Op::Read));
    const auto b=f.send(f.tx(Op::Read,{0,0,1,0},0,1,64,0,ReadHint::Batch));f.run();
    check(f.rr(b).status==ReadStatus::PendingWriteMissing&&f.device.statistics().senses==1,"0xA no NAND");
    check(f.moment("window-release").value<50000,"missing B still closes");
}
void cache_hit() {
    Fixture f;f.warm();auto a=f.send(f.tx(Op::Read));f.run();f.trace.clear();
    auto b=f.send(f.tx(Op::Read,{},0,1));f.run();
    check(f.rr(a).data==f.rr(b).data&&f.device.statistics().senses==1&&f.device.statistics().cache_hits==1,"hit without sense");
    check(f.count("window-release")==0,"early hit bypasses window");
}
void miss_becomes_hit() {
    Fixture f;f.warm();
    for(std::uint32_t i=0;i<8;++i)f.send(f.tx(Op::Read,{},0,i,64,0,ReadHint::Batch));
    f.run();check(f.device.statistics().senses==1&&f.device.statistics().cache_hits==7,"waiting misses become hits");
    check(f.replies.size()==9,"all reads retained");
}
void ordered_pages() {
    Fixture f;f.warm({},2);
    f.send(f.tx(Op::Read,{},1,0,64,0,ReadHint::Batch));f.run();f.trace.clear();f.delivery_order.clear();
    const auto a=f.send(f.tx(Op::Read,{},0,0,64,0,ReadHint::Batch,7));
    const auto b=f.send(f.tx(Op::Read,{},1,0,64,0,ReadHint::Batch,7));
    const auto c=f.send(f.tx(Op::Read,{},1,1,64,0,ReadHint::Batch,8));f.run();
    check(f.replies.at(a).at.value<=f.replies.at(b).at.value,"same group distinct pages ordered");
    check(f.replies.at(c).at<f.replies.at(a).at,"independent group cache hit bypasses blocked group");
    check(f.rr(a).data==DataToken{100}&&f.rr(b).data==DataToken{101},"correct distinct-page results");
}
void ordered_error() {
    Fixture f;f.warm();
    auto bad=f.tx(Op::Read,{},0,0,64,0,ReadHint::Batch,5);
    bad.command.address.local=LocalByteAddress{f.device.description().geometry().channel_bytes()};
    const auto a=f.send(bad);const auto b=f.send(f.tx(Op::Read,{},0,0,64,0,ReadHint::Batch,5));f.run();
    check(f.rr(a).status==ReadStatus::InvalidAddress&&f.rr(b).status==ReadStatus::Success,"error advances order head");
    check(f.replies.at(a).at.value<=f.replies.at(b).at.value,"error ordering preserved");
}
void pending_order_diagnostic() {
    Fixture f;f.send(f.tx(Op::Write));f.send(f.tx(Op::Read,{},0,0,64,0,ReadHint::Batch,3));
    rejects<std::invalid_argument>([&]{f.events.run();});
    check(f.device.statistics().accepted==1&&f.device.activity().ingress==1,"unsupported ordered Pending stays unsettled before MOCS");
    check(f.replies.empty(),"no invented error completion");
}
void tx_cache_pressure() {
    ExecutionConfiguration c;c.buffers.egress={1,64};c.ucie.overhead.response_fixed_latency=Tick{2000000};Fixture f(c);
    f.warm({},4);f.warm({0,0,1,0});f.trace.clear();
    for(PageId p=0;p<4;++p)f.send(f.tx(Op::Read,{},p,0,64,0,ReadHint::Batch));
    f.send(f.tx(Op::Read,{0,0,1,0},0,0,64,0,ReadHint::Batch));
    std::size_t max_protected=0;
    while(f.events.run_next()) {
        max_protected=std::max(max_protected,f.device.cache().protected_slots());
        check(f.device.egress(0).entries()<=1&&f.device.egress(0).bytes()<=64,"finite TX budget");
    }
    check(f.device.activity().drained(),"pressure eventually drains");
    check(max_protected>=2&&f.device.statistics().cache_blocked>0,"two protected slots stall third miss");
    Tick page3{},other{},first_delivery=f.moment("delivered");
    for(auto&e:f.trace)if(e.action=="sense-issue") {
        if(e.target->bank==0&&e.target->page==3)page3=e.at;
        if(e.target->bank==1)other=e.at;
    }
    check(!(page3<first_delivery)&&other<first_delivery,"cache backpressure Bank-local, independent Bank proceeds");
}
void cache_rewrite() {
    Fixture f;f.warm();const auto old=f.send(f.tx(Op::Read));f.run();
    const auto w=f.write({},0,900);f.run();const auto r=f.send(f.tx(Op::Read));f.run();
    check(f.rr(old).data==DataToken{100}&&f.rr(r).data==DataToken{900},"rewrite invalidates same physical tag");
    check(f.wr(w).status==WriteStatus::Success&&f.device.statistics().senses==2,"rewrite new sense");
}
void pending_frozen() {
    ExecutionConfiguration c;c.ucie.overhead.response_fixed_latency=Tick{500000};Fixture f(c);
    f.send(f.tx(Op::Write));const auto a=f.send(f.tx(Op::Read));const auto b=f.send(f.tx(Op::Read,{},0,1));
    f.send(f.tx(Op::Write,{},0,1,64,99));f.run();
    check(f.rr(a).data==DataToken{17}&&f.rr(b).status==ReadStatus::PendingWriteMissing,"accepted Pending observation frozen");
    check(f.device.statistics().senses==0,"Pending reads bypass NAND");
}
void pending_tx_full() {
    ExecutionConfiguration c;c.buffers.egress={1,64};c.ucie.overhead.response_fixed_latency=Tick{500000};Fixture f(c);
    f.send(f.tx(Op::Write));const auto a=f.send(f.tx(Op::Read));
    const auto b=f.send(f.tx(Op::Read));f.run();
    check(f.rr(a).data==DataToken{17}&&f.rr(b).data==DataToken{17},"Pending waits finite result reservation");
    check(f.device.statistics().request_transfers==3,"waiting Pending not retransmitted");
    check(f.moment("accepted",b.value).value>=f.replies.at(a).at.value,"no Pending acceptance before result space");
}
void rejected_batch_no_effect() {
    ExecutionConfiguration c;c.read_dispatch.wait=Tick{50000};c.read_dispatch.threshold=0;Fixture f(c,1);
    const auto a=f.send(f.tx(Op::Read));
    const auto b=f.send(f.tx(Op::Read,{},0,1,64,0,ReadHint::Batch));f.run();
    check(f.moment("window-release",a.value).value>=50000,"unaccepted B cannot flush A");
    check(f.moment("accepted",b.value).value>=f.replies.at(a).at.value,"B waits MOCS");
}
void ingress_bypass() {
    Fixture f;f.warm();
    const auto partial=f.send(f.tx(Op::Write,{},1,0));
    const auto rewrite=f.send(f.tx(Op::Write,{},0,0,4096,80));
    for(std::uint32_t slot=1;slot<64;++slot)f.send(f.tx(Op::Write,{},1,slot));
    f.run();check(f.wr(partial).status==WriteStatus::Success&&f.wr(rewrite).status==WriteStatus::Success,"old DLU supplements bypass blocked page0 RX");
    check(f.device.statistics().programs==3,"no timeout-induced fake progress");
}
void fault_fanout() {
    Fixture f;f.warm();f.device.set_program_outcome([](const auto& op){return op.physical.page==1?ProgramOutcome::FailedReusable:ProgramOutcome::Success;});
    const auto a=f.write({},1);const auto b=f.write({},2);f.run();
    check(f.wr(a).status==WriteStatus::ProgramFail&&f.wr(b).status==WriteStatus::WriteOrderViolation&&f.wr(b).additional_info==2,"failure followers fanout");
    const auto r=f.send(f.tx(Op::Read));f.run();check(f.rr(r).status==ReadStatus::TemporarilyRestricted,"read recovery restriction");
}
void replacement_replay() {
    Fixture f;f.device.set_program_outcome([](const auto&){return ProgramOutcome::FailedUnusable;});
    auto a=f.write();f.run();check(f.wr(a).status==WriteStatus::ProgramFail,"injected failure");
    f.device.set_program_outcome([](const auto&){return ProgramOutcome::Success;});
    auto replay=f.write({},0,55);f.run();auto r=f.send(f.tx(Op::Read));f.run();
    check(f.wr(replay).status==WriteStatus::Success&&f.rr(r).data==DataToken{55},"explicit replay through autonomous Device");
    bool spare=false;for(auto&e:f.trace)if(e.action=="program-issue"&&e.target->block>=4)spare=true;
    check(spare,"same-Bank spare used"); // Host recovery policy is stage 3.
}
void remap_cache() {
    Fixture f;f.warm();f.send(f.tx(Op::Read));f.run();check(f.device.cache().contains({0,0,0,0,0,0}),"cache initially valid");
    f.device.declare_discardable(0,0);f.device.declare_discardable(0,1);
    check(f.device.quiesce_pair(0,0,1),"quiesce idle zones");
    check(f.device.commit_swap(0,0,1)==RemapResult::Applied,"swap commit");
    check(!f.device.cache().contains({0,0,0,0,0,0}),"remap invalidates tags");
    auto r=f.send(f.tx(Op::Read));f.run();check(f.rr(r).status==ReadStatus::UnwrittenPage,"discarded logical contents not exposed");
}
void duplicate_handoff() {
    Fixture f;auto cmd=f.tx(Op::Read);f.send(cmd);
    rejects<std::logic_error>([&]{f.device.try_submit(cmd,[](auto&){});});
    f.run();check(f.replies.size()==1,"duplicate has no second response");
    bool delivered=false;
    auto result=f.device.try_submit(cmd,[&](auto&){delivered=true;});check(result.disposition==HandoffDisposition::Taken,"ID can be reused after delivery");
    f.events.run();check(delivered&&f.device.activity().drained(),"new attempt settles");
}
void response_feedback() {
    Fixture f;auto t=f.tx(Op::Write,{},0,0,4096);bool callback=false;
    auto result=f.device.try_submit(t,[&](const auto&) {
        callback=true;check(f.device.activity().outstanding==0&&f.device.egress(0).entries()==0,"callback after credit/storage release");
        f.send(f.tx(Op::Read,{},0,0,64,0,ReadHint::Batch));
    });
    check(result.disposition==HandoffDisposition::Taken&&!callback,"no synchronous callback");
    f.run();check(callback&&f.replies.size()==1,"callback can safely submit next request");
}
void configuration() {
    auto d=profile();ExecutionConfiguration c;
    check(c.ucie.serialization(64)==Tick{1334},"48 GB/s counted in ps with ceiling");
    c.ucie.speed_grade=UcieSpeedGrade::Grade2;check(c.ucie.serialization(64)==Tick{681},"94 GB/s effective rate");
    c.ucie.speed_grade=UcieSpeedGrade::Grade3;check(c.ucie.serialization(64)==Tick{341},"188 GB/s effective rate");
    CoreChannelTopologyConfiguration routes;routes.core_channels_per_ucie=2;
    c.validate(d);CoreChannelTopology topology(d.geometry(),routes);
    check(topology.core_channel(0)==0&&topology.core_channel(1)==1&&d.geometry().dies_per_channel==2,"Core grouping not extra capacity");
    c.buffers.ingress.payload_bytes=64;rejects<std::invalid_argument>([&]{c.validate(d);});
    c.buffers.ingress.payload_bytes=4096;c.ucie.speed_grade=static_cast<UcieSpeedGrade>(0);rejects<std::invalid_argument>([&]{c.validate(d);});
}
void cache_pin_invalidation() {
    BankCache cache;PageData a{},b{},c{};a.fill(DataToken{1});b.fill(DataToken{2});c.fill(DataToken{3});
    auto f1=cache.begin_fill({0,0,0,0,0,0},&a);cache.finish_fill(*f1);auto r1=cache.pin({0,0,0,0,0,0});
    auto f2=cache.begin_fill({0,0,0,0,1,0},&b);cache.finish_fill(*f2);auto r2=cache.pin({0,0,0,0,1,0});
    check(!cache.can_fill({0,0,0}),"both protected slots cannot evict");
    cache.invalidate({0,0,0,0});check(!cache.contains({0,0,0,0,0,0})&&r1->load()==DataToken{1},"invalid tag does not destroy response");
    r1.reset();auto f3=cache.begin_fill({0,0,0,0,2,0},&c);check(f3.has_value(),"released invalid slot reusable");
    cache.finish_fill(*f3);check(r2->load()==DataToken{2},"other saved response unchanged");
    rejects<std::logic_error>([&]{cache.finish_fill(*f1);});
}
void cache_capacity_configuration() {
    for(const auto pages:{1u,2u,4u,8u}) {
        ExecutionConfiguration config;
        config.bank_cache_pages_per_bank=pages;
        Fixture f(config);
        f.warm({},3);
        for(const auto page:{0u,1u,2u,0u}) {
            const auto id=f.send(f.tx(Op::Read,{},page,0,64,0,ReadHint::Batch));
            f.run();
            check(f.rr(id).data==DataToken{100+page},"cache capacity preserves read contents");
        }
        check(f.device.cache().capacity_bytes()==pages*dlu_bytes,"configured capacity reaches live BankCache");
        check(f.device.statistics().senses==(pages<3?4u:3u),"same-Bank reuse follows configured capacity");
    }
}
ExecutionConfiguration shared_link() {
    ExecutionConfiguration c;
    c.core_data_link.mode=CoreLinkMode::SharedLink;
    c.core_data_link.bandwidth_bytes_per_second=16000000000ULL;
    c.core_data_link.pipeline_latency=Tick{20000};
    c.cache_fill_latency=Tick{40000};
    c.read_dispatch.threshold=2;
    c.read_dispatch.wait=Tick{1000000};
    return c;
}
ExecutionConfiguration command_profile() {
    auto c=shared_link();
    auto& cmd=c.core_command_link;
    cmd.mode=CoreLinkMode::SharedLink;
    cmd.sense_occupancy=Tick{16000};
    cmd.erase_occupancy=Tick{11000};
    cmd.program_occupancy=Tick{13000};
    cmd.pipeline_latency=Tick{20000};
    return c;
}
void clock_edges() {
    ClockDomain g{Tick{1000},Tick{200}};
    check(g.at_or_after(Tick{})==Tick{200} && g.at_or_after(Tick{200})==Tick{200}
          && g.strictly_after(Tick{200})==Tick{1200},"phase, inclusive and strict edges");
    rejects([&]{g.at_or_after(Tick{UINT64_MAX});});
    for(bool arrival:{true,false}) {
        ExecutionConfiguration c;
        c.clock.mode="synchronous";c.clock.period=Tick{10000};
        c.clock.phase=Tick{123};c.clock.same_edge=arrival?"arrival_first":"timer_first";
        c.read_dispatch.wait=Tick{9999};c.read_dispatch.threshold=0;
        Fixture f(c);f.warm();f.trace.clear();
        const auto t=f.events.now();
        f.send(f.tx(Op::Read));
        // Both RX arrivals have the same phase, exactly one period apart.
        f.events.schedule_at(Tick{t.value+10000},EventPhase::Arrival,[&]{
            f.send(f.tx(Op::Read,{},0,1));f.send(f.tx(Op::Read,{},0,2));
        });
        f.run();
        check(f.count("accepted")==3 && f.count("window-release")==3,"clocked inputs drained");
        const auto a=f.moment("accepted"),r=f.moment("window-release");
        check(a.value%10000==123 && r.value==a.value+10000,"positive timer rounded once");
        check(f.device.statistics().window_batches==(arrival?1u:2u),"same edge decision");
        std::cout<<c.clock.same_edge<<" accepted="<<a.value<<" release="<<r.value
                 <<" batches="<<f.device.statistics().window_batches<<"\n";
    }
}
void clock_pressure() {
    for(bool grouped:{false,true})for(bool align:{false,true}) {
        auto c=command_profile();
        c.clock.mode="independent_phase";c.clock.phase_seed=17;c.clock.period=Tick{1711};
        c.clock.align_acceptance=align;c.clock.timer_resolution=Tick{2000};
        c.core_link={CoreOrganization::Shared,CoreArbitration::RoundRobin};
        c.program_data_link.mode=CoreLinkMode::SharedLink;
        if(grouped)c.tsv={TsvMode::Grouped,TsvScope::CommandAndData,TransferScheduler::RoundRobin};
        c.read_dispatch.wait=Tick{9999};c.read_dispatch.threshold=align?4:0;
        c.buffers.ingress.entries=2;
        Fixture f(c,align?1:256,Tick{10000000},{},{},2,2,grouped?1:0);
        for(unsigned i=0;i<8;++i)f.warm({i/4,i/2%2,i%2,0});
        f.trace.clear();
        for(unsigned i=0;i<24;++i)f.send(f.tx(Op::Read,{i/4%2,i/2%2,i%2,0},0,i/8));
        f.run();
        check(f.count("accepted")==24 && f.count("sense-issue")==8,"pressure preserves coverage");
        for(const auto& e:f.trace)if((align && e.action=="accepted") || e.action=="window-release" || e.action=="sense-selected")
            check(c.clock.domain(e.channel).at_or_after(e.at)==e.at,e.action.c_str());
        check(c.clock.domain(0).phase!=c.clock.domain(1).phase,"separate phases");
    }
}
void shared_arbitration() {
    for(auto policy:{CoreArbitration::CommandFirst,CoreArbitration::DataFirst,CoreArbitration::RoundRobin}) {
        auto c=command_profile();
        c.core_link={CoreOrganization::Shared,policy};
        c.core_command_link.sense_occupancy=Tick{100000};
        c.media_timing.sense=Tick{80000};
        c.read_dispatch.threshold=4;
        Fixture f(c);
        for(unsigned i=0;i<4;++i) f.warm({0,i/2,i%2,0});
        f.trace.clear();
        for(unsigned i=0;i<4;++i) f.send(f.tx(Op::Read,{0,i/2,i%2,0}));
        f.run();
        std::string order;
        auto next=f.moment("command-grant").value;
        for(const auto& e:f.trace) {
            const bool command=e.action=="command-grant";
            if(!command && e.action!="transfer-start") continue;
            // Data-first can run out of eligible work after a pair.
            check(next<=e.at.value,"non-preemptive serialization");
            next=e.at.value+(command?100000:256000);
            order+=command?'C':'D';
        }
        const auto& stats=f.device.statistics();
        const auto& s=stats.shared_wires.at({0,0});
        const auto& cmd=stats.command_links.at({0,0}).at(MediaOperationKind::Read);
        check(s.command.grants==12 && s.data.grants==4 && s.command.busy_ps==496000 &&
              s.data.busy_ps==1024000 && stats.erases==4 && stats.programs==4,"auto erase and data service");
        check(cmd.wait_ps==s.command.wait_command_ps+s.command.wait_data_ps &&
              stats.core_links.at({0,0}).wait_ps==s.data.wait_command_ps+s.data.wait_data_ps,"wire attribution");
        if(policy==CoreArbitration::CommandFirst)
            check(order=="CCCCDDDD" && s.command.mixed_wins==2 && !s.data.mixed_wins &&
                  s.data.wait_command_ps==300000,"command priority");
        if(policy==CoreArbitration::DataFirst)
            check(order=="CCDDCCDD" && s.data.mixed_wins==2 && !s.command.mixed_wins &&
                  s.command.wait_data_ps==1024000,"data priority");
        if(policy==CoreArbitration::RoundRobin)
            check(order=="CCDCDCDD" && s.command.mixed_wins && s.data.mixed_wins,"alternate classes");
    }
}
void shared_isolation() {
    auto c=command_profile();
    c.read_dispatch.wait=Tick{0};
    c.core_link={CoreOrganization::Shared,CoreArbitration::CommandFirst};
    Fixture f(c,256,Tick{10000000},std::make_unique<FcfsNandPolicy>(),std::make_unique<FifoUciePolicy>(),2);
    LogicalBlockKey busy{0,0,1,0},other{0,1,0,0},host{1,0,0,0};
    f.warm();f.warm(busy);f.warm(other);f.warm(host);
    f.trace.clear();
    f.send(f.tx(Op::Read));
    while(!f.count("transfer-start")) check(f.events.run_next(),"first data grant");
    for(auto b:{busy,other,host,busy}) f.send(f.tx(Op::Read,b));
    f.run();
    const auto end=f.moment("transfer-finish");
    unsigned parallel=0;
    for(const auto& e:f.trace) if(e.action=="command-grant") {
        if(e.target->channel || e.target->die) parallel+=e.at<end;
        else if(e.target->bank) check(e.at==end,"last data completion wakes command before tail");
    }
    const auto& s=f.device.statistics().shared_wires.at({0,0});
    check(s.command.wait_data_ps>0 && s.command.wait_data_ps<256000,"partial packet wait");
    check(parallel==2 && f.count("command-grant")==4 && f.count("cache-hit")==1,"route isolation and hit recheck");
}
void shared_interrupted() {
    auto c=command_profile();
    c.core_link.organization=CoreOrganization::Shared;
    c.sense_order=SenseOrder::ReadyRound;
    Fixture f(c);
    LogicalBlockKey other{0,0,1,0};
    f.warm();f.warm(other,2);f.trace.clear();
    f.send(f.tx(Op::Read));
    while(!f.count("transfer-start")) check(f.events.run_next(),"wire busy before release");
    f.send(f.tx(Op::Read,other,0));
    f.send(f.tx(Op::Read,other,1));
    f.run();
    const auto& s=f.device.statistics().shared_wires.at({0,0});
    const auto& read=f.device.statistics().command_links.at({0,0}).at(MediaOperationKind::Read);
    check(read.grants==3 && s.interrupted==1 && !s.interrupted_command_ps,"Bank winner interrupts peer");
    check(s.interrupted_data_ps>0 && s.interrupted_data_ps==s.command.wait_data_ps &&
          read.wait_ps==s.command.wait_data_ps,"interrupted episode excluded from granted wait");
}
Fixture tsv_fixture(ExecutionConfiguration c,unsigned groups=1) {
    return Fixture(c,256,Tick{10000000},std::make_unique<FcfsNandPolicy>(),
                   std::make_unique<FifoUciePolicy>(),2,2,groups);
}
ExecutionConfiguration buffered_link() {
    auto c=shared_link();
    c.ecc.mode=EccMode::FixedDelay;
    c.ecc.latency=Tick{600000};
    c.ecc_buffer={EccBufferMode::Dedicated,EccScope::HostChannel,1,EccBufferRelease::FillComplete};
    c.bank_release=BankRelease::EccBufferHandoff;
    return c;
}

ExecutionConfiguration finite_sram() {
    ExecutionConfiguration c;
    c.read_dispatch.wait=Tick{0};
    c.sram.mode="shared";
    c.sram.shared_bandwidth_bytes_per_second=1000000000;
    c.sram.scope="die";
    return c;
}

void sram_scopes() {
    for(auto scope:{"bank","die","core_channel","host_channel"})for(unsigned n:{1u,2u}) {
        auto c=finite_sram();
        c.sram.scope=scope;
        c.sram.shared_ports=n;
        Fixture f(c);
        const LogicalBlockKey other{0,0,1,0};
        f.warm();f.warm(other);f.trace.clear();
        f.send(f.tx(Op::Read));f.send(f.tx(Op::Read,other));
        f.run();
        const auto& pools=f.device.statistics().sram_pools;
        const bool split=c.sram.scope=="bank";
        check(pools.size()==(split?2:1),"SRAM pool mapping");
        check((pools.begin()->second.write.wait_ps>0)==(!split && n==1),"parallelism depends on scope and ports");
        f.trace.clear();
        for(unsigned j=0;j<4;++j)f.send(f.tx(Op::Read));
        f.run();
        const auto& r=pools.begin()->second.read;
        check(r.grants==4 && r.bytes==256 && r.busy_ps==256000,"read port byte and tick accounting");
        std::vector<Tick> grants;
        for(auto& e:f.trace)if(e.action=="sram-read-grant")grants.push_back(e.at);
        check(grants[n].value-grants[0].value==64000,"access tail does not occupy port");
    }
}

void sram_quantum() {
    for(auto quantum:{64u,256u,4096u})for(auto mode:{"forward","readback"}) {
        auto c=finite_sram();
        c.sram.fill_quantum_bytes=quantum;
        c.sram.miss_return=mode;
        c.cache_fill_latency=Tick{73};
        Fixture f(c);f.warm();f.trace.clear();
        auto r=f.send(f.tx(Op::Read,{},0,2));
        while(!f.count("sram-segment-complete"))check(f.events.run_next(),"first segment");
        check(!f.device.cache().contains({0,0,0,0,0,0}),"no partial visibility");
        f.run();
        const auto& p=f.device.statistics().sram_pools.at({0,0});
        check(f.rr(r).data==DataToken{100} && p.write.bytes==4096 &&
              p.write.grants==4096/quantum && p.write.busy_ps==4096000,"segment accounting and data");
        check(p.read.grants==unsigned(c.sram.miss_return=="readback") && p.read.grants==p.readbacks,
              "readback exactly once");
        check(f.moment("cache-fill").value-f.moment("fill-start").value==4096073,"tail counted once");
    }
}

void sram_closure() {
    for(auto closure:{HitClosure::DataReady,HitClosure::FillStart}) {
        auto c=finite_sram();
        c.sram.scheduler="fill_first";
        c.victim_hit_closure=closure;
        c.bank_cache_pages_per_bank=1;
        Fixture f(c);
        const LogicalBlockKey other{0,0,1,0};
        f.warm({},2);f.warm(other);
        f.send(f.tx(Op::Read));f.run();f.trace.clear();
        f.send(f.tx(Op::Read,other));
        while(!f.count("fill-start"))check(f.events.run_next(),"other Bank occupies port");
        auto miss=f.send(f.tx(Op::Read,{},1));
        while(f.count("data-ready")<2)check(f.events.run_next(),"reach port queue");
        const bool late=closure==HitClosure::FillStart;
        check(f.device.cache().contains({0,0,0,0,0,0})==late,"closure split at SRAM wait");
        auto old=f.send(f.tx(Op::Read));
        f.run();
        check(f.rr(old).data==DataToken{100} && f.rr(miss).data==DataToken{101},"saved bytes survive replacement");
        check(f.device.statistics().reserved_hits==unsigned(late),"hit during grant wait");
        if(late)check(f.count("fill-wait")==1 && f.count("sram-read-grant")==1 &&
                      f.moment("fill-wait")==f.moment("sram-read-grant"),"blocked fill lends port to its pinned reader");
    }
}

void sram_invalidation() {
    for(auto mode:{CacheAllocation::EarlyEviction,CacheAllocation::EarlyReservation,CacheAllocation::LateAllocation}) {
        auto c=finite_sram();
        c.raw_pages_per_bank=1;c.cache_allocation=mode;
        c.sram.fill_quantum_bytes=256;c.sram.miss_return="readback";
        Fixture f(c);f.warm({1,0,0,0});
        auto r=f.send(f.tx(Op::Read,{1,0,0,0}));
        while(!f.count("sram-segment-complete"))check(f.events.run_next(),"partial SRAM fill");
        f.device.declare_discardable(0,0);f.device.declare_discardable(0,1);
        check(f.device.quiesce_pair(0,0,1) && f.device.commit_swap(0,0,1)==RemapResult::Applied,"invalidate mid-fill");
        f.run();
        check(f.rr(r).data==DataToken{100} && !f.device.cache().contains({1,0,0,0,0,0}),
              "pinned readback survives, invalidated tag stays hidden");
    }
}

void sram_fairness() {
    for(auto scheduler:{"fcfs","round_robin","read_first","fill_first"}) {
        auto c=finite_sram();
        c.sram.fill_quantum_bytes=256;c.sram.max_consecutive=2;c.sram.scheduler=scheduler;
        Fixture f(c);
        const LogicalBlockKey other{0,0,1,0};
        f.warm();f.warm(other);
        f.send(f.tx(Op::Read));f.run();f.trace.clear();
        f.send(f.tx(Op::Read,other));
        while(!f.count("fill-start"))check(f.events.run_next(),"reach segment");
        for(int i=0;i<10;++i)f.send(f.tx(Op::Read));
        f.run();
        const auto& p=f.device.statistics().sram_pools.at({0,0});
        check(p.read.grants==10 && p.write.grants==32 && p.delayed_segments,"both queues progress");
        if(c.sram.scheduler=="read_first")check(p.write.forced,"protect writers");
        if(c.sram.scheduler=="fill_first")check(p.read.forced,"protect readers");
        if(c.sram.scheduler=="round_robin")check(p.read.contested==10,"alternate busy directions");
    }
}

void sram_buffer() {
    std::uint64_t wait_at_start=0;
    for(auto release:{EccBufferRelease::FillStart,EccBufferRelease::FillComplete}) {
        auto c=buffered_link();
        c.read_dispatch.wait=Tick{0};
        c.sram.mode="separate";c.sram.scope="host_channel";
        c.sram.read_bandwidth_bytes_per_second=10000000;
        c.sram.write_bandwidth_bytes_per_second=1000000000;
        c.ecc_buffer.release=release;
        Fixture f(c); f.warm({},2);f.warm({0,0,1,0});
        f.send(f.tx(Op::Read));f.run();f.trace.clear();
        f.send(f.tx(Op::Read));
        f.send(f.tx(Op::Read,{0,0,1,0}));
        f.send(f.tx(Op::Read,{},1));
        f.run();
        const auto& s=f.device.statistics();
        check(f.moment("fill-start")<f.moment("sram-read-complete"),"independent write port");
        const auto& p=s.sram_pools.at({0,0});
        check((p.write.wait_ps>0)==(release==EccBufferRelease::FillStart),"backpressure moves to write queue");
        // One page is reserved before transfer, so even FillStart includes
        // upstream wait for the first transfer and decode.
        const auto wait=s.ecc_buffers.at({0,0}).buffer_wait_ps;
        if(release==EccBufferRelease::FillStart)wait_at_start=wait;
        else check(wait_at_start>0 && wait==wait_at_start+4096000+c.cache_fill_latency.value,
                   "FillComplete adds the entire write and tail to ECC backpressure");
    }
}

void ecc_buffer_capacity() {
    for(auto release:{EccBufferRelease::FillStart,EccBufferRelease::FillComplete})
    for(bool unlimited:{false,true}) {
        auto c=buffered_link();
        c.ecc_buffer.release=release;
        if(unlimited) {c.ecc_buffer.mode=EccBufferMode::Unlimited;c.ecc_buffer.pages_per_pool=0;}
        c.read_dispatch.threshold=4;
        auto f=tsv_fixture(c);
        for(unsigned j=0;j<4;++j) f.warm({0,j/2,j%2,0});
        f.trace.clear();
        for(unsigned j=0;j<4;++j) f.send(f.tx(Op::Read,{0,j/2,j%2,0}));
        f.run();
        const auto& s=f.device.statistics();
        const auto& b=s.ecc_buffers.at({0,0});
        const auto hold=256000u+20000+600000+(release==EccBufferRelease::FillStart?0:40000);
        check(b.released==4 && b.peak_reserved==(unlimited?4:1) && b.peak_occupied==(unlimited?4:1),
              "atomic reservation on competing links");
        check(!b.reserved && !b.occupied && b.reserved_page_ps==4*hold && b.holding_time_ps==4*hold &&
              b.occupied_page_ps==4*(hold-276000),"separate reserved and occupied integrals");
        check(b.full_time_ps==(unlimited?0:4*hold) && b.buffer_wait_ps==(unlimited?0:6*hold) &&
              b.buffer_wait_pages==(unlimited?0:3),"one credit exact queue");
        std::uint64_t wires=0;
        for(const auto& item:s.core_links) wires+=item.second.wait_ps;
        check(wires==(unlimited?512000u:0u) && s.downstream_hold_ps==4*276000+wires+b.buffer_wait_ps,
              "capacity stalls excluded from serialization wait");
    }
}

void ecc_buffer_handoff() {
    for(auto release:{BankRelease::FillComplete,BankRelease::RawBufferHandoff,BankRelease::EccBufferHandoff}) {
        auto c=buffered_link();
        c.bank_release=release;
        c.ecc_buffer.pages_per_pool=2;
        c.read_dispatch.threshold=3;
        c.raw_pages_per_bank=1;
        c.cache_allocation=CacheAllocation::LateAllocation;
        Fixture f(c);
        f.warm({},2);
        f.trace.clear();
        auto a=f.send(f.tx(Op::Read)),b=f.send(f.tx(Op::Read,{},1)),again=f.send(f.tx(Op::Read));
        f.run();
        check(f.rr(a).data==DataToken{100} && f.rr(again).data==DataToken{100} &&
              f.rr(b).data==DataToken{101} && f.count("sense-issue")==2,"same-page miss waits for fill");
        std::vector<Tick> issued;
        for(auto& e:f.trace) if(e.action=="sense-issue") issued.push_back(e.at);
        const auto handoff=f.moment("ecc-buffer-arrived");
        check(f.count("raw-buffer-released")==2 && f.moment("raw-buffer-released")==handoff,"Raw returned once");
        check(issued.back()==(release==BankRelease::FillComplete?f.moment("cache-fill"):handoff),
              "next Sense respects both Bank and Raw");
        const auto hold=release==BankRelease::FillComplete?916000u:
                        release==BankRelease::RawBufferHandoff?0u:276000u;
        check(f.device.statistics().downstream_hold_ps==2*hold,"Bank hold boundary");
    }
}

ExecutionConfiguration protection_config() {
    ExecutionConfiguration c;
    c.ecc_fault.mode="scripted";c.ecc_fault.script="ecc_faults.csv";
    c.read_retry.mode="host_managed";c.read_retry.page_protection="bounded_wait";
    return c;
}
void protection_credit() {
    Fixture f(protection_config(),1);f.warm();
    const auto first=f.send(f.tx(Op::Read));
    f.send(f.tx(Op::Read,{0,0,0,0},0,1));
    while(!f.replies.count(first)) f.events.run_next();
    auto a=f.tx(Op::Read);a.command.retry_stage=5;
    f.send(a);f.run();
    check(f.rr(first).status==ReadStatus::RetryRequired &&
          f.device.statistics().protection_credit_exits>0,"full Credit breaks protection");
}
void protection_timeout() {
    auto c=protection_config();c.read_retry.protection_timeout=Tick{2000000};
    Fixture f(c);f.warm();
    auto a=f.send(f.tx(Op::Read));
    auto b=f.send(f.tx(Op::Read,{0,0,0,0},0,1));
    f.run();
    const auto& d=f.device.statistics();
    check(f.rr(a).status==ReadStatus::RetryRequired && f.rr(b).status==ReadStatus::RetryRequired &&
          d.protection_timeouts==2 && d.protection_duration_ps==4000000 &&
          d.protection_waiters==1,"missing retry cannot stall page forever");
}
void protection_overwrite() {
    Fixture f(protection_config());f.warm();
    auto a=f.send(f.tx(Op::Read));
    while(!f.replies.count(a)) f.events.run_next();
    const auto w=f.write();f.run();
    const auto& d=f.device.statistics();
    check(f.wr(w).status==WriteStatus::Success && d.protection_invalidations==1 &&
          !d.protection_timeouts,"overwrite cancels old protection");
}
void protection_independent() {
    Fixture f(protection_config());f.warm({0,0,0,0},4);
    f.send(f.tx(Op::Read));
    f.send(f.tx(Op::Read,{0,0,0,0},0,1));
    auto other=f.send(f.tx(Op::Read,{0,0,0,0},3));
    f.run();
    check(f.rr(other).status==ReadStatus::Success &&
          f.replies.at(other).at<f.moment("protection-timeout"),"unrelated same-bank miss proceeds");
}
void sram_egress() {
    auto c=finite_sram();
    c.buffers.egress={1,64};
    c.ucie.overhead.response_fixed_latency=Tick{1000000};
    c.sram.miss_return="readback";
    Fixture f(c);
    auto empty=f.send(f.tx(Op::Read));f.run();
    check(f.rr(empty).status==ReadStatus::UnwrittenPage && f.device.statistics().sram_pools.empty(),
          "no SRAM service for an unwritten page");
    f.warm();f.send(f.tx(Op::Read));f.run();f.trace.clear();
    for(int i=0;i<8;++i)f.send(f.tx(Op::Read));
    while(f.count("sram-read-complete")<8)check(f.events.run_next(),"read port clears before egress");
    const auto a=f.device.activity();
    check(!a.sram_busy && a.protected_cache_slots && !a.drained(),"saved results hold pins, not ports");
    f.run();
}
void ecc_retry_resources() {
    for(bool finite:{false,true})
    for(auto release:{BankRelease::FillComplete,BankRelease::RawBufferHandoff,BankRelease::EccBufferHandoff})
    for(auto allocation:{CacheAllocation::EarlyEviction,CacheAllocation::EarlyReservation,CacheAllocation::LateAllocation})
    for(auto end:{EccBufferRelease::FillStart,EccBufferRelease::FillComplete}) {
        auto c=buffered_link();
        c.ecc_fault.mode="scripted";c.ecc_fault.script="ecc_faults.csv";
        if(finite) {
            c.sram=finite_sram().sram;
            c.sram.miss_return="readback";c.sram.fill_quantum_bytes=256;
        }
        c.core_command_link=command_profile().core_command_link;
        c.core_link.organization=CoreOrganization::Shared;
        c.tsv={TsvMode::Grouped,TsvScope::CommandAndData,TransferScheduler::RoundRobin};
        c.bank_release=release;c.ecc_buffer.release=end;
        c.raw_pages_per_bank=2;c.cache_allocation=allocation;c.read_dispatch.threshold=3;
        c.read_retry.retry_setup=Tick{20000};
        Fixture f(c,256,Tick{10000000},std::make_unique<FcfsNandPolicy>(),std::make_unique<FifoUciePolicy>(),2,2,1);
        f.warm({},3);
        auto a=f.send(f.tx(Op::Read)),b=f.send(f.tx(Op::Read,{},1)),again=f.send(f.tx(Op::Read));
        f.run();
        check(f.rr(a).data==DataToken{100} && f.rr(again).data==DataToken{100} &&
              !f.rr(b).data && f.rr(b).status==ReadStatus::RefreshRequired,"shared page and failed page");
        const auto& d=f.device.statistics();
        if(finite)check(d.sram_pools.at({0,0}).write.bytes==4096 &&
                        d.sram_pools.at({0,0}).read.bytes==128,"failed attempts never enter SRAM");
        check(d.senses==4 && d.cache_hits==1 && d.fills_completed==1 && d.ecc_buffers.at({0,0}).released==4,
              "retry does not bypass wire or leak a slot");
    }
}
void ecc_retry_victims() {
    for(auto closure:{HitClosure::Allocation,HitClosure::SenseComplete,HitClosure::TransferStart,
                      HitClosure::DataReady,HitClosure::FillStart}) {
        auto c=buffered_link();c.bank_cache_pages_per_bank=1;
        c.allocation_timing=AllocationTiming::SenseStart;c.victim_hit_closure=closure;
        c.ecc_fault.mode="scripted";c.ecc_fault.script="ecc_faults.csv";
        Fixture f(c);f.warm({},4);
        f.send(f.tx(Op::Read,{},3));f.run();
        auto bad=f.send(f.tx(Op::Read,{},1));f.run();
        auto old=f.send(f.tx(Op::Read,{},3));f.run();
        const bool kept=closure==HitClosure::DataReady || closure==HitClosure::FillStart;
        check(!f.rr(bad).data && f.rr(old).data==DataToken{103} &&
              f.device.statistics().cache_hits==kept && f.device.statistics().preserved_victims==kept,
              "only open victims survive");
    }
}
void ecc_buffer_pinned() {
    for(auto release:{EccBufferRelease::FillStart,EccBufferRelease::FillComplete}) {
        auto c=buffered_link();
        c.cache_allocation=CacheAllocation::LateAllocation;
        c.raw_pages_per_bank=1;
        c.bank_cache_pages_per_bank=1;
        c.read_dispatch.wait=Tick{0};
        c.ecc_buffer.release=release;
        c.media_timing.cache_access=Tick{2000000};
        Fixture f(c);
        f.warm({},3); f.warm({1,0,0,0});
        f.send(f.tx(Op::Read)); f.run(); f.trace.clear();
        const auto hit=f.send(f.tx(Op::Read));
        const auto miss=f.send(f.tx(Op::Read,{},1));
        const auto other=f.send(f.tx(Op::Read,{1,0,0,0}));
        while(!f.count("fill-wait")) check(f.events.run_next(),"reach busy cache");
        const auto activity=f.device.activity();
        check(activity.ecc_reserved && activity.ecc_occupied && !activity.raw_reserved &&
              !activity.bank_operations && !activity.drained(),"decoded page still held, no Raw or Bank");
        const auto next=f.send(f.tx(Op::Read,{},2));
        f.run();
        check(f.rr(hit).data==DataToken{100} && f.rr(miss).data==DataToken{101} &&
              f.rr(other).data==DataToken{100} && f.rr(next).data==DataToken{102},"data ownership across stalls");
        const auto& pools=f.device.statistics().ecc_buffers;
        check(pools.at({1,0}).buffer_wait_ps==0 && pools.at({0,0}).buffer_wait_ps>0,"Host pool isolation");
        const auto id=std::find_if(f.trace.begin(),f.trace.end(),[](const Logged& e){
            return e.action=="fill-wait";
        })->identity;
        const auto returned=f.moment("ecc-buffer-released",id);
        check(f.moment("fill-wait",id)<returned && returned==f.moment(
              release==EccBufferRelease::FillStart?"fill-start":"cache-fill",id),"real slot handoff");
    }
}

void ecc_buffer_wires() {
    for(bool shared:{false,true}) for(bool grouped:{false,true})
    for(auto scope:{EccScope::CoreChannel,EccScope::HostChannel,EccScope::TsvGroup})
    for(auto arb:{CoreArbitration::RoundRobin,CoreArbitration::DataFirst,CoreArbitration::CommandFirst}) {
        if(!grouped && scope==EccScope::TsvGroup) continue;
        auto c=buffered_link();
        c.core_command_link=command_profile().core_command_link;
        c.ecc_buffer.scope=scope;
        c.ecc.mode=EccMode::EnginePool;
        c.ecc.initiation_interval=Tick{400000};
        c.read_dispatch.threshold=4;
        if(shared) c.core_link={CoreOrganization::Shared,arb};
        if(grouped) c.tsv={TsvMode::Grouped,TsvScope::CommandAndData,TransferScheduler::RoundRobin};
        auto f=tsv_fixture(c);
        for(unsigned j=0;j<4;++j) f.warm({0,j/2,j%2,0},4);
        f.trace.clear();
        for(unsigned page=0;page<4;++page) for(unsigned j=0;j<4;++j)
            f.send(f.tx(Op::Read,{0,j/2,j%2,0},page));
        f.run();
        const auto& s=f.device.statistics();
        check(s.senses==16 && s.fills_completed==16 && f.count("ecc-buffer-released")==16,"lossless wake");
        std::uint64_t blocked=0,wire=0;
        for(auto& e:s.ecc_buffers) {
            check(e.second.peak_reserved==1 && !e.second.reserved,"bounded storage");
            blocked+=e.second.buffer_wait_ps;
        }
        for(auto& e:s.core_links) wire+=e.second.wait_ps;
        check(blocked>0 && s.downstream_hold_ps==16*276000+blocked+wire,"wire and buffer wait conservation");
        if(grouped && scope==EccScope::CoreChannel) {
            std::vector<Logged> wins;
            for(auto& e:f.trace) if(e.action=="transfer-start") wins.push_back(e);
            check(wins[0].target->die!=wins[1].target->die &&
                  wins[1].at<f.moment("ecc-buffer-released"),"free source bypasses blocked source");
        }
    }
}

void ecc_modes() {
    for(auto mode:{EccMode::Ideal,EccMode::FixedDelay,EccMode::EnginePool}) {
        auto c=shared_link();
        c.ecc.mode=mode;
        if(mode!=EccMode::Ideal) c.ecc.latency=Tick{80000};
        if(mode==EccMode::EnginePool) c.ecc.initiation_interval=Tick{20000};
        c.raw_pages_per_bank=1;
        c.bank_release=BankRelease::RawBufferHandoff;
        c.cache_allocation=CacheAllocation::LateAllocation;
        auto f=tsv_fixture(c);
        f.warm();f.trace.clear();
        auto a=f.send(f.tx(Op::Read)),b=f.send(f.tx(Op::Read));
        f.run();
        check(f.rr(a).data==DataToken{100} && f.rr(b).data==DataToken{100},"duplicate read data");
        check(f.moment("data-ready").value-f.moment("transfer-finish").value==20000+c.ecc.latency.value,
              "propagation precedes decode");
        check(f.moment("cache-fill").value-f.moment("data-ready").value==40000,"independent fill latency");
        const auto& s=f.device.statistics();
        check(s.senses==1 && s.ecc_decodes==(mode==EccMode::Ideal?0u:1u) &&
              s.ecc_service_ps==c.ecc.latency.value,"once per physical page");
        if(mode==EccMode::Ideal) for(const auto& e:f.trace) check(e.action.find("ecc-")!=0,"ideal bypass");
    }
}

void ecc_pool() {
    for(unsigned engines:{1u,2u}) for(unsigned ii:{20000u,80000u})
    for(auto scope:{EccScope::HostChannel,EccScope::CoreChannel})
    for(auto policy:{TransferScheduler::Fcfs,TransferScheduler::RoundRobin}) {
        ExecutionConfiguration c;
        c.read_dispatch.threshold=4;
        c.read_dispatch.wait=Tick{1000000};
        c.ecc={EccMode::EnginePool,scope,engines,Tick{80000},Tick{ii},policy};
        auto f=tsv_fixture(c);
        for(unsigned j=0;j<4;++j) f.warm({0,j/2,j%2,0});
        f.trace.clear();
        for(unsigned j=0;j<4;++j) f.send(f.tx(Op::Read,{0,j/2,j%2,0}));
        f.run();
        const auto& s=f.device.statistics();
        const unsigned n=scope==EccScope::HostChannel?4:2;
        check(s.ecc_pools.size()==4/n && s.ecc_decodes==4,"pool scope");
        unsigned sum=0;
        for(unsigned j=0;j<n;++j) sum+=ii*(j/engines);
        for(auto& entry:s.ecc_pools) {
            const auto& x=entry.second;
            check(x.starts==n && x.completed==n && x.peak_pending==n,"one decode per page");
            check(x.wait_ps==sum && x.max_wait_ps==ii*((n-1)/engines),"exact engine queue wait");
            check(x.issue_busy_ps==n*ii && x.service_ps==n*80000 &&
                  x.peak_inflight==std::min(n,engines*(80000/ii)),"pipeline overlap");
        }
        auto first=f.moment("ecc-ready").value;
        std::uint64_t last=0;
        for(auto& e:f.trace) if(e.action=="cache-fill") last=e.at.value;
        check(last-first==80000+ii*((n-1)/engines),"last fill");
        if(policy==TransferScheduler::Fcfs)
            std::cout<<"pools="<<4/n<<" engines="<<engines<<" II_ps="<<ii
                     <<" wait_sum_ps="<<sum*(4/n)<<" final_fill_ps="<<last-first<<"\n";
    }
}

void ecc_sharing() {
    // Same two decoders in both designs. Concentrate the burst on one Die,
    // then spread it across both Dies without changing Bank count or timing.
    for(bool skew:{false,true}) for(bool shared:{false,true}) {
        ExecutionConfiguration c;
        c.read_dispatch.threshold=4;
        c.read_dispatch.wait=Tick{1000000};
        c.ecc={EccMode::EnginePool,shared?EccScope::HostChannel:EccScope::CoreChannel,
               shared?2u:1u,Tick{80000},Tick{20000},TransferScheduler::Fcfs};
        Fixture f(c,256,Tick{10000000},std::make_unique<FcfsNandPolicy>(),
                  std::make_unique<FifoUciePolicy>(),2,4);
        for(unsigned j=0;j<4;++j) f.warm({0,skew?0u:j/2,j,0});
        f.trace.clear();
        for(unsigned j=0;j<4;++j) f.send(f.tx(Op::Read,{0,skew?0u:j/2,j,0}));
        f.run();
        std::uint64_t wait=0,last=0;
        for(const auto& entry:f.device.statistics().ecc_pools) wait+=entry.second.wait_ps;
        for(const auto& e:f.trace) if(e.action=="cache-fill") last=e.at.value;
        const auto elapsed=last-f.moment("ecc-ready").value;
        check(wait==(skew&&!shared?120000u:40000u) && elapsed==(skew&&!shared?140000u:100000u),
              "pooling under asymmetric load");
        std::cout<<"skew="<<skew<<" shared="<<shared<<" wait_sum_ps="<<wait<<" final_fill_ps="<<elapsed<<"\n";
    }
}

void ecc_order() {
    for(auto policy:{TransferScheduler::Fcfs,TransferScheduler::RoundRobin}) {
        ExecutionConfiguration c;
        c.read_dispatch.wait=Tick{0};
        c.ecc={EccMode::EnginePool,EccScope::HostChannel,1,Tick{200000},Tick{200000},policy};
        c.raw_pages_per_bank=1;
        c.bank_release=BankRelease::RawBufferHandoff;
        auto f=tsv_fixture(c);
        for(unsigned j=0;j<4;++j) f.warm({0,j/2,j%2,0},2);
        f.warm({1,0,0,0});
        f.trace.clear();
        for(unsigned j:{0u,3u,2u,1u}) f.send(f.tx(Op::Read,{0,j/2,j%2,0}));
        f.send(f.tx(Op::Read,{1,0,0,0}));
        f.send(f.tx(Op::Read,{0,1,1,0},1));
        f.run();
        std::string order;
        for(auto& e:f.trace) if(e.channel==0 && e.action=="ecc-start")
            order+=char('0'+2*e.target->die+e.target->bank);
        check(order==(policy==TransferScheduler::Fcfs?"03213":"01233"),"ECC round robin across Banks");
        const auto& s=f.device.statistics();
        check(s.raw_full_checks && s.peak_raw_reserved_per_bank==1 && s.ecc_decodes==6 &&
              s.ecc_pools.at({1,0}).wait_ps==0,"Raw backpressure and independent Host channels");
    }
}

void ecc_tsv() {
    auto c=shared_link();
    c.tsv.mode=TsvMode::Grouped;
    c.ecc={EccMode::EnginePool,EccScope::TsvGroup,1,Tick{600000},Tick{400000},TransferScheduler::Fcfs};
    auto f=tsv_fixture(c);
    f.warm(); f.warm({0,1,0,0});
    f.trace.clear();
    f.send(f.tx(Op::Read)); f.send(f.tx(Op::Read,{0,1,0,0})); f.run();
    const auto& s=f.device.statistics();
    check(s.ecc_pools.size()==1 && s.ecc_pools.at({0,0}).wait_ps==144000,"grouped decoder queue");
    check(s.tsv_groups.at({0,0}).data.busy_ps==512000,"decoder does not hold TSV");
}

void tsv_data() {
    for(auto policy:{TransferScheduler::Fcfs,TransferScheduler::RoundRobin}) {
        auto c=shared_link();
        c.tsv={TsvMode::Grouped,TsvScope::DataOnly,policy};
        c.read_dispatch.threshold=4;
        auto f=tsv_fixture(c);
        for(unsigned i=0;i<4;++i) f.warm({0,i/2,i%2,0});
        f.trace.clear();
        for(unsigned i=0;i<4;++i) f.send(f.tx(Op::Read,{0,i/2,i%2,0}));
        f.run();
        const auto& s=f.device.statistics().tsv_groups.at({0,0});
        check(s.data.grants==4 && s.data.busy_ps==1024000 && !s.command.grants,"one serialization per page");
        check(s.data_bytes.at(0)==8192 && s.data_bytes.at(1)==8192 &&
              s.data.peak_channels==2 && s.data.contested>0,"per-source TSV traffic");
        std::string order;
        for(const auto& e:f.trace) if(e.action=="transfer-start") order+=char('0'+e.target->die);
        check(order==(policy==TransferScheduler::Fcfs?"0011":"0101"),"TSV class-local source policy");
        check(s.data.own_data_ps==512000 && s.data.other_data_ps==1024000,"cross-source queue integral");
    }
}
void tsv_identity() {
    for(bool combined:{false,true}) {
        auto c=command_profile();
        if(combined) c.core_link.organization=CoreOrganization::Shared;
        auto ref=tsv_fixture(c,2);
        c.tsv={TsvMode::Grouped,TsvScope::CommandAndData,TransferScheduler::RoundRobin};
        auto test=tsv_fixture(c,2);
        for(auto* f:{&ref,&test}) {
            for(unsigned i=0;i<4;++i) f->warm({0,i/2,i%2,0},2);
            for(unsigned i=0;i<16;++i) f->send(f->tx(Op::Read,{0,i%2,i/2%2,0},i/4%2));
            f->run();
        }
        check(ref.trace.size()==test.trace.size() && ref.delivery_order==test.delivery_order,"identity delivery");
        for(std::size_t i=0;i<ref.trace.size();++i) {
            const auto& a=ref.trace[i];const auto& b=test.trace[i];
            check(a.at==b.at && a.action==b.action && a.identity==b.identity && a.channel==b.channel,
                  "identity topology must preserve event order");
        }
        for(const auto& item:test.device.statistics().tsv_groups) {
            const auto& s=item.second;
            check(!s.command.other_command_ps && !s.data.other_data_ps &&
                  !s.command.other_data_ps && !s.data.other_command_ps,"identity has no cross-source waits");
        }
    }
}
void tsv_commands() {
    for(bool combined:{false,true}) for(auto policy:{TransferScheduler::Fcfs,TransferScheduler::RoundRobin}) {
        auto c=command_profile();
        c.tsv={TsvMode::Grouped,TsvScope::CommandAndData,policy};
        if(combined) c.core_link.organization=CoreOrganization::Shared;
        c.read_dispatch.threshold=4;
        c.core_command_link.sense_occupancy=Tick{100000};
        c.media_timing.sense=Tick{80000};
        auto f=tsv_fixture(c);
        for(unsigned i=0;i<4;++i) f.warm({0,i/2,i%2,0});
        f.trace.clear();
        for(unsigned i=0;i<4;++i) f.send(f.tx(Op::Read,{0,i/2,i%2,0}));
        f.run();
        const auto& s=f.device.statistics().tsv_groups.at({0,0});
        check(s.command.grants==12 && s.command.busy_ps==496000 && s.data.busy_ps==1024000,
              "automatic erase, program, sense and page service");
        std::string cmds;
        for(const auto& e:f.trace) if(e.action=="command-grant") cmds+=char('0'+e.target->die);
        check(cmds==(policy==TransferScheduler::Fcfs?"0011":"0101"),"command source choice");
        check(s.command.other_command_ps>0 && s.data.other_data_ps>0,"cross-core waits");
        const auto cross=s.command.other_data_ps+s.data.other_command_ps;
        check(combined?cross>0:cross==0,"only combined wires block other classes");
    }
}
void tsv_partial() {
    auto c=command_profile();
    c.core_link={CoreOrganization::Shared,CoreArbitration::CommandFirst};
    c.tsv={TsvMode::Grouped,TsvScope::CommandAndData,TransferScheduler::RoundRobin};
    c.read_dispatch.wait=Tick{0};
    auto f=tsv_fixture(c);
    f.warm();f.warm({0,1,0,0});f.trace.clear();
    f.send(f.tx(Op::Read));
    while(!f.count("transfer-start")) check(f.events.run_next(),"TSV page started");
    f.send(f.tx(Op::Read,{0,1,0,0}));
    f.run();
    const auto& s=f.device.statistics().tsv_groups.at({0,0}).command;
    const auto end=f.moment("transfer-finish");
    const auto wait=end.value-f.moment("accepted",f.serial).value;
    check(wait && wait<256000 && s.other_data_ps==wait && !s.own_data_ps,"only residual peer service blocks");
    for(const auto& e:f.trace) if(e.action=="command-grant" && e.target->die==1)
        check(e.at==end,"no preemption or extra TSV delay");
}
void tsv_backpressure() {
    auto c=shared_link();
    c.tsv.mode=TsvMode::Grouped;
    c.raw_pages_per_bank=1;
    c.bank_release=BankRelease::RawBufferHandoff;
    c.read_dispatch.threshold=2;
    auto f=tsv_fixture(c);
    for(auto host:{0u,1u}) for(auto die:{0u,1u}) f.warm({host,die,0,0},2);
    f.trace.clear();
    for(auto page:{0u,1u}) for(auto host:{0u,1u}) for(auto die:{0u,1u})
        f.send(f.tx(Op::Read,{host,die,0,0},page));
    f.run();
    const auto& stats=f.device.statistics();
    check(stats.tsv_groups.size()==2 && stats.raw_full_checks && stats.peak_raw_reserved_per_bank==1,
          "raw buffer backpressure across TSV wait");
    std::vector<Tick> first;
    for(auto& e:f.trace) if(e.action=="transfer-start") first.push_back(e.at);
    check(first.size()==8 && first[1].value<first[0].value+256000,"different Host channels overlap");
}
void program_timing() {
    for(auto mode:{CoreLinkMode::Ideal,CoreLinkMode::FixedDelay,CoreLinkMode::SharedLink}) {
        auto c=command_profile();
        c.program_data_link.mode=mode;
        if(mode==CoreLinkMode::FixedDelay)c.program_data_link.transfer=Tick{512000};
        c.core_data_link.bandwidth_bytes_per_second=8000000000ULL;
        Fixture f(c,256,Tick{50000});
        const auto id=f.write();
        if(mode!=CoreLinkMode::Ideal) {
            while(!f.count("program-data-ready"))check(f.events.run_next(),"reach data ready");
            const auto a=f.device.activity();
            check(a.pending_program_data==1 && a.pending_dlus==1 && a.bank_operations==1 &&
                  a.outstanding==1 && !a.drained() && f.replies.empty(),"queued DLU still owned");
            const auto read=f.send(f.tx(Op::Read));
            f.run();
            check(f.rr(read).data==DataToken{17} && !f.device.statistics().senses,"pending read forwarding");
        } else f.run();
        const auto delta=f.moment("program-issue").value-f.moment("erase-finish").value-33000;
        const auto& s=f.device.statistics();
        check(delta==(mode==CoreLinkMode::Ideal?0u:mode==CoreLinkMode::FixedDelay?512000u:532000u),
              "one page, single command, one tail");
        check(f.wr(id).status==WriteStatus::Success && f.moment("program-finish")<f.replies.at(id).at &&
              s.programs==1 && s.erases==1,"no assembly timeout or premature response");
        if(mode==CoreLinkMode::Ideal) check(s.program_links.empty(),"default bypass");
        else {
            auto& p=s.program_links.at({0,0});
            check(p.bytes==4096 && p.busy_ps==(mode==CoreLinkMode::SharedLink?512000u:0u),"fixed vs shared");
        }
        std::cout<<"mode="<<unsigned(mode)<<" added_ps="<<delta<<"\n";
    }
}
void program_parallel() {
    for(bool grouped:{false,true})for(bool shared:{false,true}) {
        auto c=command_profile();
        c.program_data_link.mode=CoreLinkMode::SharedLink;
        if(grouped)c.tsv={TsvMode::Grouped,shared?TsvScope::CommandAndData:TsvScope::DataOnly,TransferScheduler::RoundRobin};
        if(shared)c.core_link={CoreOrganization::Shared,CoreArbitration::RoundRobin};
        auto f=tsv_fixture(c,grouped?1:0);
        f.write();f.write({0,1,1,0});f.run();
        std::vector<Tick> grants;
        for(auto& e:f.trace)if(e.action=="program-data-grant")grants.push_back(e.at);
        // Host ingress serializes the two writes. With a combined TSV the
        // second command also waits behind the first payload (13 + 20 ns).
        const auto ingress=f.moment("accepted",2).value-f.moment("accepted",1).value;
        const auto expected=grouped?(shared?289000u:256000u):ingress;
        check(grants.size()==2 && grants[1].value-grants[0].value==expected,"TSV scope");
        const auto& s=f.device.statistics();
        check(s.programs==2 && s.program_links.size()==2 && s.core_links.empty(),"two independent targets");
        if(grouped)check(s.tsv_groups.at({0,0}).data.busy_ps==512000,"one charge per page");
        std::cout<<"grouped="<<grouped<<" shared="<<shared<<" gap_ps="<<grants[1].value-grants[0].value<<"\n";
    }
}
void program_ecc_bypass() {
    for(bool grouped:{false,true})for(bool shared:{false,true})
    for(auto policy:{TransferScheduler::Fcfs,TransferScheduler::RoundRobin}) {
        auto c=buffered_link();
        c.core_command_link=command_profile().core_command_link;
        c.program_data_link.mode=CoreLinkMode::SharedLink;
        c.core_data_link.scheduler=policy;
        c.ecc.latency=Tick{8000000};
        c.read_dispatch.wait=Tick{0};
        if(grouped)c.tsv={TsvMode::Grouped,TsvScope::CommandAndData,TransferScheduler::RoundRobin};
        if(shared)c.core_link={CoreOrganization::Shared,CoreArbitration::RoundRobin};
        // Bank 2 is independent of both read fills but shares their logical link.
        Fixture f(c,256,Tick{10000000},std::make_unique<FcfsNandPolicy>(),
                  std::make_unique<FifoUciePolicy>(),2,4,grouped?1:0);
        f.warm({0,0,2,0});f.warm();f.warm({0,0,1,0});f.warm({0,1,0,0});
        f.trace.clear();
        auto a=f.send(f.tx(Op::Read));
        auto b=f.send(f.tx(Op::Read,{0,0,1,0}));
        while(!f.count("ecc-buffer-blocked"))check(f.events.run_next(),"second read blocked");
        auto w=f.write({0,0,2,0},1);
        auto other=f.write({0,1,0,0},1);
        f.run();
        check(f.rr(a).data==DataToken{100} && f.rr(b).data==DataToken{100} &&
              f.wr(w).status==WriteStatus::Success && f.wr(other).status==WriteStatus::Success,"both directions drain");
        check(f.count("program-data-arrived")==2 && f.count("ecc-buffer-reserved")==2,"read-only buffer");
        for(auto& e:f.trace)if(e.action=="program-data-arrived")
            check(e.at<f.moment("ecc-buffer-released"),"write bypasses stalled read");
        check(f.device.statistics().read_wait_write_ps==0,"paused read excludes payloads from eligible wait");
    }
}
void program_interference() {
    for(bool readFirst:{false,true})for(bool shared:{false,true})for(bool grouped:{false,true}) {
        auto c=command_profile();
        c.read_dispatch.wait=Tick{0};
        c.program_data_link.mode=CoreLinkMode::SharedLink;
        if(shared)c.core_link={CoreOrganization::Shared,CoreArbitration::RoundRobin};
        if(grouped)c.tsv={TsvMode::Grouped,TsvScope::CommandAndData,TransferScheduler::RoundRobin};
        auto f=tsv_fixture(c,grouped?1:0);
        const LogicalBlockKey target{0,grouped?1u:0u,1,0};
        f.warm(); f.warm(target); f.trace.clear();
        // Launch both commands before either data transfer starts. Delay Program
        // command arrival in the read-first case with an earlier Sense head start.
        if(readFirst) {
            f.send(f.tx(Op::Read));
            while(!f.count("sense-issue"))check(f.events.run_next(),"sense starts");
            f.write(target,1);
        } else {
            f.write(target,1); f.send(f.tx(Op::Read));
        }
        f.run();
        const auto& s=f.device.statistics();
        const auto rw=s.read_wait_write_ps,wr=s.write_wait_read_ps;
        check(readFirst?(wr>0 && !rw):(rw>0 && !wr),"opposite direction waiting");
        check(f.moment("program-data-serialized").value-f.moment("program-data-grant").value==256000,
              "non-preemptible write");
        std::cout<<"shared="<<shared<<" grouped="<<grouped<<" read_wait_write_ps="<<rw<<" write_wait_read_ps="<<wr<<"\n";
    }
}
void program_pending_limit() {
    auto c=shared_link();
    c.program_data_link.mode=CoreLinkMode::SharedLink;
    Fixture f(c,256,Tick{10000000},std::make_unique<FcfsNandPolicy>(),
              std::make_unique<FifoUciePolicy>(),1,2,0,1);
    const auto first=f.write();
    while(!f.count("program-data-grant"))check(f.events.run_next(),"serialization");
    const auto rejected=f.write({0,0,1,0});
    f.run();
    check(f.wr(first).status==WriteStatus::Success && f.wr(rejected).status==WriteStatus::PendingDluLimit &&
          f.count("program-data-ready")==1,"payload retains Pending, rejected page consumes no wire");
    f.warm({0,0,1,0});
    check(f.count("program-data-ready")==2,"Pending returns after retirement");
}
void program_stress() {
    unsigned runs=0;
    for(bool shared:{false,true})for(bool grouped:{false,true})
    for(auto data:{TransferScheduler::Fcfs,TransferScheduler::RoundRobin})
    for(auto source:{TransferScheduler::Fcfs,TransferScheduler::RoundRobin})
    for(auto arb:{CoreArbitration::RoundRobin,CoreArbitration::CommandFirst,CoreArbitration::DataFirst}) {
        if(!grouped && source!=TransferScheduler::Fcfs)continue;
        if(!shared && arb!=CoreArbitration::RoundRobin)continue;
        auto c=buffered_link();
        c.core_command_link=command_profile().core_command_link;
        c.program_data_link.mode=CoreLinkMode::SharedLink;
        c.core_data_link.scheduler=data;
        c.read_dispatch.wait=Tick{0};
        if(shared)c.core_link={CoreOrganization::Shared,arb};
        if(grouped)c.tsv={TsvMode::Grouped,TsvScope::CommandAndData,source};
        Fixture f(c,256,Tick{10000000},std::make_unique<FcfsNandPolicy>(),
                  std::make_unique<FifoUciePolicy>(),2,4,grouped?1:0,16);
        for(unsigned d=0;d<2;++d)for(unsigned b=0;b<2;++b) f.warm({0,d,b,0},4);
        std::vector<CommandId> writes;
        std::map<CommandId,DataToken> reads;
        for(unsigned p=0;p<4;++p)for(unsigned d=0;d<2;++d)for(unsigned b=0;b<2;++b) {
            reads.emplace(f.send(f.tx(Op::Read,{0,d,b,0},p)),DataToken{100+p});
            writes.push_back(f.write({0,d,b+2,0},p,200+p));
        }
        f.run();
        for(auto id:writes)if(f.wr(id).status!=WriteStatus::Success)
            std::cerr<<"failed id "<<id.value<<" status="<<unsigned(f.wr(id).status)<<"\n";
        for(auto id:writes)check(f.wr(id).status==WriteStatus::Success,"full mixed write");
        for(auto& e:reads)check(f.rr(e.first).data==e.second,"full mixed read");
        const auto& s=f.device.statistics();
        check(s.programs==32 && s.senses==16 && s.ecc_buffers.at({0,0}).released==16,
              "mixed workload and ECC ownership");
        std::uint64_t ww=0,rw=0,busy=0;
        for(auto& x:s.program_links){ww+=x.second.wait_ps;busy+=x.second.busy_ps;}
        for(auto& x:s.core_links){rw+=x.second.wait_ps;busy+=x.second.busy_ps;}
        check(busy==48*256000 && s.read_wait_write_ps<=rw && s.write_wait_read_ps<=ww,
              "wire occupancy and opposing service conserved");
        if(grouped)check(s.tsv_groups.at({0,0}).data.busy_ps==busy,"TSV sees both directions once");
        ++runs;
    }
    std::cout<<"mixed combinations="<<runs<<"\n";
}
void program_replay() {
    auto c=shared_link(); c.program_data_link.mode=CoreLinkMode::SharedLink;
    Fixture f(c);
    f.device.set_program_outcome([](const auto&){return ProgramOutcome::FailedUnusable;});
    auto bad=f.write();f.run();
    f.device.set_program_outcome([](const auto&){return ProgramOutcome::Success;});
    auto good=f.write({},0,55);f.run();
    auto read=f.send(f.tx(Op::Read));f.run();
    check(f.wr(bad).status==WriteStatus::ProgramFail && f.wr(good).status==WriteStatus::Success &&
          f.rr(read).data==DataToken{55} && f.device.statistics().program_links.at({0,0}).bytes==8192,
          "failed and replayed pages both transferred");
}
void command_parallel() {
    for(auto mode:{CoreLinkMode::Ideal,CoreLinkMode::FixedDelay,CoreLinkMode::SharedLink})
    for(auto links:{1u,2u}) {
        auto c=command_profile();
        if(mode!=CoreLinkMode::SharedLink) {
            c.core_command_link={};
            c.core_command_link.mode=mode;
            if(mode==CoreLinkMode::FixedDelay) c.core_command_link.sense_latency=Tick{36000};
        }
        Fixture f(c,256,Tick{10000000},std::make_unique<FcfsNandPolicy>(),std::make_unique<FifoUciePolicy>(),links);
        LogicalBlockKey b{0,1,1,0};
        f.warm(); f.warm(b); f.trace.clear();
        f.send(f.tx(Op::Read)); f.send(f.tx(Op::Read,b)); f.run();
        std::vector<std::uint64_t> starts;
        for(const auto& e:f.trace) if(e.action=="sense-issue") starts.push_back(e.at.value);
        const bool shared=mode==CoreLinkMode::SharedLink && links==1;
        check(starts.size()==2 && starts.back()-starts.front()==(shared?16000u:0u),"command arbitration scope");
        const auto& stats=f.device.statistics();
        if(mode==CoreLinkMode::Ideal) {
            check(stats.command_links.empty() && !f.count("command-grant"),"legacy path");
        } else {
            check(starts.front()==f.moment("command-grant").value+36000,"command latency");
            const auto& cmd=stats.command_links.at({0,0}).at(MediaOperationKind::Read);
            check(cmd.grants==cmd.arrivals && cmd.grants==(links==1?2u:1u) &&
                  cmd.wait_ps==(shared?16000u:0u) &&
                  cmd.busy_ps==cmd.grants*c.core_command_link.sense_occupancy.value,"command accounting");
        }
        check(stats.core_links.at({0,0}).wait_ps==(links==2?0u:shared?240000u:256000u),"independent data timing");
        std::cout<<"mode="<<unsigned(mode)<<" links="<<links<<" sense_gap_ps="<<starts.back()-starts.front()
                 <<" data_wait_ps="<<stats.core_links.at({0,0}).wait_ps<<"\n";
    }
}
void command_auto_erase() {
    auto c=command_profile();
    Fixture f(c);
    for(unsigned i=0;i<64;++i) f.send(f.tx(Op::Write,{},0,i));
    f.run();
    const auto& s=f.device.statistics();
    check(s.accepted==64 && s.delivered==64 && s.erases==1 && s.programs==1,"one internal erase, no extra Host commands");
    check(f.moment("command-grant")==f.moment("accepted") &&
          f.moment("erase-issue").value==f.moment("accepted").value+31000 &&
          f.moment("program-issue").value==f.moment("erase-finish").value+33000,
          "first fragment auto-erase and ordered program");
    check(f.moment("program-finish")<f.replies.begin()->second.at,"write response after programming");
    Fixture timeout(c,256,Tick{5000});
    auto id=timeout.send(timeout.tx(Op::Write));timeout.run();
    check(timeout.wr(id).status==WriteStatus::AssemblyTimeout && timeout.device.statistics().erases==1 &&
          !timeout.device.statistics().programs,"timeout does not cancel command in flight");
    timeout.warm();
    check(timeout.device.statistics().erases==1,"page zero retry reuses completed preparation");
}
void command_mixed() {
    auto c=command_profile();
    c.read_dispatch.wait=Tick{0};
    c.core_command_link.erase_occupancy=Tick{200000};
    Fixture f(c);f.warm();f.trace.clear();
    f.write({0,0,1,0});
    while(!f.count("command-grant")) check(f.events.run_next(),"automatic erase granted");
    auto r=f.send(f.tx(Op::Read)); f.run();
    const auto& s=f.device.statistics().command_links.at({0,0});
    check(s.at(MediaOperationKind::Read).wait_ps>0 && f.rr(r).data==DataToken{100},"sense waits for erase wire");
    check(f.moment("sense-issue")<f.moment("erase-finish"),"another Bank can sense during physical erase");
    check(s.at(MediaOperationKind::Erase).busy_ps==400000 && s.at(MediaOperationKind::Program).busy_ps==26000,
          "independent durations by type");
}
void command_pin() {
    auto c=command_profile();
    c.bank_cache_pages_per_bank=1;
    c.media_timing.cache_access=Tick{100000};
    c.read_dispatch.wait=Tick{0};
    Fixture f(c);f.warm({},2);
    f.send(f.tx(Op::Read));f.run();f.trace.clear();
    auto miss=f.send(f.tx(Op::Read,{},1));
    while(!f.count("command-grant")) check(f.events.run_next(),"command grant");
    auto old=f.send(f.tx(Op::Read));
    while(!f.device.activity().command_slot_waiters) check(f.events.run_next(),"arrival waits for pin");
    check(!f.count("sense-issue") && !f.device.activity().command_serializing,"no premature eviction");
    f.run();
    check(f.count("command-grant")==1 && f.count("cache-hit")==1 &&
          f.rr(old).data==DataToken{100} && f.rr(miss).data==DataToken{101},"old hit protected until release");
}
void command_overlap() {
    auto c=command_profile();c.read_dispatch.wait=Tick{0};
    Fixture f(c);
    LogicalBlockKey b{0,0,1,0};
    f.warm();f.warm(b);f.trace.clear();
    f.send(f.tx(Op::Read));
    while(!f.count("transfer-start")) check(f.events.run_next(),"data wire busy");
    auto id=f.send(f.tx(Op::Read,b));f.send(f.tx(Op::Read,b));f.run();
    check(f.count("command-grant")==2 && f.count("cache-hit")==1 && f.rr(id).data==DataToken{100},
          "duplicate miss rechecks cache");
    for(const auto& e:f.trace) if(e.action=="command-arrived" && e.target->bank==1)
        check(f.moment("transfer-start")<e.at && e.at<f.moment("transfer-finish"),"commands overlap data");
}
void command_independent() {
    auto c=command_profile();c.read_dispatch.wait=Tick{0};
    c.core_command_link.sense_occupancy=Tick{500000};
    Fixture f(c,256,Tick{10000000},std::make_unique<FcfsNandPolicy>(),std::make_unique<FifoUciePolicy>(),2);
    LogicalBlockKey busy{0,0,1,0},other{0,1,0,0},host{1,0,0,0};
    f.warm();f.warm(busy);f.warm(other);f.warm(host);f.trace.clear();
    for(auto b:{LogicalBlockKey{0,0,0,0},busy,other,host}) f.send(f.tx(Op::Read,b));
    f.run();
    unsigned early=0;
    for(const auto& e:f.trace) if(e.action=="command-grant" && e.at<f.moment("command-serialized")) ++early;
    check(early==3 && f.count("command-grant")==4,"busy link does not block another core or Host channel");
}
void core_parallel() {
    for(auto links:{1u,2u}) for(auto die:{0u,1u}) {
        auto c=shared_link();
        Fixture f(c,256,Tick{10000000},std::make_unique<FcfsNandPolicy>(),std::make_unique<FifoUciePolicy>(),links);
        LogicalBlockKey other{0,die,1,0};
        f.warm(); f.warm(other); f.trace.clear();
        f.send(f.tx(Op::Read)); f.send(f.tx(Op::Read,other));
        while(!f.count("fill-start")) check(f.events.run_next(),"start fill");
        check(f.device.activity().active_fills==1 && !f.device.cache().contains({0,0,0,0,0,0}),
              "incomplete page is invisible");
        f.run();
        const bool shared=links==1 || !die;
        const auto& stats=f.device.statistics();
        const auto& link=stats.core_links.at({0,0});
        check(stats.core_links.size()==(shared?1u:2u) && link.pages==(shared?2u:1u),"link grouping");
        check(link.bytes==link.pages*4096 && link.busy_ps==link.pages*256000,"serialized page accounting");
        check(link.wait_ps==(shared?256000u:0u) && link.contested_grants==unsigned(shared),
              "same tick candidates and FCFS contention");
        check(stats.fill_service_ps==80000,"fill service separate from link");
        std::vector<std::uint64_t> done;
        for(auto& e:f.trace) if(e.action=="cache-fill") done.push_back(e.at.value-f.moment("sense-finish").value);
        check(done.size()==2 && done.front()==316000 && done.back()==(shared?572000u:316000u),
              "pipeline and SRAM tail do not hold link");
    }
}
void core_arbitration() {
    for(auto mode:{TransferScheduler::Fcfs,TransferScheduler::RoundRobin}) {
        CoreDataLink link;
        link.enqueue({{0,0,0},2,Tick{0}});
        link.enqueue({{0,0,0},1,Tick{0}});
        link.enqueue({{0,1,0},3,Tick{1}});
        check(link.grant(mode).ticket==1,"ticket tie break");
        link.busy=false;
        check(link.grant(mode).ticket==(mode==TransferScheduler::Fcfs?2u:3u),"cyclic bank vs FCFS");
    }
    auto c=shared_link();
    c.core_data_link.bandwidth_bytes_per_second=3000000000ULL;
    check(c.core_data_link.serialization().value==1365334,"round duration up to ps");
    Fixture f(c);
    for(auto ch:{0u,1u}) f.warm({ch,0,0,0});
    for(auto ch:{0u,1u}) f.send(f.tx(Op::Read,{ch,0,0,0}));
    f.run();
    const auto& links=f.device.statistics().core_links;
    check(links.size()==2 && !links.at({0,0}).wait_ps && !links.at({1,0}).wait_ps,"UCIe isolation");
}
void core_closure() {
    for(auto closure:{HitClosure::Allocation,HitClosure::SenseComplete,HitClosure::TransferStart,
                      HitClosure::DataReady,HitClosure::FillStart}) {
        auto c=shared_link();
        c.victim_hit_closure=closure;
        c.read_dispatch.wait=Tick{10000};
        Fixture f(c);
        f.warm({},3); f.warm({0,1,0,0});
        for(auto p:{0u,1u}) {f.send(f.tx(Op::Read,{},p));f.run();}
        f.trace.clear();
        f.send(f.tx(Op::Read,{0,1,0,0}));
        auto miss=f.send(f.tx(Op::Read,{},2));
        auto visible=[&]{return f.device.cache().contains({0,0,0,0,0,0});};
        auto until=[&](const char* name,unsigned n) {
            while(f.count(name)<n) check(f.events.run_next(),"reach closure boundary");
        };
        until("sense-issue",2);
        check(visible()==(closure!=HitClosure::Allocation),"closure at selection");
        until("transfer-start",1);
        check(visible()==(closure>=HitClosure::TransferStart),"closure at completion");
        auto old=f.send(f.tx(Op::Read));
        until("transfer-start",2);
        check(visible()==(closure>=HitClosure::DataReady),"closure at grant");
        until("data-ready",2);
        check(!visible(),"closed before fill");
        f.run();
        check(f.rr(old).data==DataToken{100} && f.rr(miss).data==DataToken{102},"protected data");
        check(f.device.statistics().reserved_hits==unsigned(closure>=HitClosure::TransferStart),
              "hit can bypass busy link");
    }
}
void core_protection() {
    auto c=shared_link();
    c.victim_hit_closure=HitClosure::FillStart;
    c.media_timing.cache_access=Tick{500000};
    c.read_dispatch.wait=Tick{0};
    Fixture f(c); f.warm({},3);
    for(auto p:{0u,1u}) {f.send(f.tx(Op::Read,{},p));f.run();}
    f.trace.clear();
    auto miss=f.send(f.tx(Op::Read,{},2));
    while(!f.count("transfer-start")) check(f.events.run_next(),"start transfer");
    auto old=f.send(f.tx(Op::Read));
    while(!f.count("fill-wait")) check(f.events.run_next(),"old read pins victim");
    check(!f.device.cache().contains({0,0,0,0,0,0}),"close before waiting for references");
    auto subsequent=f.send(f.tx(Op::Read));
    f.run();
    check(f.rr(old).data==DataToken{100} && f.rr(subsequent).data==DataToken{100} &&
          f.rr(miss).data==DataToken{102},"no overwrite of pinned bytes");
    check(f.device.statistics().fill_waits==1 && f.device.statistics().senses==4 &&
          f.moment("cache-fill").value-f.moment("fill-start").value==40000,"one closure and delayed fill");
}
void core_backpressure() {
    auto c=shared_link();
    c.read_dispatch.wait=Tick{0};
    c.raw_pages_per_bank=2;
    c.bank_release=BankRelease::RawBufferHandoff;
    c.allocation_timing=AllocationTiming::DataReady;
    c.core_data_link.scheduler=TransferScheduler::RoundRobin;
    Fixture f(c); f.warm({},3);
    for(auto p:{0u,1u,2u}) f.send(f.tx(Op::Read,{},p));
    auto dup=f.send(f.tx(Op::Read,{},0,1));
    f.run();
    auto& s=f.device.statistics();
    check(f.rr(dup).data==DataToken{100} && s.senses==3 && s.cache_hits==1,"no duplicate sense");
    check(s.raw_full_checks && s.peak_raw_reserved_per_bank==2 && s.core_links.at({0,0}).pages==3,
          "raw capacity enforced while link busy");
}
void victim_visibility() {
    for(auto mode:{CacheAllocation::EarlyEviction,CacheAllocation::EarlyReservation}) {
        ExecutionConfiguration c;
        c.cache_allocation=mode;
        c.read_dispatch.wait=Tick{0};
        Fixture f(c);
        f.warm({},3);
        for(auto page:{0u,1u}) { f.send(f.tx(Op::Read,{},page)); f.run(); }
        auto miss=f.send(f.tx(Op::Read,{},2));
        auto old=f.send(f.tx(Op::Read));
        f.run();
        const bool reserved=mode==CacheAllocation::EarlyReservation;
        check(f.device.statistics().senses==(reserved?3u:4u),"old page visibility during sense");
        check(f.device.statistics().reserved_hits==(reserved?1u:0u),"hits on the actual victim only");
        check(f.rr(old).data==DataToken{100} && f.rr(miss).data==DataToken{102},"no cross-generation bytes");
        check(f.device.statistics().fill_waits==0,"short hit drained before overwrite");
    }
}
void victim_recency() {
    for(auto mode:{CacheAllocation::EarlyEviction,CacheAllocation::EarlyReservation}) {
        ExecutionConfiguration c;
        c.cache_allocation=mode;
        c.read_dispatch.wait=Tick{0};
        Fixture f(c);
        f.warm({},4);
        for(auto page:{0u,1u}) { f.send(f.tx(Op::Read,{},page)); f.run(); }
        f.send(f.tx(Op::Read,{},2)); // A is selected for replacement by C.
        f.send(f.tx(Op::Read,{},1)); // B is reused after C was selected.
        f.run();
        f.send(f.tx(Op::Read,{},3)); f.run();
        check(!f.device.statistics().reserved_hits,"no access to the old victim");
        check(f.device.cache().contains({0,0,0,0,1,0}) && !f.device.cache().contains({0,0,0,0,2,0}),
              "delayed installation must not promote C above B");
    }
}
void victim_handoff() {
    ExecutionConfiguration c;
    c.cache_allocation=CacheAllocation::EarlyReservation;
    c.read_dispatch.wait=Tick{0};
    c.media_timing.cache_access=Tick{250000};
    Fixture f(c);
    f.warm({},3);
    for(auto page:{0u,1u}) { f.send(f.tx(Op::Read,{},page)); f.run(); }
    f.trace.clear();
    auto miss=f.send(f.tx(Op::Read,{},2));
    auto hit=f.send(f.tx(Op::Read));
    while(!f.count("fill-wait")) check(f.events.run_next(),"old result pins closed victim");
    check(!f.device.cache().contains({0,0,0,0,0,0}),"closed victim cannot receive more hits");
    check(f.device.activity().pending_fills==1 && f.device.activity().bank_operations==1,"Bank retains blocked fill");
    auto later=f.send(f.tx(Op::Read));
    f.run();
    const auto& s=f.device.statistics();
    check(s.fill_waits==1 && s.reserved_hits==1 && s.senses==4,"later read must miss");
    check(s.fill_wait_ps>0 && f.moment("cache-fill").value==f.moment("sense-finish").value+s.fill_wait_ps,
          "wait duration counts only the interval with a closed victim");
    check(f.moment("egress-ready")==f.moment("cache-fill"),"retry at Egress handoff");
    check(f.rr(hit).data==DataToken{100} && f.rr(miss).data==DataToken{102} &&
          f.rr(later).data==DataToken{100},"preserve protected old results");
}
ExecutionConfiguration pipelined() {
    ExecutionConfiguration c;
    c.cache_allocation=CacheAllocation::LateAllocation;
    c.raw_pages_per_bank=2;
    c.bank_release=BankRelease::RawBufferHandoff;
    c.read_dispatch.wait=Tick{0};
    c.read_transfer=Tick{150000};
    return c;
}
void late_victim() {
    for(auto mode:{CacheAllocation::LateAllocation,CacheAllocation::EarlyReservation}) {
        auto c=pipelined(); c.cache_allocation=mode;
        Fixture f(c);
        f.warm({},3);
        for(auto page:{0u,1u}) { f.send(f.tx(Op::Read,{},page)); f.run(); }
        f.trace.clear();
        f.send(f.tx(Op::Read,{},2));
        f.send(f.tx(Op::Read)); // refresh page 0 after the initial selection
        f.run();
        const bool late=mode==CacheAllocation::LateAllocation;
        check(f.device.cache().contains({0,0,0,0,0,0})==late,"late choice uses refreshed LRU");
        check(f.device.cache().contains({0,0,0,0,1,0})!=late,"early reservation never retargets");
        check(f.moment("data-ready").value-f.moment("sense-finish").value==150000 &&
              f.moment("cache-fill")==f.moment("data-ready"),"separate sense and data boundaries");
    }
}
void raw_overlap() {
    for(auto release:{BankRelease::RawBufferHandoff,BankRelease::FillComplete})
    for(auto depth:{1u,2u}) {
        auto c=pipelined(); c.bank_release=release; c.raw_pages_per_bank=depth;
        Fixture f(c); f.warm({},3); f.trace.clear();
        for(auto page:{0u,1u,2u}) f.send(f.tx(Op::Read,{},page));
        f.run();
        std::vector<Tick> start;
        for(const auto& e:f.trace) if(e.action=="sense-issue") start.push_back(e.at);
        const bool overlap=depth==2 && release==BankRelease::RawBufferHandoff;
        check(start.size()==3 && start[1].value-start[0].value==(overlap?100000u:250000u),
              "only handoff with two reservations overlaps transfer");
        check(!overlap || start[2]==f.moment("cache-fill"),"full Raw Buffer wakes exactly on fill");
        const auto& s=f.device.statistics();
        check(s.peak_raw_reserved_per_bank==(overlap?2u:1u) && s.sense_completions==3 &&
              s.data_ready==3 && s.fills_completed==3,"bounded and balanced pipeline");
        check((s.raw_full_checks>0)==(release==BankRelease::RawBufferHandoff),"Raw backpressure separated from Bank busy");
    }
}
void raw_duplicate() {
    auto c=pipelined(); c.read_transfer=Tick{50000};
    Fixture f(c); f.warm({},2); f.trace.clear();
    f.send(f.tx(Op::Read));
    f.send(f.tx(Op::Read,{},1));
    auto duplicate=f.send(f.tx(Op::Read,{},0,3));
    f.run();
    check(f.device.statistics().senses==2 && f.device.statistics().cache_hits==1,"coincident miss rechecks on fill");
    check(f.moment("cache-hit")==f.moment("cache-fill") && f.rr(duplicate).data==DataToken{100},
          "duplicate wakes even while the second sense holds the Bank");
}
void raw_pressure() {
    auto c=pipelined(); c.bank_cache_pages_per_bank=1; c.media_timing.cache_access=Tick{600000};
    Fixture f(c); f.warm({},3);
    f.send(f.tx(Op::Read)); f.run(); f.trace.clear();
    auto hit=f.send(f.tx(Op::Read));
    auto first=f.send(f.tx(Op::Read,{},1));
    auto second=f.send(f.tx(Op::Read,{},2));
    while(f.count("fill-wait")<2) check(f.events.run_next(),"both transfers reach pinned slot");
    auto a=f.device.activity();
    check(a.bank_operations==0 && a.raw_reserved==2 && a.raw_occupied==2 && !a.drained(),
          "released Bank does not imply drain");
    f.run();
    check(f.device.statistics().fill_waits==2 && f.device.statistics().fill_wait_ps>0,"no retry double counting");
    check(f.rr(hit).data==DataToken{100} && f.rr(first).data==DataToken{101} &&
          f.rr(second).data==DataToken{102},"each result has protected storage");
}
void raw_remap() {
    Fixture f(pipelined());
    f.warm({1,0,0,0}); f.trace.clear();
    auto r=f.send(f.tx(Op::Read,{1,0,0,0}));
    while(!f.count("sense-finish")) check(f.events.run_next(),"reach Raw handoff");
    check(!f.device.cache().contains({1,0,0,0,0,0}),"no early visibility");
    f.device.declare_discardable(0,0); f.device.declare_discardable(0,1);
    check(f.device.quiesce_pair(0,0,1) && f.device.commit_swap(0,0,1)==RemapResult::Applied,"other channel remap");
    f.run();
    check(f.rr(r).data==DataToken{100} && !f.device.cache().contains({1,0,0,0,0,0}),
          "global invalidation preserves in-flight bytes without resurrecting tags");
}
void raw_modes() {
    for(auto mode:{CacheAllocation::EarlyEviction,CacheAllocation::EarlyReservation,CacheAllocation::LateAllocation})
    for(auto delay:{0u,100000u})
    for(auto depth:{0u,1u,2u})
    for(auto release:{BankRelease::FillComplete,BankRelease::RawBufferHandoff}) {
        if(!depth && (release==BankRelease::RawBufferHandoff || mode==CacheAllocation::LateAllocation)) continue;
        auto c=pipelined(); c.cache_allocation=mode; c.raw_pages_per_bank=depth;
        c.bank_release=release; c.read_transfer=Tick{delay}; c.buffers.egress={1,64};
        Fixture f(c); f.warm({},3); f.warm({0,0,1,0}); f.trace.clear();
        auto a=f.send(f.tx(Op::Read,{},0,0,64,0,ReadHint::Batch,7));
        auto b=f.send(f.tx(Op::Read,{},1,0,64,0,ReadHint::Batch,7));
        f.send(f.tx(Op::Read,{0,0,1,0}));
        for(unsigned i=0;i<20;++i) f.send(f.tx(Op::Read,{},i%3,i));
        f.run();
        check(f.rr(a).data==DataToken{100} && f.rr(b).data==DataToken{101} &&
              f.replies.at(a).at<f.replies.at(b).at,"ordered group survives pipeline");
        check(f.device.statistics().senses==f.device.statistics().fills_completed,"all fills settle");
        bool other_bank=false;
        for(const auto& e:f.trace) if(e.action=="sense-issue" && e.target->bank==1)
            other_bank=e.at<f.moment("sense-finish");
        check(other_bank,"unrelated Bank proceeds concurrently");
    }
}
void raw_rewrite() {
    auto c=pipelined();
    Fixture f(c); f.warm(); f.trace.clear();
    auto read=f.send(f.tx(Op::Read));
    auto write=f.write({},0,900);
    f.run();
    check(f.moment("sense-finish")<f.moment("cache-fill") &&
          !(f.moment("accepted",write.value)<f.moment("cache-fill")),"logical guard spans transfer");
    check(f.rr(read).data==DataToken{100} && f.wr(write).status==WriteStatus::Success,"prior read preserved");
    auto later=f.send(f.tx(Op::Read)); f.run();
    check(f.rr(later).data==DataToken{900},"no stale data after rewrite");
}
void teardown() {
    EventQueue q;{
        auto d=std::make_unique<DeviceDriver>(profile(),ExecutionConfiguration{},q);
        LocalTransaction t{{CommandId{1},Op::Read,{0,LocalByteAddress{0}},64,0,ReadHint::Batch},{}};
        d->try_submit(t,[](auto&){throw std::runtime_error("destroyed Driver callback");});
        while(d->statistics().senses==0)check(q.run_next(),"reach active sense");
    }
    q.run();check(q.pending()==0,"destroy cancels events without dangling cache handles");
}
void unsupported() {
    Fixture f;auto t=f.tx(Op::Read);t.command.size_bytes=4096;
    rejects<std::invalid_argument>([&]{f.device.try_submit(t,[](auto&){});});
    check(f.device.activity().drained()&&f.events.pending()==0,"unsupported request not taken");
}
class ReverseLink final:public IUcieArbitrationPolicy {
public:std::uint64_t select(const std::vector<TransferCandidateView>& c)const override{return c.back().identity;}
};
class ReadFirst final:public INandSchedulingPolicy {
public:std::uint64_t select(const std::vector<MediaCandidateView>& c)const override {
    for(auto&x:c)if(x.kind==MediaOperationKind::Read)return x.identity;return c.front().identity;
}};
void policies() {
    Fixture f({},256,Tick{10000000},std::make_unique<ReadFirst>(),std::make_unique<ReverseLink>());
    f.warm();f.send(f.tx(Op::Read,{},0,0,64,0,ReadHint::Batch));
    f.send(f.tx(Op::Read,{0,0,1,0},0,0,64,0,ReadHint::Batch));f.run();
    check(f.device.statistics().senses==2,"separate injectable policies preserve legality");
}
class InvalidNand final:public INandSchedulingPolicy {
public:std::uint64_t select(const std::vector<MediaCandidateView>&)const override{return 999999;}
};
void invalid_policy() {
    Fixture f({},256,Tick{10000000},std::make_unique<InvalidNand>());
    f.send(f.tx(Op::Read,{},0,0,64,0,ReadHint::Batch));rejects<std::logic_error>([&]{f.events.run();});
    check(f.device.resources().active()==0&&f.device.activity().outstanding==1,"invalid policy cannot commit resources");
}
void link_latency() {
    ExecutionConfiguration c;c.ucie.overhead.request_fixed_latency=Tick{2000};c.ucie.overhead.response_fixed_latency=Tick{3000};
    Fixture f(c);auto cmd=f.tx(Op::Read);cmd.command.address.local=LocalByteAddress{f.device.description().geometry().channel_bytes()};
    auto id=f.send(cmd);f.run();
    const auto req=c.ucie.serialization(c.ucie.overhead.request_control_bytes).value+c.ucie.overhead.request_fixed_latency.value;
    const auto resp=c.ucie.serialization(c.ucie.overhead.response_control_bytes).value+c.ucie.overhead.response_fixed_latency.value;
    check(f.moment("accepted").value==req&&f.replies.at(id).at.value==req+resp,"service plus fixed delay modeled independently");
}
void pending_recheck() {
    ExecutionConfiguration c;c.buffers.egress={1,64};c.ucie.overhead.response_fixed_latency=Tick{20000000};Fixture f(c);
    f.send(f.tx(Op::Write));auto a=f.send(f.tx(Op::Read));auto b=f.send(f.tx(Op::Read));f.run();
    check(f.rr(a).data==DataToken{17},"accepted forward survives assembly timeout");
    check(f.rr(b).status==ReadStatus::UnwrittenPage,"unaccepted Pending read rechecks after timeout, cannot keep old observation");
}
void deadline_link_boundary() {
    auto run=[](bool late) {
        ExecutionConfiguration c;c.ucie.overhead.request_fixed_latency=Tick{0};c.media_timing.program=Tick{1000};c.media_timing.erase=Tick{1000};
        Fixture f(c,256,Tick{200000});
        const auto first=f.send(f.tx(Op::Write));
        for(std::uint32_t slot=1;slot<63;++slot)f.send(f.tx(Op::Write,{},0,slot));
        const auto arrival=c.ucie.serialization(80).value+200000+(late?1:0);
        const auto start=arrival-c.ucie.serialization(80).value;
        f.events.schedule_at(Tick{start},EventPhase::Arrival,[&]{f.send(f.tx(Op::Write,{},0,63));});
        f.run();return f.wr(first).status;
    };
    check(run(false)==WriteStatus::Success,"last fragment formally accepted AT deadline rescues assembly");
    check(run(true)==WriteStatus::AssemblyTimeout,"positive link delay AFTER deadline cannot rescue");
}
class ReverseNand final:public INandSchedulingPolicy {
public:std::uint64_t select(const std::vector<MediaCandidateView>& c)const override{return c.back().identity;}
};
void sense_order_policy() {
    ExecutionConfiguration c;c.sense_order=SenseOrder::Accepted;c.read_dispatch.wait=Tick{50000};c.read_dispatch.threshold=3;
    Fixture f(c,256,Tick{10000000},std::make_unique<ReverseNand>());
    f.warm({},3);f.trace.clear();
    for(PageId p=0;p<3;++p)f.send(f.tx(Op::Read,{},p));
    f.run();std::vector<PageId> order;
    for(auto&e:f.trace)if(e.action=="sense-issue")order.push_back(e.target->page);
    check(order==std::vector<PageId>({0,1,2}),"Bank sense order is legality, not replaceable priority");
}
void sense_ready_round() {
    ExecutionConfiguration c;
    c.sense_order=SenseOrder::ReadyRound;
    c.read_dispatch.wait=Tick{50000};
    c.read_dispatch.threshold=4;
    Fixture f(c,256,Tick{10000000},std::make_unique<ReverseNand>());
    f.warm({},6);
    f.send(f.tx(Op::Read,{},5,0,64,0,ReadHint::Batch));
    f.run();
    f.trace.clear();
    for(PageId page=0;page<4;++page) f.send(f.tx(Op::Read,{},page));
    while(!f.count("sense-issue")) check(f.events.run_next(),"first round starts");
    const auto late=f.send(f.tx(Op::Read,{},4,0,64,0,ReadHint::Batch));
    const auto hit=f.send(f.tx(Op::Read,{},5));
    f.run();
    std::vector<std::vector<PageId>> decisions;
    std::vector<PageId> candidates,issued;
    for(const auto& e:f.trace) {
        if(e.action=="sense-candidate") candidates.push_back(e.target->page);
        if(e.action=="sense-selected") { decisions.push_back(candidates); candidates.clear(); }
        if(e.action=="sense-issue") issued.push_back(e.target->page);
    }
    check(decisions==std::vector<std::vector<PageId>>{{0,1,2,3},{0,1,2},{0,1},{0},{4}},
          "only the oldest ready round of this Bank reaches the scheduler");
    check(issued==std::vector<PageId>{3,2,1,0,4},"scheduler can reverse peers but cannot overtake a round");
    check(f.moment("window-release",late.value)<f.moment("sense-finish"),"late miss released during first sense");
    check(f.replies.at(hit).at<f.moment("sense-finish") && f.rr(hit).data==DataToken{105},
          "independent cache hit skips earlier misses and its timer");
    check(f.count("window-release")==5,"cache hit never joined a release batch");
}
void sense_order_blocked() {
    for(const auto mode:{SenseOrder::Accepted,SenseOrder::ReadyRound}) {
        ExecutionConfiguration c;c.sense_order=mode;
        Fixture f(c);f.warm({},2);f.warm({0,0,1,0});f.trace.clear();
        const auto head=f.send(f.tx(Op::Read,{0,0,1,0},0,0,64,0,ReadHint::Batch,7));
        const auto dependent=f.send(f.tx(Op::Read,{},0,0,64,0,ReadHint::Batch,7));
        f.send(f.tx(Op::Read,{},1,0,64,0,ReadHint::Batch,8));f.run();
        std::vector<PageId> order;
        for(auto&e:f.trace)if(e.action=="sense-issue"&&e.target->bank==0)order.push_back(e.target->page);
        const std::vector<PageId> expected=mode==SenseOrder::Accepted?std::vector<PageId>{0,1}:std::vector<PageId>{1,0};
        check(order==expected,"blocked read gets precedence only in accepted order mode");
        check(f.replies.at(head).at<f.replies.at(dependent).at,"both modes preserve group order");
    }
}
void ordered_late_error() {
    ExecutionConfiguration c;c.buffers.egress={1,64};Fixture f(c);f.warm();
    auto a=f.send(f.tx(Op::Read,{},0,0,64,0,ReadHint::Batch,9));
    auto bad=f.tx(Op::Read,{},0,0,64,0,ReadHint::Batch,9);
    bad.command.address.local=LocalByteAddress{f.device.description().geometry().channel_bytes()};
    auto b=f.send(bad);f.run();
    check(f.rr(a).status==ReadStatus::Success&&f.rr(b).status==ReadStatus::InvalidAddress,"later error cannot occupy all TX before group head");
    check(f.replies.at(a).at<f.replies.at(b).at,"group head delivered first");
}
void rewrite_saved_read() {
    ExecutionConfiguration c;c.buffers.egress={1,64};c.ucie.overhead.response_fixed_latency=Tick{3000000};Fixture f(c);f.warm();f.trace.clear();
    auto r=f.send(f.tx(Op::Read));auto w=f.write({},0,900);f.run();
    check(f.rr(r).data==DataToken{100}&&f.wr(w).status==WriteStatus::Success,"read old contents survive actual rewrite");
    check(!(f.moment("accepted",w.value)<f.moment("sense-finish")),"rewrite waits for logical read result");
    check(f.moment("accepted",w.value)<f.replies.at(r).at,"saved read releases content before link delivery");
}
void retirement_loop() {
    Fixture f;f.device.set_program_outcome([](const auto&){return ProgramOutcome::FailedUnusable;});
    auto a=f.write();f.run();auto b=f.write();f.run();auto c=f.write();f.run();
    check(f.wr(a).status==WriteStatus::ProgramFail&&f.wr(b).status==WriteStatus::ProgramFail,"original and spare fail");
    check(f.wr(c).status==WriteStatus::CapacityUnusable,"no spare capacity response");
    auto r=f.send(f.tx(Op::Read));f.run();check(f.rr(r).status==ReadStatus::InvalidAddress,"retired logical capacity cannot read cached bytes");
}
void teardown_cache_hit() {
    EventQueue q;
    {
        DeviceDriver d(profile(),ExecutionConfiguration{},q);
        LocalTransaction w{{CommandId{1},Op::Write,{0,LocalByteAddress{0}},4096,0},std::vector<DataToken>(64,DataToken{99})};
        d.try_submit(w,[](auto&){});q.run();
        LocalTransaction r{{CommandId{2},Op::Read,{0,LocalByteAddress{0}},64,0,ReadHint::Batch},{}};
        d.try_submit(r,[](auto&){});q.run();r.command.id=CommandId{3};
        d.try_submit(r,[](auto&){throw std::runtime_error("canceled hit delivered");});
        while(d.statistics().cache_hits==0)check(q.run_next(),"reach pinned cache hit");
        check(d.cache().protected_slots()==1,"driver owns a protected hit awaiting cache service");
    }
    q.run();check(q.pending()==0,"canceled event closure never owns dangling Cache lease");
}
void callback_limit() {
    Fixture f;auto r=f.send(f.tx(Op::Read,{},0,0,64,0,ReadHint::Batch));
    f.events.set_limits({2,10000,10000});
    rejects<EventLimitReached>([&]{f.events.run();});
    check(f.replies.empty()&&!f.device.activity().drained(),"limit preserves unsettled transfer");
    f.events.set_limits({100000,10000,10000});f.run();check(f.rr(r).status==ReadStatus::UnwrittenPage,"can resume without duplicate handoff");
}
void multi_channel_bandwidth() {
    Fixture f;auto a=f.tx(Op::Read);auto b=f.tx(Op::Read,{1,0,0,0});
    a.command.address.local=LocalByteAddress{f.device.description().geometry().channel_bytes()};
    b.command.address.local=a.command.address.local;
    auto id1=f.send(a);auto id2=f.send(b);f.run();
    check(f.replies.at(id1).at==f.replies.at(id2).at,"independent physical channels overlap at full configured rate");
}
void channel_preflight() {
    ExecutionConfiguration c;c.ucie.overhead.request_fixed_latency=Tick{50000};Fixture f(c);
    check(f.device.channel_send_blockers(0).empty(),"idle probe has no blocker");
    check(f.device.activity().drained(),"idle probe does not reserve resources");
    rejects<std::out_of_range>([&]{f.device.channel_send_blockers(2);});
    auto tx=f.tx(Op::Read);bool accepted=false,responded=false,woke=false;
    const auto result=f.device.try_submit(tx,[&](const auto&){responded=true;},[&](const auto&){accepted=true;});
    check(result.disposition==HandoffDisposition::Taken,"probe leaves final grant to try_submit");
    const auto blockers=f.device.channel_send_blockers(0);
    check(blockers.size()==1&&blockers[0].key.reason==WaitReason::RequestLink,"busy request lane reported");
    check(f.device.channel_send_blockers(1).empty(),"other channel remains available");
    const auto retry=f.device.try_submit(f.tx(Op::Read),[](const auto&){});
    check(retry.disposition==HandoffDisposition::NotTaken,"try_submit still enforces busy lane");
    f.device.notifications().subscribe(blockers,[&]{
        woke=true;
        check(f.events.now()==c.ucie.serialization(c.ucie.overhead.request_control_bytes),"wake at serialization end");
        check(!accepted&&!responded,"wake precedes delayed formal acceptance and response");
        check(f.device.channel_send_blockers(0).empty(),"lane free on wake");
    });
    f.events.run();check(woke&&accepted&&responded&&f.device.activity().drained(),"one transfer fully settles");
}
void preflight_rx_fit() {
    ExecutionConfiguration c;c.buffers.ingress={2,4096};c.ucie.overhead.request_fixed_latency=Tick{50000};Fixture f(c);
    check(f.device.try_submit(f.tx(Op::Write,{},0,0,4096),[](const auto&){}).disposition==HandoffDisposition::Taken,"occupy RX payload");
    while(!f.device.channel_send_blockers(0).empty())check(f.events.run_next(),"link release event exists");
    check(f.device.ingress(0).bytes()==4096,"payload still in flight");
    check(f.device.try_submit(f.tx(Op::Write),[](const auto&){}).disposition==HandoffDisposition::NotTaken,"write cannot fit RX");
    check(f.device.channel_send_blockers(0).empty(),"size-specific RX rejection is not a uniform blocker");
    check(f.device.try_submit(f.tx(Op::Read),[](const auto&){}).disposition==HandoffDisposition::Taken,"read can bypass payload-blocked write");
    auto blockers=f.device.channel_send_blockers(0);
    while(!blockers.empty()&&blockers.front().key.reason==WaitReason::RequestLink) {
        check(f.events.run_next(),"second serialization finishes");
        blockers=f.device.channel_send_blockers(0);
    }
    check(blockers.size()==1&&blockers[0].key.reason==WaitReason::IngressSpace,"full RX entries block all commands");
    check(f.device.try_submit(f.tx(Op::Read),[](const auto&){}).disposition==HandoffDisposition::NotTaken,"RX remains authoritative");
    bool woke=false;
    f.device.notifications().subscribe(blockers,[&]{
        woke=true;
        check(f.device.channel_send_blockers(0).empty(),"entry release allows a new request");
    });
    f.events.run();check(woke&&f.device.activity().drained(),"RX bypass drains");
}


}
int main(int argc,char**argv) {
    const std::map<std::string,void(*)()> cases{
        {"sense_order_policy",sense_order_policy},{"sense_ready_round",sense_ready_round},{"sense_order_blocked",sense_order_blocked},
        {"ordered_late_error",ordered_late_error},{"rewrite_saved_read",rewrite_saved_read},
        {"retirement_loop",retirement_loop},{"teardown_cache_hit",teardown_cache_hit},
        {"callback_limit",callback_limit},{"multi_channel_bandwidth",multi_channel_bandwidth},
        {"channel_preflight",channel_preflight},{"preflight_rx_fit",preflight_rx_fit},
        {"sense_variation",sense_variation},{"clock_edges",clock_edges},{"clock_pressure",clock_pressure},{"auto_write_read",auto_write_read},{"split_write",split_write},{"bank_parallel",bank_parallel},{"bank_serial",bank_serial},
        {"mocs_ingress",mocs_ingress},{"rx_reservation",rx_reservation},{"window_batch_timer",window_batch_timer},
        {"window_threshold",window_threshold},{"window_channel_isolation",window_channel_isolation},
        {"batch_pending",batch_pending},{"batch_missing",batch_missing},{"cache_hit",cache_hit},{"miss_becomes_hit",miss_becomes_hit},
        {"ordered_pages",ordered_pages},{"ordered_error",ordered_error},{"pending_order_diagnostic",pending_order_diagnostic},
        {"tx_cache_pressure",tx_cache_pressure},{"cache_rewrite",cache_rewrite},{"pending_frozen",pending_frozen},
        {"pending_tx_full",pending_tx_full},{"rejected_batch_no_effect",rejected_batch_no_effect},{"ingress_bypass",ingress_bypass},
        {"fault_fanout",fault_fanout},{"replacement_replay",replacement_replay},{"remap_cache",remap_cache},
        {"duplicate_handoff",duplicate_handoff},{"response_feedback",response_feedback},{"configuration",configuration},
        {"cache_pin_invalidation",cache_pin_invalidation},{"cache_capacity",cache_capacity_configuration},
        {"sram_scopes",sram_scopes},
        {"sram_quantum",sram_quantum},
        {"sram_closure",sram_closure},
        {"sram_invalidation",sram_invalidation},
        {"sram_fairness",sram_fairness},
        {"sram_buffer",sram_buffer},{"sram_egress",sram_egress},
        {"protection_overwrite",protection_overwrite},{"protection_credit",protection_credit},{"protection_timeout",protection_timeout},{"protection_independent",protection_independent},{"ecc_retry_resources",ecc_retry_resources},{"ecc_retry_victims",ecc_retry_victims},{"ecc_buffer_pinned",ecc_buffer_pinned},{"ecc_buffer_capacity",ecc_buffer_capacity},{"ecc_buffer_handoff",ecc_buffer_handoff},
        {"ecc_buffer_wires",ecc_buffer_wires},{"ecc_sharing",ecc_sharing},{"ecc_order",ecc_order},{"ecc_modes",ecc_modes},{"ecc_pool",ecc_pool},{"ecc_tsv",ecc_tsv},
        {"tsv_partial",tsv_partial},
        {"tsv_data",tsv_data},
        {"tsv_identity",tsv_identity},
        {"tsv_commands",tsv_commands},
        {"tsv_backpressure",tsv_backpressure},
        {"shared_arbitration",shared_arbitration},
        {"shared_isolation",shared_isolation},
        {"shared_interrupted",shared_interrupted},
        {"program_timing",program_timing},
        {"program_parallel",program_parallel},
        {"program_ecc_bypass",program_ecc_bypass},
        {"program_interference",program_interference},
        {"program_replay",program_replay},{"program_stress",program_stress},
        {"program_pending_limit",program_pending_limit},
        {"command_parallel",command_parallel},
        {"command_auto_erase",command_auto_erase},
        {"command_mixed",command_mixed},
        {"command_pin",command_pin},
        {"command_overlap",command_overlap},
        {"command_independent",command_independent},
        {"core_parallel",core_parallel},{"core_arbitration",core_arbitration},
        {"core_protection",core_protection},{"core_closure",core_closure},{"core_backpressure",core_backpressure},
        {"victim_visibility",victim_visibility},{"victim_handoff",victim_handoff},{"victim_recency",victim_recency},
        {"late_victim",late_victim},{"raw_overlap",raw_overlap},{"raw_duplicate",raw_duplicate},
        {"raw_pressure",raw_pressure},{"raw_remap",raw_remap},{"raw_modes",raw_modes},{"raw_rewrite",raw_rewrite},{"teardown",teardown},{"unsupported",unsupported},
        {"policies",policies},{"invalid_policy",invalid_policy},{"link_latency",link_latency},
        {"pending_recheck",pending_recheck},{"deadline_link_boundary",deadline_link_boundary}};
    try {
        if(argc!=2||!cases.count(argv[1]))throw std::runtime_error("choose stage2 scenario");
        cases.at(argv[1])();std::cout<<"PASS "<<argv[1]<<" ("<<checks<<" checks)\n";
        return 0;
    }catch(const std::exception&e){std::cerr<<"FAIL "<<(argc>1?argv[1]:"?")<<": "<<e.what()<<"\n";return 1;}
}

