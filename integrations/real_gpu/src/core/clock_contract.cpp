#include "clock_contract.hpp"
#include "target_clock.hpp"
#include "calibration.hpp"
#include "media_backend.hpp"
#include "hbf_eventlab/adapters/tensor_access_bridge.hpp"
#include <chrono>
#include <fstream>
#include <thread>

namespace gpu_ra::core {
namespace {
using Steady=std::chrono::steady_clock;
using Bridge=hbf_eventlab::TensorAccessBridge;
Json file(const std::filesystem::path& p) {
    std::ifstream f(p,std::ios::binary);
    if(!f) fail("MISSING_FIXTURE",4);
    return Json::parse(f);
}
void equals(const Json& got,const Json& expected) {
    if(got!=expected) throw std::runtime_error("fixture observed "+got.dump()+" expected "+expected.dump());
}
void subset(const Json& got,const Json& expected) {
    for(auto it=expected.begin();it!=expected.end();++it) equals(got.at(it.key()),it.value());
}
template<class F> Json rejection(F&& f,const Json& exp) {
    try {f();}
    catch(const Error& e) {
        Json got={{"error_code",e.code},{"error_category",e.category},{"exit_code",std::to_string(e.exit_code)}};
        if(exp.contains("target_valid")) {got["target_valid"]=false;got["target_gpu_media_time_ps"]=nullptr;}
        subset(exp,got);return got;
    }
    throw std::runtime_error("negative fixture admitted");
}
U64 ns_since(Steady::time_point start) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Steady::now()-start).count();
}
struct Hold {
    U64 requested=0,calls=0,observed=0;
    void wait() {
        if(!requested) return;
        const auto before=Steady::now();
        std::this_thread::sleep_until(before+std::chrono::nanoseconds(requested));
        ++calls;observed=add(observed,ns_since(before));
    }
    Json report() const {return {{"calls",std::to_string(calls)},{"requested_ns",std::to_string(requested)},{"observed_ns",std::to_string(observed)}};}
};
std::vector<CostRow> region_rows(const Json& sequence) {
    std::vector<CostRow> rows;
    for(const auto& e:sequence) if(e.at("kind")=="compute") rows.push_back({"compute/"+std::to_string(rows.size()),number(e.at("duration_ps")),false});
    return rows;
}
Json run_region(const Json& f,const std::filesystem::path& config,bool real,U64 hold) {
    std::unique_ptr<Bridge> bridge;
    std::map<std::string,U64> sizes;
    U64 origin=0;
    if(real) {
        std::ifstream in(config);
        if(!in) fail("MISSING_MEDIA_CONFIG",4);
        auto resolved=hbf_eventlab::resolve_configuration(hbf_eventlab::read_configuration(in,config.u8string()));
        std::vector<hbf_eventlab::TensorRegion> regions;
        for(const auto& s:f.at("storages")) {
            const std::string id=s.at("id"); const U64 valid=number(s.at("valid_bytes"));
            sizes[id]=align(valid,64);
            regions.push_back({id,hbf_eventlab::GlobalByteAddress{number(s.at("logical_base"))},sizes[id],1});
        }
        bridge=std::make_unique<Bridge>(resolved,regions);
        for(const auto& s:f.at("initialization_order")) {
            const auto init=bridge->initialize(s.get<std::string>());
            if(!init.success || !init.complete || init.registered_globals!=init.finished_globals) fail("INITIALIZATION_FAILED",6);
        }
        origin=bridge->session().now().value;
    } else origin=number(f.at("origin_ps"));
    U64 backend_tick=origin;size_t cursor=0;Hold delay{hold};
    const auto rows=region_rows(f.at("sequence"));
    TargetClock clock(origin,rows,[&](U64 after) {
        if(bridge) {
            const auto span=bridge->advance_compute(hbf_eventlab::Tick{after-backend_tick});
            if(!span.success || span.at.value!=after) fail("TARGET_FRONTIER_OVERRUN",8);
        }
        backend_tick=after;
    });
    clock.begin(1);
    for(const auto& s:f.at("sequence")) {
        if(s.at("kind")=="compute") {clock.compute(rows.at(cursor++).id);continue;}
        const std::string storage=s.at("storage");
        if(!clock.ready(storage)) {
            clock.offer(storage,clock.now());
            if(bridge) {
                const auto r=bridge->access(storage,0,sizes.at(storage));
                if(!r.success || !r.complete || !r.completed || r.offered.value!=clock.now() ||
                   r.registered_globals!=r.finished_globals) fail("MISSING_COMPLETION",6);
                backend_tick=r.completed->value;
                clock.completion(backend_tick,backend_tick,bridge->session().now().value);
            } else {
                backend_tick=add(backend_tick,number(s.at("completion_delay_ps")));
                clock.completion(backend_tick,backend_tick,backend_tick);
            }
            delay.wait();clock.publish(storage);
        }
        clock.dependency(storage,1);
    }
    clock.end();auto result=clock.result(true);
    result["origin_ps"]=std::to_string(origin);result["events"]=clock.events();result["semantic_sha256"]=hash(clock.events());
    result["hold"]=delay.report();result["gpu_prediction_claim_allowed"]=false;
    if(bridge) {
        const auto terminal=bridge->finish();
        if(terminal.run.status!=hbf_eventlab::RunStatus::Completed || !terminal.run.host.drained() || !terminal.run.device.drained())
            fail("PENDING_REQUESTS_REMAIN",6);
        result["terminal_tick_ps"]=std::to_string(terminal.run.at.value);
    }
    return result;
}
Tile fixture_tile(const Json& r) {
    return {r.at("tile"),r.at("page"),0,0,1,0,0,1};
}
Json run_ptx(const Json& f,const std::filesystem::path& config,bool real,U64 hold,bool zero_delay=false) {
    const auto& schedule=f.at(real?"tile_sequence":"sequence");
    std::unique_ptr<hbflab::TimingBackend> backend;
    U64 origin=0;std::map<std::string,U64> address;std::vector<hbflab::BudgetInterval> budget;
    Json background;
    if(real) {
        const auto cfg=file(config);
        auto opts=gpu_ra::backend_options({cfg.at("pages_per_block").get<unsigned>(),cfg.at("blocks_per_bank").get<unsigned>(),
                                          cfg.at("max_events_per_batch").get<U64>()});
        opts.target_parent_yield=true;opts.budget_observer=[&](const auto& e){budget.push_back(e);};
        backend=std::make_unique<hbflab::TimingBackend>(opts);
        std::vector<std::pair<U64,U64>> ranges;
        for(const auto& s:f.at("storages")) {
            const U64 a=number(s.at("logical_base"));address[s.at("id").get<std::string>()]=a;
            ranges.emplace_back(a,number(s.at("valid_bytes")));
        }
        gpu_ra::reserve_layout(*backend,opts,ranges);
        const auto frontier=backend->target_frontier();origin=frontier.tick;
        background={{"host_drained",frontier.host_drained},{"device_drained",frontier.device_drained},
                    {"causal_continuation",frontier.causal_continuation},{"executed",std::to_string(frontier.executed)},
                    {"next_event_ps",frontier.next_event?Json(std::to_string(*frontier.next_event)):Json(nullptr)}};
    } else origin=number(f.at("origin_ps"));
    std::vector<CostRow> rows;
    for(const auto& r:schedule) rows.push_back({r.at("tile"),number(r.at("cost_ps")),true});
    if(!real && !zero_delay) rows.push_back({"A0",number(f.at("reset_variant").at("cost_ps")),true});
    TargetClock clock(origin,rows,[&](U64 t){if(backend) backend->advance_target_compute_to(t);});
    Hold delay{hold};U64 parent=0;
    auto one=[&](const Tile& t,U64 epoch,U64 synthetic_delay) {
        clock.arm(t);clock.launch();
        const auto key=t.storage+"/1/0";
        if(!clock.ready(key)) {
            const U64 offered=clock.now();clock.trigger(key,offered);
            U64 end;
            if(backend) {
                const auto r=backend->target_read(++parent,offered,address.at(t.storage),4096);
                if(r.status!=hbflab::Status::Ok || r.begin_ps!=offered) fail("TARGET_ARRIVAL_MISMATCH",8);
                end=r.end_ps;clock.completion(end,end,backend->now_ps());
            } else {
                end=add(offered,zero_delay?0:synthetic_delay);clock.completion(end,end,end);
            }
            delay.wait();clock.publish(key);
        }
        clock.dependency(key,epoch);clock.done(t.id);
    };
    clock.begin(1);
    for(const auto& r:schedule) {
        one(fixture_tile(r),1,r.contains("completion_delay_ps")?number(r.at("completion_delay_ps")):0);
        if(!real && !zero_delay) equals(std::to_string(clock.now()),r.at("tile_end_ps"));
    }
    clock.end();Json result=clock.result(real || zero_delay);
    if(!real && !zero_delay) {
        clock.begin(2);const auto& r=f.at("reset_variant");
        one({"A0","A",0,0,1,0,0,1},2,number(r.at("completion_delay_ps")));clock.end();
        equals(std::to_string(clock.now()),r.at("tile_end_ps"));result["reset"]=clock.result(true);
    }
    result["events"]=clock.events(); result["semantic_sha256"]=hash(clock.events());result["hold"]=delay.report();
    result["origin_ps"]=std::to_string(origin);result["gpu_prediction_claim_allowed"]=false;
    if(backend) {
        const U64 target_end=clock.now();backend->finish_target();
        result["target_end_ps"]=std::to_string(target_end);result["terminal_tick_ps"]=std::to_string(backend->now_ps());
        result["background_at_origin"]=background; U64 writes=0,read=0,tail=0;
        for(const auto& e:budget) {
            if(e.status!="completed" || e.end>e.ceiling || e.peak_events>100000 || e.peak_rounds>100000) fail("BACKEND_BUDGET_FAILURE",6);
            if(e.reason=="initialization_write") ++writes;else if(e.reason=="target_read") ++read;else if(e.reason=="finish_tail") ++tail;
        }
        equals(std::to_string(writes),f.at("expected").at("initialization_write_parents"));
        if(tail!=1 || read!=parent) fail("BACKEND_BUDGET_FAILURE",6);
        result["initialization_write_parents"]=std::to_string(writes);result["budget_intervals"]=std::to_string(budget.size());
    }
    return result;
}
}
Json region_clock_contract(const std::filesystem::path& cat,const std::filesystem::path& config) {
    const auto f=file(cat).at("fixtures");
    auto c1=run_region(f.at("C01"),config,false,0);subset(c1,f.at("C01").at("expected"));
    auto base=run_region(f.at("C02"),config,true,0);auto held=run_region(f.at("C02"),config,true,20000000);
    equals(base.at("semantic_sha256"),held.at("semantic_sha256"));equals(base.at("parent_reads_completed"),"2");
    equals(held.at("hold").at("calls"),"2");
    if(number(held.at("hold").at("observed_ns"))<40000000) fail("HOST_HOLD_INCOMPLETE",9);
    Json negatives=Json::object();
    for(const auto& v:f.at("C04").at("negative_variants")) {
        const std::string id=v.at("id");
        negatives[id]=rejection([&] {
            std::vector<CostRow> rows={{"gap",20000,false},{"tail",10000,false}};
            if(id=="wrong_profile_identity") check_profile("p0","changed",rows,{"gap","tail"});
            else if(id=="missing_profile_boundary") {rows.pop_back();check_profile("p0","p0",rows,{"gap","tail"});}
            else if(id=="reordered_profile_boundary") {std::swap(rows[0],rows[1]);check_profile("p0","p0",rows,{"gap","tail"});}
            else if(id=="ptx_with_region_clock") clock_capability("page_first_touch_per_epoch_v1","serialized_target_v1");
            else {
                TargetClock c(100000,{},[](U64){});c.begin(1);c.offer("A",c.now());
                if(id=="backward_tick") c.completion(c.now()-1,c.now()-1,c.now()-1);
                else if(id=="completion_plus_1ns") c.completion(140000,141000,140000);
                else if(id=="end_with_pending") c.end();
            }
        },v.at("expected"));
    }
    return {{"status","passed"},{"C01",c1},{"C02",base},{"C03",held},{"C04",negatives}};
}
Json ptx_parent_contract(const std::filesystem::path& cat,const std::filesystem::path& config) {
    const auto f=file(cat).at("fixtures");
    auto mock=run_ptx(f.at("PTC01"),config,false,0);subset(mock,f.at("PTC01").at("expected"));
    auto zero=run_ptx(f.at("PTC01"),config,false,0,true);subset(zero,f.at("PTC01").at("zero_delay_variant").at("expected"));
    auto base=run_ptx(f.at("PTC02"),config,true,0),held=run_ptx(f.at("PTC02"),config,true,20000000);
    equals(base.at("semantic_sha256"),held.at("semantic_sha256"));equals(held.at("hold").at("calls"),"2");
    if(number(held.at("hold").at("observed_ns"))<40000000) fail("HOST_HOLD_INCOMPLETE",9);
    Json negatives=Json::object();
    for(const auto& variant:f.at("PTC04").at("negative_variants")) {
        const auto id=variant.at("id").get<std::string>();
        auto result=rejection([&] {
            const Tile tile{"A0","A",0,0,1,0,0,1};
            const std::string key="A/1/0";
            const std::vector<CostRow> rows={{"A0",10000,true}};
            TargetClock c(100000,rows,[](U64){});c.begin(1);
            if(id=="unsupported_selected_consumer") require_serial_execution(false,true,true,true);
            else if(id=="concurrent_target_dispatch") require_serial_execution(true,false,true,true);
            else if(id=="pdl_env_only") require_serial_execution(true,true,false,true);
            else if(id=="changed_tile_plan") {auto changed=tile;++changed.generation;check_tile(tile,changed);}
            else if(id=="page_crossing_tile") {auto two=tile;two.offset=4094;two.lanes=2;c.arm(two);}
            else if(id=="changed_index_escapes_selected_range") check_source_lane(tile,0x10000,8192,0,2,0x12000);
            else if(id=="wrong_profile_identity") check_profile("original","changed",rows,{"A0"});
            else if(id=="instrumented_native_profile") require_native_module(true,true);
            else if(id=="missing_cost_row") check_profile("p","p",{},{"A0"});
            else if(id=="native_unstable") {
                profiling::acquire_profile(Json::object(),{},{},[](bool collect,unsigned i) {
                    return Json{{"collector_enabled",collect},{"rows",Json::array()},
                                {"witness",collect && i==2?"different":"constant"}};
                });
            }else if(id=="closed_admission_floor") {
                try {hbflab::target_feedback_admission(false,false);}
                catch(const std::runtime_error& e) {if(std::string(e.what())=="TARGET_ADMISSION_FLOOR_CLOSED") fail(e.what(),8);throw;}
            }else if(id=="wall_deadline_in_target") require_ready_only("simulated_wall_deadline");
            else {
                c.arm(tile);c.launch();
                if(id=="cost_before_tile_done") c.compute("A0");
                else if(id=="missing_first_touch_request") c.done("A0");
                else if(id=="unexpected_request") c.trigger("B/1/0",c.now());
                else if(id=="host_prefetch_without_trigger") c.offer(key,c.now());
                else if(id=="plus_one_arrival") c.trigger(key,c.now()+1);
                else {
                    c.trigger(key,c.now());
                    if(id=="early_ready") c.publish(key);
                    else if(id=="completion_plus_1ns") c.completion(140000,141000,140000);
                    else if(id=="drain_past_parent") c.completion(140000,140000,900000);
                    else {
                        c.completion(140000,140000,140000);c.publish(key);
                        if(id=="wrong_dependency") c.dependency(key,2);
                        else if(id=="double_charged_consumer") {c.dependency(key,1);c.done("A0");c.compute("A0");}
                        else throw std::runtime_error("Unhandled PTX contract mutation: "+id);
                    }
                }
            }
        },variant.at("expected"));
        negatives[id]=std::move(result);
    }
    for(Json* entry:{&mock,&zero,&base,&held}) {
        (*entry)["target"]={{"valid",true},{"execution_model","serial_getrows_tile_prefix_folded_v1"},
            {"metric","gpu_activity_plus_ptx_page_service"},{"prediction_scope","synthetic_contract_fixture"},
            {"compute_placement_policy","prefix_folded_to_tile_entry_v1"},{"target_gpu_media_time_ps",entry->at("elapsed_ps")},
            {"target_native_reference_ps",entry->at("compute_ps")},{"compute_activity_ps",entry->at("compute_ps")},
            {"target_media_effect_ps",entry->at("exposed_media_wait_ps")}};
    }
    return {{"status","passed"},{"PTC01",mock},{"zero_delay",zero},{"PTC02",base},{"PTC03",held},{"PTC04",negatives}};
}
}
