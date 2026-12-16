#pragma once
#include "region_session.hpp"
#include "media_backend.hpp"
#include <algorithm>
#include <fstream>

namespace gpu_ra::core {
// The adapter reports a real device request, actual device publication and synchronized completion separately.
class PageSession {
    RegionBinding storage_;
    U64 epoch_=0,ordinal_=0,parent_=0,site_,cursor_=0;
    std::vector<std::pair<U64,Tile>> planned_;
    std::optional<Tile> current_;
    DeliverWeights deliver_;
    bool fine_=false;
    bool triggered_=false,published_=false,launched_=false;
    std::string key_;
    std::unique_ptr<hbflab::TimingBackend> backend_;
    std::unique_ptr<TargetClock> clock_;
public:
    PageSession(const std::filesystem::path& config,const RegionBinding& storage,const Json& plan,
                std::vector<CostRow> costs,TraceOptions trace,const MediaSettings* prepared=nullptr,DeliverWeights transfer={}):storage_(storage),site_(number(plan.at("source_site"))),deliver_(std::move(transfer)) {
        Json j;
        if(!prepared) {std::ifstream in(config);if(!in) fail("MISSING_MEDIA_CONFIG",4);j=Json::parse(in);}
        page_service::PlatformConfig media{4,65536,2000000000};
        if(!prepared && has_media_ini(j)) media.session_file=config.c_str();
        else if(!prepared) media={j.at("pages_per_block"),j.at("blocks_per_bank"),j.at("max_events_per_batch")};
        auto options=gpu_ra::backend_options(media);
        if(prepared) {options.media=*prepared;options.geometry=resolved_media(*prepared).values().device.geometry;}
        if(options.media.data_mode!="timing_only" && !deliver_) fail("EXTERNAL_WEIGHT_EXECUTOR_REQUIRED",3);
        options.target_parent_yield=true;
        fine_=options.media.configured();
        backend_=std::make_unique<hbflab::TimingBackend>(options);
        gpu_ra::reserve_layout(*backend_,options,{{storage.logical,storage.valid}});const auto origin=backend_->target_frontier();
        auto& h=trace.header;h["origin_ps"]=std::to_string(origin.tick);h["storage"]=storage.id;h["logical"]=std::to_string(storage.logical);
        h["valid"]=std::to_string(storage.valid);h["source_site"]=std::to_string(site_);
        h["origin_backend"]={{"causal_continuation",origin.causal_continuation},{"host_drained",origin.host_drained},{"device_drained",origin.device_drained},
            {"next_event_ps",origin.next_event?Json(std::to_string(*origin.next_event)):Json(nullptr)}};
        h["media"]={{"pages_per_block",std::to_string(media.pages_per_block)},{"blocks_per_bank",std::to_string(media.blocks_per_bank)},{"max_events",std::to_string(media.max_events)}};
        if(options.media.configured()) h.update(media_evidence_header(options.media));
        h["costs"]=Json::array();for(auto& c:costs)h["costs"].push_back({{"boundary",c.id},{"cost_ps",std::to_string(c.cost)},{"tile",c.tile}});
        for(const auto& phase:plan.at("tile_plan")){
            if(phase.at("storage")!=storage.id) fail("TILE_PLAN_MISMATCH",8);
            const auto epoch=number(phase.at("epoch"));
            std::vector<U64> indices;for(const auto& s:phase.at("indices")) indices.push_back(number(s));
            auto geometry=embedding_tiles(storage.id,number(phase.at("columns")),number(phase.at("row_stride")),storage.valid,storage.generation,indices);
            if(geometry.size()!=phase.at("tiles").size()) fail("TILE_PLAN_MISMATCH",8);
            for(size_t i=0;i<geometry.size();++i){
                auto t=geometry[i];t.id=std::to_string(epoch)+"/"+t.id;const auto& p=phase.at("tiles").at(i);
                check_tile(t,{p.at("id"),storage.id,number(p.at("t")),number(p.at("c")),number(p.at("n")),number(p.at("offset")),number(p.at("page")),number(p.at("generation"))});
                planned_.emplace_back(epoch,t);
            }
        }
        clock_=std::make_unique<TargetClock>(origin.tick,std::move(costs),[this](U64 t){backend_->advance_target_compute_to(t);},std::make_shared<Evidence>(std::move(trace)),false);
    }
    U64 origin() const {return clock_->now();}
    void begin(U64 e){clock_->begin(e);epoch_=e;}
    void consumer(const std::string& id,U64 t){clock_->before_consumer(id,t);}
    void compute(const std::string& row){clock_->compute(row);}
    U64 arm(const Json& p){
        if(current_ || cursor_>=planned_.size() || planned_[cursor_].first!=epoch_) fail("TILE_LIFECYCLE_MISMATCH",8);
        const auto& t=planned_[cursor_].second;
        check_tile(t,{p.at("id"),p.at("storage"),number(p.at("t")),number(p.at("c")),number(p.at("n")),number(p.at("offset")),number(p.at("page")),number(p.at("generation"))});
        clock_->arm(t,fine_);current_=t;triggered_=false;published_=false;launched_=false;
        key_=tile_read(t,fine_).key;return ++ordinal_;
    }
    void observe(U64 ticket,const Json& p){
        if(!current_ || !ticket || ticket!=ordinal_ || number(p.at("epoch"))!=epoch_ || number(p.at("generation"))!=current_->generation ||
           number(p.at("page"))!=current_->page || number(p.at("source_site"))!=site_) fail("UNEXPECTED_PTX_REQUEST",6);
        const auto kind=p.at("event");
        if(kind=="device_trigger"){
            if(!p.at("device_request_observed").get<bool>() || triggered_ || clock_->ready(key_)) fail("UNEXPECTED_PTX_REQUEST",6);
            auto demand=tile_read(*current_,fine_);
            auto offset=demand.offset,logical=add(storage_.logical,offset),offered=clock_->now();
            clock_->trigger(key_,offered,{{"logical",std::to_string(logical)},{"valid_bytes",std::to_string(std::min<U64>(demand.bytes,storage_.valid-offset))},
                {"service_bytes",std::to_string(demand.bytes)},{"source_site",std::to_string(site_)}});
            auto r=backend_->target_read(++parent_,offered,logical,static_cast<std::uint32_t>(demand.bytes));if(r.status!=hbflab::Status::Ok || r.begin_ps!=offered) fail("MISSING_COMPLETION",6);
            clock_->completion(r.end_ps,r.end_ps,backend_->now_ps());
            if(deliver_) deliver_(storage_.id,offset,std::min<U64>(demand.bytes,storage_.valid-offset));
            triggered_=true;launched_=true;
        }else if(kind=="ready_published"){
            if(!triggered_ || published_ || !p.at("system_release_performed").get<bool>()) fail("PTX_READY_PUBLISHED_EARLY",8);
            clock_->publish(key_);published_=true;
        }else if(kind=="host_launch_returned"){
            if(!p.at("success").get<bool>()) fail("TILE_LIFECYCLE_MISMATCH",8);
            if(!launched_) {clock_->launch();launched_=true;}
        }else fail("UNKNOWN_TRACE_EVENT",2);
    }
    void done(U64 ticket,const Json& p){
        if(!current_ || ordinal_!=ticket || !ticket || !p.at("synchronized").get<bool>() ||
           number(p.at("actual_source_loads"))!=current_->lanes || number(p.at("fault"))!=0) fail("TILE_PLAN_MISMATCH",8);
        if(!clock_->ready(key_)) fail("MISSING_PTX_REQUEST",6);
        if(!launched_) fail("TILE_LIFECYCLE_MISMATCH",8);
        clock_->dependency(key_,epoch_);clock_->done(current_->id);++cursor_;current_.reset();
    }
    void complete(U64 t){clock_->after_consumer(t);}
    void end(){if(cursor_<planned_.size() && planned_[cursor_].first==epoch_) fail("MISSING_PTX_REQUEST",6);clock_->end();}
    Json snapshot() const{return clock_->result(false);}
    Json finish(){if(current_ || cursor_!=planned_.size()) fail("TILE_PLAN_MISMATCH",8);
        auto r=clock_->result(true);backend_->finish_target();clock_->run_end(backend_->now_ps());
        if(const auto stats=backend_->statistics(); !stats.configured_result.is_null()) r["media_statistics"]=stats.configured_result;
        r["target_valid"]=true;r["target_gpu_media_time_ps"]=r.at("elapsed_ps");r["hashes"]=clock_->hashes();return r;}
};
}
