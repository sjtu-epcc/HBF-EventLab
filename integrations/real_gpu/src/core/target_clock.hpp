#pragma once
#include "storage.hpp"
#include "evidence.hpp"
#include <functional>
#include <optional>

namespace gpu_ra::core {
struct CostRow {std::string id;U64 cost;bool tile=false;};
struct Tile {std::string id,storage;U64 token,first,lanes,offset,page,generation;};
struct TileRead { std::string key; U64 offset,bytes; };
inline TileRead tile_read(const Tile& tile,bool fine) {
    auto key=tile.storage+"/"+std::to_string(tile.generation)+"/"+std::to_string(tile.page);
    if(!fine) return {key,tile.page*4096,4096};
    const auto bytes=tile.lanes*2;
    return {key+"/"+std::to_string(tile.offset)+"/"+std::to_string(bytes),tile.offset,bytes};
}
void check_tile(const Tile& expected,const Tile& actual);
void require_serial_execution(bool scalar_f16_getrows,bool single_stream,bool pdl_compiled_off,bool graphs_disabled);
void require_native_module(bool instrumented,bool arithmetic_partition_matches);
void require_ready_only(const std::string& release_policy);
void check_source_lane(const Tile&,U64 base,U64 bytes,U64 lane,U64 width,U64 actual);
std::vector<Tile> embedding_tiles(const std::string& storage,U64 columns,U64 stride,U64 valid,
                                  U64 generation,const std::vector<U64>& tokens);
void clock_capability(const std::string& access,const std::string& clock);
void check_profile(const std::string& expected,const std::string& actual,const std::vector<CostRow>&,
                   const std::vector<std::string>& boundaries);
class TargetClock {
public:
    TargetClock(U64 origin,std::vector<CostRow>,std::function<void(U64)> advance,std::shared_ptr<Evidence> evidence={},bool retain=true);
    U64 now() const {return now_;}
    void begin(U64 epoch);
    void compute(const std::string& row);
    void arm(const Tile&,bool fine=false);
    void launch(const std::string& proof="host_api_success");
    void trigger(const std::string& key,U64 offered,const Json& descriptor=Json::object());
    bool ready(const std::string& key) const;
    void offer(const std::string& key,U64 offered,const Json& descriptor=Json::object());
    void completion(U64 actual,U64 recorded,U64 backend_frontier);
    void publish(const std::string& key);
    void dependency(const std::string& key,U64 epoch);
    void done(const std::string& row);
    void end();
    void before_consumer(const std::string& id,U64 ticket);
    void after_consumer(U64 ticket);
    void run_end(U64 terminal);
    Json hashes() const {return evidence_->summary();}
    Json result(bool final) const;
    const Json& events() const {return events_;}
private:
    struct Ticket {Tile tile;std::string key;bool launched=false,triggered=false,attached=false;};
    struct Parent {std::string key;U64 offered;bool complete=false;};
    void consume(const std::string& row,bool tile);
    void event(const char* type,const std::string& key={},const Json& fields=Json::object());
    std::vector<CostRow> rows_;size_t cursor_=0;
    U64 origin_,now_,epoch_=0,compute_=0,wait_=0,parents_=0,reuses_=0;
    std::function<void(U64)> advance_;
    bool active_=false;
    std::optional<Ticket> tile_;std::optional<Parent> pending_;
    std::set<std::string> ready_;
    std::map<std::string,U64> ready_parents_;
    std::set<std::string> attached_;
    std::string consumer_;
    U64 consumer_ticket_=0,event_seq_=0;
    std::shared_ptr<Evidence> evidence_;
    bool retain_events_,finished_=false;
    Json events_=Json::array();
};
}
