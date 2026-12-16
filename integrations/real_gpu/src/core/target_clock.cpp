#include "target_clock.hpp"
#include <algorithm>
#include <limits>

namespace gpu_ra::core {
namespace {
U64 tick(U64 t) {if(t==std::numeric_limits<U64>::max()) fail("TARGET_TICK_REGRESSION",8);return t;}
}
std::vector<Tile> embedding_tiles(const std::string& storage,U64 columns,U64 stride,U64 valid,
                                  U64 generation,const std::vector<U64>& tokens) {
    if(!columns || stride!=multiply(columns,2) || !valid || valid%stride) fail("CLOCK_SCOPE_UNSUPPORTED",3);
    std::vector<Tile> out;
    for(size_t t=0;t<tokens.size();++t) {
        if(tokens[t]>=valid/stride) fail("TILE_PLAN_MISMATCH",8);
        for(U64 c=0;c<columns;) {
            const auto offset=add(multiply(tokens[t],stride),multiply(c,2));
            const auto n=std::min<U64>({32,columns-c,(4096-offset%4096)/2});
            if(!n || add(offset,multiply(2,n))>valid) fail("TILE_PLAN_MISMATCH",8);
            out.push_back({std::to_string(t)+"/"+std::to_string(c),storage,t,c,n,offset,offset/4096,generation});
            c+=n;
        }
    }
    return out;
}
void clock_capability(const std::string& access,const std::string& clock) {
    if((access=="region_ready_per_epoch_v1" && clock=="serialized_target_v1") ||
       (access=="page_first_touch_per_epoch_v1" && (clock=="ptx_serial_tile_target_v1" || clock=="live_ptx_wall"))) return;
    fail("UNSUPPORTED_CLOCK_COMBINATION",3);
}
void check_tile(const Tile& a,const Tile& b) {
    if(a.id!=b.id || a.storage!=b.storage || a.token!=b.token || a.first!=b.first || a.lanes!=b.lanes ||
       a.offset!=b.offset || a.page!=b.page || a.generation!=b.generation) fail("TILE_PLAN_MISMATCH",8);
}
void require_serial_execution(bool scalar,bool single_stream,bool pdl_off,bool graphs_off) {
    if(!scalar) fail("CLOCK_SCOPE_UNSUPPORTED",3);
    if(!single_stream || !pdl_off || !graphs_off) fail("UNSUPPORTED_PTX_TARGET_EXECUTION",3);
}
void require_native_module(bool instrumented,bool partition_matches) {
    if(instrumented || !partition_matches) fail("NATIVE_PROFILE_INSTRUMENTED",5);
}
void require_ready_only(const std::string& policy) {
    if(policy!="ready_only_v1") fail("TARGET_WALL_CLOCK_DEPENDENCY",8);
}
void check_source_lane(const Tile& tile,U64 base,U64 bytes,U64 lane,U64 width,U64 actual) {
    const auto offset=add(tile.offset,multiply(2,lane));
    if(lane>=tile.lanes || width!=2 || add(offset,width)>bytes || offset/4096!=tile.page ||
       actual!=add(base,offset)) fail("TILE_PLAN_MISMATCH",8);
}
void check_profile(const std::string& expected,const std::string& actual,const std::vector<CostRow>& rows,
                   const std::vector<std::string>& boundaries) {
    if(actual!=expected) fail("PROFILE_IDENTITY_MISMATCH",5);
    if(rows.size()!=boundaries.size()) fail("PROFILE_BOUNDARY_MISMATCH",8);
    for(size_t i=0;i<rows.size();++i) if(rows[i].id!=boundaries[i]) fail("PROFILE_BOUNDARY_MISMATCH",8);
}
TargetClock::TargetClock(U64 origin,std::vector<CostRow> rows,std::function<void(U64)> advance,std::shared_ptr<Evidence> evidence,bool retain):
    rows_(std::move(rows)),origin_(tick(origin)),now_(origin),advance_(std::move(advance)),
    evidence_(evidence?std::move(evidence):std::make_shared<Evidence>()),retain_events_(retain) {event("INITIALIZATION");}
void TargetClock::event(const char* type,const std::string& key,const Json& fields) {
    Json e={{"event",name(event_id(type))},{"event_seq",std::to_string(event_seq_++)},{"epoch",std::to_string(epoch_)},{"target_ps",std::to_string(now_)}};
    if(!key.empty()) e["dependency"]=key;
    if(!consumer_.empty()) {e["consumer_occurrence"]=consumer_;e["consumer_ticket"]=std::to_string(consumer_ticket_);}
    if(tile_) {
        const auto& t=tile_->tile;e["tile_occurrence"]=t.id;e["storage_id"]=t.storage;e["generation"]=std::to_string(t.generation);
        e["page"]=std::to_string(t.page);e["offset"]=std::to_string(t.offset);e["active_lanes"]=std::to_string(t.lanes);
    }
    e.update(fields);evidence_->append(e);if(retain_events_) events_.push_back(std::move(e));
}
void TargetClock::begin(U64 epoch) {
    if(active_ || pending_ || tile_ || (epoch_ && epoch<=epoch_)) fail("TILE_LIFECYCLE_MISMATCH",8);
    active_=true;epoch_=epoch;ready_.clear();ready_parents_.clear();attached_.clear();event("EPOCH_BEGIN");
}
void TargetClock::consume(const std::string& name,bool tile) {
    if(!active_ || pending_ || cursor_>=rows_.size() || rows_[cursor_].id!=name || rows_[cursor_].tile!=tile)
        fail("PROFILE_BOUNDARY_MISMATCH",8);
    const auto value=rows_[cursor_].cost;
    const U64 after=tick(add(now_,value));advance_(after);now_=after;compute_=add(compute_,value);++cursor_;
    event("COMPUTE_CONSUMED",name,{{"cost_ps",std::to_string(value)},{"row_kind",tile?"tile":"window"}});
}
void TargetClock::compute(const std::string& name) {
    if(tile_ || (cursor_<rows_.size() && rows_[cursor_].tile && rows_[cursor_].id==name)) fail("TILE_LIFECYCLE_MISMATCH",8);
    consume(name,false);
}
void TargetClock::arm(const Tile& tile,bool fine) {
    if(!active_ || tile_ || pending_) fail("TILE_LIFECYCLE_MISMATCH",8);
    if(!tile.lanes || tile.lanes>32 || tile.offset/4096!=tile.page ||
       (add(tile.offset,multiply(2,tile.lanes))-1)/4096!=tile.page) fail("MULTIPLE_MANAGED_PAGES_PER_TILE",3);
    tile_=Ticket{tile,tile_read(tile,fine).key};
    event("TILE_ARMED");
}
void TargetClock::launch(const std::string& proof) {
    if(!tile_ || tile_->launched) fail("TILE_LIFECYCLE_MISMATCH",8);
    if(proof!="host_api_success" && proof!="verified_active_ticket_device_trigger") fail("TILE_LIFECYCLE_MISMATCH",8);
    tile_->launched=true;event("TILE_LAUNCHED",{},{{"launch_proof_kind",proof}});
}
bool TargetClock::ready(const std::string& key) const {return ready_.count(key)!=0;}
void TargetClock::trigger(const std::string& key,U64 offered,const Json& descriptor) {
    if(!tile_ || tile_->key!=key || tile_->triggered || ready(key)) fail("UNEXPECTED_PTX_REQUEST",6);
    if(offered!=now_) fail("TARGET_ARRIVAL_MISMATCH",8);
    // The device miss itself proves successful submission when the host API has yet to return.
    if(!tile_->launched) launch("verified_active_ticket_device_trigger");
    tile_->triggered=true;event("PTX_PAGE_TRIGGERED",key,descriptor);offer(key,offered,descriptor);
}
void TargetClock::offer(const std::string& key,U64 offered,const Json& descriptor) {
    if(!active_ || pending_ || ready(key) || (tile_ && (!tile_->triggered || tile_->key!=key))) fail("UNEXPECTED_PTX_REQUEST",6);
    if(offered!=now_) fail("TARGET_ARRIVAL_MISMATCH",8);
    pending_=Parent{key,offered};auto fields=descriptor;fields["offered_ps"]=std::to_string(offered);
    fields["parent_id"]=std::to_string(parents_+1);event("READ_SUBMITTED",key,fields);
}
void TargetClock::completion(U64 actual,U64 recorded,U64 backend_frontier) {
    if(!pending_ || pending_->complete) fail("DUPLICATE_COMPLETION",6);
    if(actual<pending_->offered) fail("TARGET_TICK_REGRESSION",8);
    if(recorded!=actual) fail("COMPLETION_TICK_MISMATCH",8);
    if(backend_frontier!=actual) fail("TARGET_FRONTIER_OVERRUN",8);
    wait_=add(wait_,actual-now_);now_=tick(actual);pending_->complete=true;++parents_;
    event("READ_COMPLETED",pending_->key,{{"parent_id",std::to_string(parents_)},{"completed_ps",std::to_string(actual)},{"status","success"}});
}
void TargetClock::publish(const std::string& key) {
    if(!pending_ || !pending_->complete || pending_->key!=key) fail("PTX_READY_PUBLISHED_EARLY",8);
    ready_.insert(key);ready_parents_[key]=parents_;pending_.reset();
    event("READY_PUBLISHED",key,{{"parent_id",std::to_string(parents_)},{"publication_kind",tile_?"gpu_page_ready":"region_host_ready"}});
}
void TargetClock::dependency(const std::string& key,U64 epoch) {
    if(!ready(key) || epoch!=epoch_ || (tile_ && (tile_->key!=key || !tile_->launched || tile_->attached)))
        fail("PTX_TARGET_DEPENDENCY_MISMATCH",8);
    if(tile_) {tile_->attached=true;if(!tile_->triggered) ++reuses_;}
    const bool cold=attached_.insert(key).second;
    event("READY_DEPENDENCY",key,{{"parent_id",std::to_string(ready_parents_.at(key))},{"dependency_kind",cold?"cold":"same_epoch_reuse"}});
}
void TargetClock::done(const std::string& row) {
    if(!tile_ || !tile_->launched) fail("TILE_LIFECYCLE_MISMATCH",8);
    if(!ready(tile_->key)) fail("MISSING_PTX_REQUEST",6);
    if(!tile_->attached || pending_) fail("PTX_TARGET_DEPENDENCY_MISMATCH",8);
    event("TILE_GPU_COMPLETED");consume(row,true);event("TILE_COMPLETED");tile_.reset();
}
void TargetClock::end() {
    if(pending_) fail("PENDING_REQUESTS_REMAIN",6);
    if(!active_ || tile_ || consumer_ticket_) fail("TILE_LIFECYCLE_MISMATCH",8);
    event("EPOCH_END");active_=false;
}
void TargetClock::before_consumer(const std::string& id,U64 ticket) {
    if(!active_ || consumer_ticket_ || !ticket || id.empty()) fail("TILE_LIFECYCLE_MISMATCH",8);
    consumer_=id;consumer_ticket_=ticket;event("CONSUMER_ADMITTED");
}
void TargetClock::after_consumer(U64 ticket) {
    if(!ticket || consumer_ticket_!=ticket || tile_ || pending_) fail("TILE_LIFECYCLE_MISMATCH",8);
    event("CONSUMER_COMPLETED");consumer_.clear();consumer_ticket_=0;
}
void TargetClock::run_end(U64 terminal) {
    if(finished_ || terminal<now_) fail("TARGET_FRONTIER_OVERRUN",8);
    auto final=result(true);event("RUN_END",{},{{"target_end_ps",std::to_string(now_)},{"terminal_tick_ps",std::to_string(terminal)}});
    evidence_->finish(final);finished_=true;
}
Json TargetClock::result(bool final) const {
    if(final && (pending_ || tile_ || active_ || cursor_!=rows_.size())) fail("PROFILE_BOUNDARY_MISMATCH",8);
    if(now_-origin_!=add(compute_,wait_)) fail("TARGET_FRONTIER_OVERRUN",8);
    return {{"end_ps",std::to_string(now_)},{"elapsed_ps",std::to_string(now_-origin_)},{"compute_ps",std::to_string(compute_)},
        {"exposed_media_wait_ps",std::to_string(wait_)},{"parent_reads_completed",std::to_string(parents_)},
        {"ready_reuses",std::to_string(reuses_)},{"pending",pending_?"1":"0"}};
}
}
