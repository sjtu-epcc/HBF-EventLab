#include "live_evidence.hpp"
#include "media_backend.hpp"
#include "media_trace.hpp"
#include "sha256.hpp"
#include <algorithm>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <sstream>
namespace gpu_ra::core {
namespace {
namespace fs=std::filesystem;
std::string contents(const fs::path& p,U64 max){
    if(!fs::is_regular_file(p) || fs::file_size(p)>max) fail("TRACE_TRUNCATED",9);
    std::ifstream stream(p,std::ios::binary);std::string s((std::istreambuf_iterator<char>(stream)),{});if(s.size()!=fs::file_size(p)) fail("TRACE_TRUNCATED",9);return s;
}
struct Live {
    Evidence evidence;
    const Recorded* replay;
    U64 seq=0,epoch=0,parents=0,batches=0;
    explicit Live(TraceOptions opt,const Recorded* r=nullptr):evidence(std::move(opt)),replay(r){}
    void emit(Event id,Json e=Json::object()){
        e["event"]=name(id);e["event_seq"]=std::to_string(seq);e["epoch"]=std::to_string(epoch);
        if(replay){
            if(seq>=replay->events.size()) fail("TRACE_TRUNCATED",9);
            auto got=replay->events.at(seq);got.erase("run_id");got.erase("event_vocabulary_id");
            if(got!=e) fail(id==Event::ReadCompleted?"COMPLETION_TICK_MISMATCH":"LIVE_DEPENDENCY_MISMATCH",8);
        }
        evidence.append(e);++seq;
    }
    void advance(U64 e){
        if(e==epoch) return;
        if(e!=epoch+1) fail("MISSING_COMPLETION",6);
        if(epoch) emit(Event::EpochEnd);
        epoch=e;emit(Event::EpochBegin);
    }
    U64 unit=4096;
    void input(const MediaRecord& r){
        if(r.request!=++parents || r.batch!=batches || r.bytes!=unit || r.logical%unit) fail("UNEXPECTED_PTX_REQUEST",6);
        emit(Event::ReadSubmitted,{{"parent_id",std::to_string(r.request)},{"batch",std::to_string(r.batch)},{"slot",std::to_string(r.slot)},
            {"logical",std::to_string(r.logical)},{"bytes",std::to_string(unit)},{"offered_ps",std::to_string(r.arrival)}});
    }
    void completion(const MediaRecord& r){
        if(r.status!=static_cast<U64>(hbflab::Status::Ok)) fail("MISSING_COMPLETION",6);
        emit(Event::ReadCompleted,{{"parent_id",std::to_string(r.request)},{"completion_order",std::to_string(r.completion_order)},{"begin_ps",std::to_string(r.begin)},
             {"completed_ps",std::to_string(r.end)},{"sectors",std::to_string(r.sectors)},{"status","success"}});
        emit(Event::ReadyPublished,{{"parent_id",std::to_string(r.request)},{"publication_kind","gpu_page_ready"},{"logical",std::to_string(r.logical)}});
    }
    Json finish(U64 terminal){
        if(epoch) emit(Event::EpochEnd);
        Json result={{"method","ptx"},{"scope","media"},{"clock","live_ptx_wall"},{"requests",std::to_string(parents)},
            {"epochs",std::to_string(epoch)},{"batches",std::to_string(batches)},{"terminal_media_ps",std::to_string(terminal)},{"drained",true},
            {"target_valid",false},{"target_gpu_media_time_ps",nullptr},{"reason","LIVE_DIAGNOSTIC_MODE"}};
        emit(Event::RunEnd,{{"terminal_media_ps",std::to_string(terminal)}});evidence.finish(result);
        if(replay && (seq!=replay->events.size() || result!=replay->footer.at("terminal") || evidence.summary()!=replay->footer.at("summary"))) fail("TRACE_ARTIFACT_MISMATCH",5);
        result["status"]="passed";result["hashes"]=evidence.summary();result["replay_complete"]=replay!=nullptr;return result;
    }
};
}
Json write_live(const std::filesystem::path& dir,TraceOptions opt){
    const auto hraw=contents(dir/"header.json",16*1024*1024);const auto hdr=parse(hraw),footer=parse(contents(dir/"status.json",65536));
    if(hdr.at("schema")!="gpu-ra.media.v1" || !footer.at("complete").get<bool>() || hdr.at("record_bytes")!=sizeof(MediaRecord)) fail("TRACE_TRUNCATED",9);
    auto& h=opt.header;h["clock"]="live_ptx_wall";h["access_semantics"]="page_first_touch_per_epoch_v1";
    if(hdr.contains("effective_ini")) h.update(media_evidence_header(read_media_settings(hdr)));
    h["media"]=Json::object();h["ranges"]=Json::array();
    for(const auto* k:{"pages_per_block","blocks_per_bank","max_events_per_batch"})h["media"][k]=std::to_string(hdr.at("media").at(k).get<U64>());
    for(const auto& p:hdr.at("ranges")) h["ranges"].push_back({{"storage",p.at("name")},{"logical",std::to_string(p.at("logical").get<U64>())},{"valid",std::to_string(p.at("bytes").get<U64>())}});
    h["capture_schema"]=hdr.at("schema");h["capture_sha256"]=footer.at("chain");
    const auto limit=hdr.at("chunk_records").get<U64>();if(!limit || limit>8192) fail("TRACE_TRUNCATED",9);
    Live obj(std::move(opt));obj.unit=hdr.value("gpu_request_bytes",4096u);obj.emit(Event::Initialization);
    std::string chain=hbflab::sha256(hraw);std::vector<MediaRecord> cohort;U64 bytes=0;
    auto flush=[&]{
        if(cohort.empty()) return;obj.advance(cohort.front().epoch+1);
        for(size_t i=0;i<cohort.size();++i){const auto& r=cohort[i];
            if(r.epoch+1!=obj.epoch || r.slot!=i || r.predecessor!=(obj.batches?obj.batches-1:UINT64_MAX)) fail("LIVE_DEPENDENCY_MISMATCH",8);obj.input(r);}
        std::sort(cohort.begin(),cohort.end(),[](const auto& a,const auto& b){return a.completion_order<b.completion_order;});
        for(size_t i=0;i<cohort.size();++i){if(cohort[i].completion_order!=i+1) fail("DUPLICATE_COMPLETION",6);obj.completion(cohort[i]);}
        ++obj.batches;cohort.clear();
    };
    for(U64 i=0;i<footer.at("chunks").get<U64>();++i){
        std::ostringstream name;name<<"chunk-"<<std::setw(7)<<std::setfill('0')<<i<<".bin";
        const auto raw=contents(dir/name.str(),limit*sizeof(MediaRecord));bytes=add(bytes,raw.size());
        if(raw.empty() || raw.size()%sizeof(MediaRecord)) fail("TRACE_TRUNCATED",9);
        chain=hbflab::sha256(chain+":"+std::to_string(i)+":"+hbflab::sha256(raw));
        for(size_t p=0;p<raw.size();p+=sizeof(MediaRecord)){
            MediaRecord r;std::memcpy(&r,raw.data()+p,sizeof(r));if(!cohort.empty() && cohort.front().batch!=r.batch) flush();
            if(cohort.size()>=16) fail("LIVE_DEPENDENCY_MISMATCH",8);cohort.push_back(r);
        }
    }
    flush();
    if(bytes!=footer.at("payload_bytes") || chain!=footer.at("chain") || obj.parents!=footer.at("records") ||
       obj.parents!=footer.at("terminal_requests") || obj.epoch!=footer.at("epochs")) fail("TRACE_ARTIFACT_MISMATCH",5);
    return obj.finish(footer.at("terminal_model_ps"));
}
Json replay_live(const Recorded& r){
    const auto& h=r.header;const auto& m=h.at("media");
    auto opts=gpu_ra::backend_options({static_cast<unsigned>(number(m.at("pages_per_block"))),static_cast<unsigned>(number(m.at("blocks_per_bank"))),number(m.at("max_events_per_batch"))});
    if(h.contains("effective_ini")) configure_backend(opts,h);
    hbflab::TimingBackend backend(opts);std::vector<std::pair<U64,U64>> layout;
    for(const auto& s:h.at("ranges")) layout.emplace_back(number(s.at("logical")),number(s.at("valid")));
    gpu_ra::reserve_layout(backend,opts,layout);
    Live obj({},&r);obj.unit=opts.media.configured()?opts.media.request_bytes:4096u;obj.emit(Event::Initialization);std::set<U64> pages;
    while(obj.seq<r.events.size() && (r.events.at(obj.seq).at("event")==name(Event::EpochBegin) ||
          r.events.at(obj.seq).at("event")==name(Event::ReadSubmitted) || r.events.at(obj.seq).at("event")==name(Event::EpochEnd))){
        if(r.events.at(obj.seq).at("event")==name(Event::EpochEnd) && obj.seq+1<r.events.size() && r.events.at(obj.seq+1).at("event")==name(Event::RunEnd)) break;
        if(r.events.at(obj.seq).at("event")!=name(Event::ReadSubmitted)){obj.advance(obj.epoch+1);pages.clear();}
        std::vector<MediaRecord> rows;std::vector<hbflab::TimedRead> reads;const auto arrival=add(backend.now_ps(),1);
        while(obj.seq<r.events.size() && r.events.at(obj.seq).at("event")==name(Event::ReadSubmitted)){
            const auto& e=r.events.at(obj.seq);const auto logical=number(e.at("logical"));
            const auto range=std::find_if(layout.begin(),layout.end(),[&](auto p){return logical>=p.first && logical-p.first<p.second;});
            if(rows.size()>=16 || range==layout.end() || !pages.insert(logical).second) fail("UNEXPECTED_PTX_REQUEST",6);
            MediaRecord row{};row.epoch=obj.epoch-1;row.batch=obj.batches;row.request=obj.parents+1;row.slot=rows.size();row.logical=logical;row.bytes=obj.unit;row.arrival=arrival;
            obj.input(row);rows.push_back(row);reads.push_back({arrival,{{logical,static_cast<unsigned>(obj.unit)}}});
        }
        if(rows.empty())fail("MISSING_COMPLETION",6);
        U64 rank=0;gpu_ra::service_cohort(backend,reads,[&](size_t i,const hbflab::ReadResult& result){
            auto& row=rows.at(i);row.completion_order=++rank;row.begin=result.begin_ps;row.end=result.end_ps;row.status=static_cast<U64>(result.status);row.sectors=result.sectors;obj.completion(row);
        });++obj.batches;
    }
    backend.finish();auto stats=backend.statistics();if(stats.requests!=obj.parents || stats.registered_globals!=stats.completed_globals || !backend.drained()) fail("PENDING_REQUESTS_REMAIN",6);
    return obj.finish(backend.now_ps());
}
}
