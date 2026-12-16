#include "region_session.hpp"
#include "region_media.hpp"
#include <chrono>
#include <fstream>
#include <thread>
#include <sstream>

namespace gpu_ra::core {
using Steady=std::chrono::steady_clock;
struct RegionSession::Impl {
    using Bridge=RegionMedia;
    std::unique_ptr<Bridge> bridge;
    std::unique_ptr<TargetClock> clock;
    std::map<std::string,RegionBinding> rows;
    std::set<std::string> active_storage,consumed;
    U64 origin=0,epoch=0,ticket=0,next_ticket=1,hold=0,initial_ns=0,ready_reuse=0,subrequests=0;
    Json holds=Json::array(),initialization=Json::array(),consumers=Json::array();
    bool finished=false;
    DeliverWeights deliver;
    Impl(const std::filesystem::path& config,const std::vector<RegionBinding>& bindings,std::vector<CostRow> costs,U64 h,TraceOptions trace,const MediaSettings* prepared,DeliverWeights transfer):hold(h),deliver(std::move(transfer)) {
        if(h && h!=20000000) fail("NONCANONICAL_OR_INVALID_FIELD",2);
        auto resolved=[&] {
            if(prepared) {
                trace.header.update(media_evidence_header(*prepared));
                return resolved_media(*prepared);
            }
            std::ifstream input(config);if(!input) fail("MISSING_MEDIA_CONFIG",4);
            input >> std::ws;
            if(input.peek()=='{') {
                const auto settings=read_media_settings(Json::parse(input),config.parent_path());
                trace.header.update(media_evidence_header(settings));
                return resolved_media(settings);
            }
            return hbf_eventlab::resolve_configuration(hbf_eventlab::read_configuration(input,config.u8string()));
        }();
        std::ostringstream effective;hbf_eventlab::write_effective_configuration(effective,resolved);
        trace.header["effective_ini"]=effective.str();trace.header["clock"]="serialized_target_v1";
        if(trace.header.value("data_mode",std::string("timing_only"))!="timing_only" && !deliver) fail("EXTERNAL_WEIGHT_EXECUTOR_REQUIRED",3);
        trace.header["regions"]=Json::array();trace.header["costs"]=Json::array();
        for(const auto& r:costs) trace.header["costs"].push_back({{"boundary",r.id},{"cost_ps",std::to_string(r.cost)},{"tile",r.tile}});
        std::vector<hbf_eventlab::TensorRegion> regions;
        for(const auto& item:bindings) {
            if(!item.valid || !rows.emplace(item.id,item).second) fail("UNKNOWN_ALIAS_OVERLAP",3);
            regions.push_back({item.id,hbf_eventlab::GlobalByteAddress{item.logical},align(item.valid,64),1});
            trace.header["regions"].push_back({{"storage",item.id},{"logical",std::to_string(item.logical)},{"valid",std::to_string(item.valid)},
                {"generation",std::to_string(item.generation)}});
        }
        auto begin=Steady::now();
        bridge=std::make_unique<Bridge>(resolved,regions,trace.header,prepared?prepared->data_port:nullptr);
        for(const auto& b:bindings) {
            const auto r=bridge->initialize(b.id);
            if(!r.complete || !r.success || !r.completed || r.registered_globals!=r.finished_globals) fail("INITIALIZATION_FAILED",6);
            initialization.push_back({{"storage",b.id},{"offered_ps",std::to_string(r.offered.value)},{"completed_ps",std::to_string(r.completed->value)},
                {"globals",std::to_string(r.finished_globals)}});
        }
        initial_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(Steady::now()-begin).count();
        bridge->initialized();
        origin=bridge->now().value;
        trace.header["initialization"]=initialization;trace.header["origin_ps"]=std::to_string(origin);
        clock=std::make_unique<TargetClock>(origin,std::move(costs),[this](U64 next){
            const auto now=bridge->now().value;
            if(next<now) fail("TARGET_TICK_REGRESSION",8);
            const auto progressed=bridge->advance_compute(hbf_eventlab::Tick{next-now});
            if(!progressed.success || progressed.at.value!=next) fail("TARGET_FRONTIER_OVERRUN",8);
        },std::make_shared<Evidence>(std::move(trace)),false);
    }
};
RegionSession::RegionSession(const std::filesystem::path& config,std::vector<RegionBinding> bindings,std::vector<CostRow> costs,U64 h,TraceOptions trace,const MediaSettings* prepared,DeliverWeights transfer):
    s_(std::make_unique<Impl>(config,bindings,std::move(costs),h,std::move(trace),prepared,std::move(transfer))) {}
RegionSession::~RegionSession()=default;
U64 RegionSession::origin() const {return s_->origin;}
Json RegionSession::snapshot() const {return s_->clock->result(false);}
void RegionSession::begin(U64 e) {
    auto& s=*s_;if(s.ticket || s.finished) fail("PENDING_REQUESTS_REMAIN",6);
    s.clock->begin(e);s.epoch=e;s.consumed.clear();
}
void RegionSession::compute(const std::string& b) {s_->clock->compute(b);}
U64 RegionSession::admit(const std::string& occurrence,const std::vector<std::string>& storages) {
    auto& s=*s_;if(s.ticket || storages.empty()) fail("UNKNOWN_SELECTED_DISPATCH",3);
    s.ticket=s.next_ticket++;
    s.clock->before_consumer(occurrence,s.ticket);
    s.consumers.push_back({{"type","CONSUMER_ADMITTED"},{"occurrence",occurrence},{"ticket",std::to_string(s.ticket)},
        {"epoch",std::to_string(s.epoch)},{"target_ps",std::to_string(s.clock->now())}});
    for(const auto& id:storages) {
        const auto it=s.rows.find(id);if(it==s.rows.end()) fail("UNKNOWN_SELECTED_DISPATCH",3);
        if(!s.active_storage.insert(id).second) continue;
        const auto key=id+"/"+std::to_string(it->second.generation);
        if(!s.clock->ready(key)) {
            const auto& view=it->second;
            s.clock->offer(key,s.clock->now(),{{"storage_id",id},{"generation",std::to_string(view.generation)},
                {"logical",std::to_string(view.logical)},{"valid_bytes",std::to_string(view.valid)},{"service_bytes",std::to_string(align(view.valid,64))}});
            const auto r=s.bridge->access(id,0,align(view.valid,64));
            if(!r.success || !r.complete || !r.completed || r.offered.value!=s.clock->now() || r.finished_globals!=r.registered_globals)
                fail("MISSING_COMPLETION",6);
            s.subrequests=add(s.subrequests,r.finished_globals);
            s.clock->completion(r.completed->value,r.completed->value,s.bridge->now().value);
            if(s.hold) {
                const auto t=Steady::now();std::this_thread::sleep_until(t+std::chrono::nanoseconds(s.hold));
                const auto elapsed=std::chrono::duration_cast<std::chrono::nanoseconds>(Steady::now()-t).count();
                s.holds.push_back({{"epoch",std::to_string(s.epoch)},{"storage",id},{"requested_ns",std::to_string(s.hold)},{"observed_ns",std::to_string(elapsed)}});
            }
            if(s.deliver) s.deliver(id,0,view.valid);
            s.clock->publish(key);
        }else ++s.ready_reuse;
        s.clock->dependency(key,s.epoch);s.consumed.insert(id);
    }
    return s.ticket;
}
void RegionSession::complete(U64 t) {
    auto& s=*s_;if(!t || s.ticket!=t) fail("PTX_TARGET_DEPENDENCY_MISMATCH",8);
    s.consumers.push_back({{"type","CONSUMER_COMPLETED"},{"ticket",std::to_string(t)},{"epoch",std::to_string(s.epoch)},{"target_ps",std::to_string(s.clock->now())}});
    s.clock->after_consumer(t);s.ticket=0;s.active_storage.clear();
}
bool RegionSession::permitted(const std::string& id) const{return s_->ticket && s_->active_storage.count(id);}
void RegionSession::end() {
    auto& s=*s_;if(s.ticket) fail("PENDING_REQUESTS_REMAIN",6);
    if(s.consumed.size()!=s.rows.size()) fail("UNEXERCISED_REQUIRED_STORAGE",6);
    s.clock->end();
}
Json RegionSession::finish() {
    auto& s=*s_;if(s.finished) fail("PENDING_REQUESTS_REMAIN",6);
    auto out=s.clock->result(true);const auto t=Steady::now();const auto r=s.bridge->finish();
    if(auto stats=s.bridge->statistics(); !stats.is_null()) out["media_statistics"]=std::move(stats);
    s.finished=true;
    s.clock->run_end(r);
    out.update(Json{{"valid",true},{"target_gpu_media_time_ps",out.at("elapsed_ps")},{"target_native_reference_ps",out.at("compute_ps")},
        {"target_media_effect_ps",out.at("exposed_media_wait_ps")},{"origin_ps",std::to_string(s.origin)},{"ready_reuses",std::to_string(s.ready_reuse)},
        {"terminal_tick_ps",std::to_string(r)},{"initialization",s.initialization},{"initialization_ns",std::to_string(s.initial_ns)},
        {"finish_ns",std::to_string(std::chrono::duration_cast<std::chrono::nanoseconds>(Steady::now()-t).count())},
        {"read_globals",std::to_string(s.subrequests)},{"holds",s.holds},{"hashes",s.clock->hashes()},
        {"semantic_sha256",s.clock->hashes().at("target_semantic_hash")},{"consumers",s.consumers}});
    return out;
}
}
