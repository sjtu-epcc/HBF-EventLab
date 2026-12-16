#include "replay.hpp"
#include "olmoe_range.hpp"
#include "live_evidence.hpp"
#include "target_clock.hpp"
#include "media_backend.hpp"
#include "region_media.hpp"
#include <algorithm>
#include <sstream>
namespace gpu_ra::core {
namespace {
using Bridge=RegionMedia;
struct Replay {
    const Recorded& record;
    const Json& h;
    std::unique_ptr<Bridge> region;
    std::unique_ptr<hbflab::TimingBackend> pages;
    std::unique_ptr<TargetClock> clock;
    std::vector<Json> tiles;
    size_t at=0,next_tile=0;
    U64 epoch=0,parent=0,ticket=0;
    bool open=false;
    std::set<std::string> complete;
    explicit Replay(const Recorded& r):record(r),h(r.header) {
        std::vector<CostRow> costs;
        for(const auto& row:h.at("costs")) costs.push_back({row.at("boundary"),number(row.at("cost_ps")),row.at("tile")});
        U64 origin=0;
        if(h.at("clock")=="serialized_target_v1") {
            std::vector<hbf_eventlab::TensorRegion> ranges;
            for(const auto& s:h.at("regions")) ranges.push_back({s.at("storage"),hbf_eventlab::GlobalByteAddress{number(s.at("logical"))},align(number(s.at("valid")),64),1});
            std::istringstream config(h.at("effective_ini").get<std::string>());
            region=std::make_unique<Bridge>(hbf_eventlab::resolve_configuration(hbf_eventlab::read_configuration(config,"record")),ranges,h);
            Json initialized=Json::array();
            for(const auto& row:h.at("regions")){
                auto p=region->initialize(row.at("storage"));if(!p.success || !p.complete || !p.completed) fail("INITIALIZATION_FAILED",6);
                initialized.push_back({{"storage",row.at("storage")},{"offered_ps",std::to_string(p.offered.value)},{"completed_ps",std::to_string(p.completed->value)},{"globals",std::to_string(p.finished_globals)}});
            }
            if(initialized!=h.at("initialization")) fail("COMPLETION_TICK_MISMATCH",8);region->initialized();origin=region->now().value;
        }else if(h.at("clock")=="ptx_serial_tile_target_v1"){
            if(h.contains("range") || h.value("capability",std::string{})==olmoe_capability){
                if (h.value("capability",std::string{})!=olmoe_capability || !h.contains("range") ||
                    h.at("execution_identity").at("range")!=h.at("range")) fail("SUBRANGE_IDENTITY_MISMATCH",5);
                check_olmoe_range(h.at("range"),h.at("storage"),h.at("logical"),h.at("valid"));
                for(const auto& ph:h.at("tile_plan")){
                    auto ts=olmoe_tiles(ph.at("epoch"),h.at("storage"),number(h.at("range").at("generation")),number(h.at("range").at("expert")),ph.at("q"));
                    if(ph.at("storage")!=h.at("storage") || ts.size()!=ph.at("tiles").size()) fail("TILE_PLAN_MISMATCH",8);
                    for(size_t i=0;i<ts.size();++i){
                        const auto& x=ph.at("tiles").at(i);
                        check_tile(ts[i],{x.at("id"),ph.at("storage"),number(x.at("t")),number(x.at("c")),number(x.at("n")),number(x.at("offset")),number(x.at("page")),number(x.at("generation"))});
                    }
                }
            }
            const auto& m=h.at("media");auto opts=gpu_ra::backend_options({static_cast<unsigned>(number(m.at("pages_per_block"))),
                static_cast<unsigned>(number(m.at("blocks_per_bank"))),number(m.at("max_events"))});opts.target_parent_yield=true;
            if(h.contains("effective_ini")) gpu_ra::configure_backend(opts,h);
            pages=std::make_unique<hbflab::TimingBackend>(opts);
            auto layout=gpu_ra::ReservationLayout::block_groups;
            if(h.contains("initialization_layout")){
                if(!h.contains("range") || h.at("initialization_layout")!=gpu_ra::selected_page_layout)
                    fail("SUBRANGE_IDENTITY_MISMATCH",5);
                layout=gpu_ra::ReservationLayout::selected_pages;
            }
            gpu_ra::reserve_layout(*pages,opts,{{number(h.at("logical")),number(h.at("valid"))}},layout);
            auto front=pages->target_frontier();origin=front.tick;
            const Json snapshot={{"causal_continuation",front.causal_continuation},{"host_drained",front.host_drained},{"device_drained",front.device_drained},
                {"next_event_ps",front.next_event?Json(std::to_string(*front.next_event)):Json(nullptr)}};
            if(snapshot!=h.at("origin_backend")) fail("PTX_TARGET_DEPENDENCY_MISMATCH",8);
            for(const auto& phase:h.at("tile_plan")) for(const auto& t:phase.at("tiles")) {
                auto plan=t;plan["epoch"]=phase.at("epoch");plan["storage"]=phase.at("storage");tiles.push_back(plan);
            }
        }else fail("UNSUPPORTED_CLOCK_COMBINATION",3);
        if(origin!=number(h.at("origin_ps"))) fail("COMPLETION_TICK_MISMATCH",8);
        clock=std::make_unique<TargetClock>(origin,std::move(costs),[&](U64 now){
            if(pages){pages->advance_target_compute_to(now);return;}
            auto before=region->now().value;
            if(now<before) fail("TARGET_TICK_REGRESSION",8);
            auto advanced=region->advance_compute(hbf_eventlab::Tick{now-before});if(!advanced.success || advanced.at.value!=now) fail("TARGET_FRONTIER_OVERRUN",8);
        });
    }
    void compare() {
        const auto& generated=clock->events();
        while(at<generated.size()){
            const auto& want=generated.at(at);const auto id=event_id(want.at("event"));
            if(at>=record.events.size()) fail("TRACE_TRUNCATED",9);
            auto got=record.events.at(at);const auto actual=event_id(got.at("event"));
            if(actual!=id){
                if(actual==Event::ReadCompleted && complete.count(got.at("parent_id"))) fail("DUPLICATE_COMPLETION",6);
                if(id==Event::ReadCompleted) fail("MISSING_COMPLETION",6);
                if(id==Event::PtxTriggered || (pages && id==Event::ReadSubmitted)) fail("MISSING_PTX_REQUEST",6);
                if(id==Event::ComputeConsumed) fail("PROFILE_BOUNDARY_MISMATCH",8);
                fail("PTX_TARGET_DEPENDENCY_MISMATCH",8);
            }
            if(id==Event::ReadCompleted){
                if(!complete.insert(got.at("parent_id")).second) fail("DUPLICATE_COMPLETION",6);
                if(got.at("completed_ps")!=want.at("completed_ps") || got.at("target_ps")!=want.at("target_ps")) fail("COMPLETION_TICK_MISMATCH",8);
            }
            for(const auto& field:{"run_id","event_vocabulary_id","host_receive_wall_time","physical_owner_lane","diagnostic_hold_duration","late_host_confirmation","raw_cross_thread_arrival_order","physical_address"}) got.erase(field);
            if(got!=want) fail(id==Event::ComputeConsumed?"PROFILE_BOUNDARY_MISMATCH":"PTX_TARGET_DEPENDENCY_MISMATCH",8);
            ++at;
        }
    }
    void region_dependencies(){
        for(const auto& s:h.at("regions")){
            const std::string storage=s.at("storage"),key=storage+"/"+s.at("generation").get<std::string>();
            if(!clock->ready(key)){
                auto size=align(number(s.at("valid")),64);
                clock->offer(key,clock->now(),{{"storage_id",storage},{"generation",s.at("generation")},{"logical",s.at("logical")},{"valid_bytes",s.at("valid")},{"service_bytes",std::to_string(size)}});
                auto read=region->access(storage,0,size);if(!read.complete || !read.success || !read.completed || read.finished_globals!=read.registered_globals || read.offered.value!=clock->now()) fail("MISSING_COMPLETION",6);
                clock->completion(read.completed->value,read.completed->value,region->now().value);clock->publish(key);
            }
            clock->dependency(key,epoch);
        }
    }
    void tile(){
        if(next_tile>=tiles.size()) fail("TILE_PLAN_MISMATCH",8);
        const auto& t=tiles[next_tile++];if(t.at("epoch")!=std::to_string(epoch) || t.at("storage")!=h.at("storage")) fail("TILE_PLAN_MISMATCH",8);
        Tile k{t.at("id"),t.at("storage"),number(t.at("t")),number(t.at("c")),number(t.at("n")),number(t.at("offset")),number(t.at("page")),number(t.at("generation"))};
        const bool fine=h.contains("gpu_remap");
        const auto demand=tile_read(k,fine);auto key=demand.key;
        clock->arm(k,fine);compare();
        if(at>=record.events.size() || record.events.at(at).at("event")!=name(Event::TileLaunched)) fail("PTX_TARGET_DEPENDENCY_MISMATCH",8);
        auto proof=record.events.at(at).at("launch_proof_kind").get<std::string>();clock->launch(proof);
        if(!clock->ready(key)){
            const auto offset=demand.offset,logical=add(number(h.at("logical")),offset),valid=number(h.at("valid"));
            if(offset>=valid) fail("TILE_PLAN_MISMATCH",8);
            const auto offered=clock->now();clock->trigger(key,offered,{{"logical",std::to_string(logical)},{"valid_bytes",std::to_string(std::min<U64>(demand.bytes,valid-offset))},{"service_bytes",std::to_string(demand.bytes)},{"source_site",h.at("source_site")}});
            auto read=pages->target_read(++parent,offered,logical,static_cast<std::uint32_t>(demand.bytes));if(read.status!=hbflab::Status::Ok || read.begin_ps!=offered) fail("PTX_TARGET_DEPENDENCY_MISMATCH",8);
            clock->completion(read.end_ps,read.end_ps,pages->now_ps());clock->publish(key);
        } else if(proof!="host_api_success") fail("PTX_TARGET_DEPENDENCY_MISMATCH",8);
        clock->dependency(key,epoch);clock->done(k.id);
    }
    Json run(){
        compare();
        while(at<record.events.size()){
            const auto e=record.events.at(at);const auto type=event_id(e.at("event"));
            if(type==Event::EpochBegin){++epoch;clock->begin(epoch);}
            else if(type==Event::ConsumerAdmitted){clock->before_consumer(e.at("consumer_occurrence"),++ticket);open=true;if(region) region_dependencies();}
            else if(type==Event::ConsumerCompleted){clock->after_consumer(ticket);open=false;}
            else if(type==Event::ComputeConsumed){if(e.at("row_kind")!="window") fail("PROFILE_BOUNDARY_MISMATCH",8);clock->compute(e.at("dependency"));}
            else if(type==Event::TileArmed && pages && open) tile();
            else if(type==Event::EpochEnd){if(open) fail("PENDING_REQUESTS_REMAIN",6);clock->end();}
            else if(type==Event::RunEnd){
                if(next_tile!=tiles.size()) fail("PTX_TARGET_DEPENDENCY_MISMATCH",8);
                U64 terminal;
                if(pages){pages->finish_target();terminal=pages->now_ps();}
                else terminal=region->finish();
                clock->run_end(terminal);compare();if(at!=record.events.size()) fail("TRACE_SEQUENCE_MISMATCH",9);
                auto result=clock->result(true);
                if(result!=record.footer.at("terminal") || clock->hashes()!=record.footer.at("summary")) fail("TRACE_ARTIFACT_MISMATCH",5);
                return {{"status","passed"},{"replay_complete",true},{"target_valid",true},{"target_gpu_media_time_ps",result.at("elapsed_ps")},{"target",result},{"hashes",clock->hashes()},{"terminal_tick_ps",std::to_string(terminal)}};
            }else if(type==Event::ReadCompleted) fail("DUPLICATE_COMPLETION",6);
            else fail("PTX_TARGET_DEPENDENCY_MISMATCH",8);
            compare();
        }
        fail("TRACE_TRUNCATED",9);
    }
};
}
Json replay(const std::filesystem::path& directory){
    const auto trace=read_record(directory);
    return trace.header.at("clock")=="live_ptx_wall"?replay_live(trace):Replay(trace).run();
}
}
