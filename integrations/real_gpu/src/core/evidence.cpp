#include "evidence.hpp"
extern "C" {
#include <hash/sha256/sha256.h>
}
#include <fstream>
namespace gpu_ra::core {
namespace fs=std::filesystem;
namespace {
constexpr const char* vocabulary[]={"INITIALIZATION","EPOCH_BEGIN","CONSUMER_ADMITTED","TILE_ARMED","TILE_LAUNCHED","PTX_PAGE_TRIGGERED",
    "READ_SUBMITTED","READ_COMPLETED","READY_PUBLISHED","READY_DEPENDENCY","TILE_GPU_COMPLETED","COMPUTE_CONSUMED","TILE_COMPLETED",
    "CONSUMER_COMPLETED","EPOCH_END","RUN_END"};
struct Digest {
    sha256_t digest{};
    Digest(){sha256_init(&digest);}
    void add(std::string_view bytes){sha256_update(&digest,reinterpret_cast<const unsigned char*>(bytes.data()),bytes.size());}
    std::string value() const {
        sha256_t copy=digest;unsigned char d[32];sha256_final(&copy,d);
        static const char hex[]="0123456789abcdef";std::string result;
        for(auto b:d){result+=hex[b/16];result+=hex[b%16];}return result;
    }
};
void save(const fs::path& p,const Json& j){std::ofstream o;o.exceptions(std::ios::badbit|std::ios::failbit);o.open(p,std::ios::binary);o<<j.dump(2)<<'\n';o.close();}
std::string bytes_of(const fs::path& p){std::ifstream i(p,std::ios::binary);if(!i) fail("TRACE_TRUNCATED",9);return std::string(std::istreambuf_iterator<char>(i),{});}
Json projection(Json x){
    for(const char* k:{"event","event_seq","event_vocabulary_id","run_id","launch_proof_kind","late_host_confirmation",
                       "raw_cross_thread_arrival_order","host_receive_wall_time","diagnostic_hold_duration","physical_owner_lane","physical_address"}) x.erase(k);
    return x;
}
}
const char* name(Event e) {return vocabulary[static_cast<unsigned>(e)];}
Event event_id(const std::string& s) {
    for(unsigned i=0;i<std::size(vocabulary);++i) if(vocabulary[i]==s) return static_cast<Event>(i);
    fail("UNKNOWN_TRACE_EVENT",2);
}
struct Evidence::Impl {
    TraceOptions opt;
    U64 seq=0,written=0,chunk_start=0,chunk_count=0;
    Digest all,requests,completions,dependencies,chunk_hash;
    std::ofstream chunk;
    Json chunks=Json::array();
    std::string filename;
    bool finished=false;
    explicit Impl(TraceOptions o):opt(std::move(o)){
        if(!opt.directory.empty()){
            if(!opt.chunk || !opt.budget || !fs::create_directories(opt.directory)) fail("NONCANONICAL_OR_INVALID_FIELD",2);
            opt.header["schema"]="gpu_ra.trace.v1";opt.header["event_vocabulary_id"]="platform_target_events_v2";
            opt.header["eventlab_subtree"]=GPU_RA_EVENTLAB_TREE;opt.header["adapter_semantics"]="gpu_ra.platform_v2.1";
            save(opt.directory/"header.json",opt.header);
        }
    }
    void close_chunk() {
        if(!chunk.is_open()) return;
        chunk.close();chunks.push_back({{"file",filename},{"first_seq",std::to_string(chunk_start)},{"count",std::to_string(chunk_count)},
            {"last_seq",std::to_string(chunk_start+chunk_count-1)},{"sha256",chunk_hash.value()}});
        chunk_count=0;chunk_hash=Digest{};
    }
};
Evidence::Evidence(TraceOptions options):s_(std::make_unique<Impl>(std::move(options))) {}
Evidence::~Evidence()=default;
void Evidence::append(Json e) {
    auto& s=*s_;if(s.finished || number(e.at("event_seq"))!=s.seq) fail("TRACE_SEQUENCE_MISMATCH",9);
    const auto spelling=e.at("event").get<std::string>();const auto type=event_id(spelling);
    std::string frame=spelling;frame.push_back('\0');frame+=canonical(projection(e));frame.push_back('\n');
    s.all.add(frame);
    if(type==Event::ReadSubmitted) s.requests.add(frame);
    if(type==Event::ReadCompleted) s.completions.add(frame);
    if(type==Event::ReadyDependency) s.dependencies.add(frame);
    if(!s.opt.directory.empty()) {
        e["event_vocabulary_id"]="platform_target_events_v2";e["run_id"]=s.opt.run;
        auto line=canonical(e)+"\n";
        if(s.written>s.opt.budget || line.size()>s.opt.budget-s.written) fail("TRACE_TRUNCATED",9);
        if(!s.chunk.is_open()) {
            s.chunk_start=s.seq;s.filename="events-"+std::to_string(s.chunks.size())+".jsonl";
            s.chunk.exceptions(std::ios::failbit|std::ios::badbit);s.chunk.open(s.opt.directory/s.filename,std::ios::binary);
        }
        s.chunk.write(line.data(),line.size());s.chunk_hash.add(line);++s.chunk_count;s.written+=line.size();
        if(s.chunk_count>=s.opt.chunk) s.close_chunk();
    }
    ++s.seq;
}
Json Evidence::summary() const {
    return {{"event_count",std::to_string(s_->seq)},{"target_semantic_hash",s_->all.value()},
        {"semantic_request_hash",s_->requests.value()},{"semantic_completion_hash",s_->completions.value()},{"tile_dependency_hash",s_->dependencies.value()}};
}
void Evidence::finish(const Json& terminal) {
    auto& s=*s_;if(s.finished) fail("DUPLICATE_COMPLETION",6);s.finished=true;
    if(s.opt.directory.empty()) return;
    s.close_chunk();save(s.opt.directory/"footer.json",{{"schema","gpu_ra.trace_footer.v1"},{"complete",true},
        {"event_vocabulary_id","platform_target_events_v2"},{"header_sha256",hash(s.opt.header)},{"terminal",terminal},
        {"summary",summary()},{"chunks",s.chunks},{"payload_bytes",std::to_string(s.written)}});
}
Recorded read_record(const fs::path& dir) {
    auto header=parse(bytes_of(dir/"header.json"));
    if(header.at("schema")!="gpu_ra.trace.v1") fail("UNKNOWN_SCHEMA",2);
    if(header.value("event_vocabulary_id",std::string{})!="platform_target_events_v2") fail("UNKNOWN_EVENT_VOCABULARY",2);
    if(header.value("adapter_semantics",std::string{})!="gpu_ra.platform_v2.1") fail("TRACE_ARTIFACT_MISMATCH",5);
    if(!fs::is_regular_file(dir/"footer.json")) fail("MISSING_TRACE_FOOTER",9);
    auto footer=parse(bytes_of(dir/"footer.json"));
    if(footer.at("schema")!="gpu_ra.trace_footer.v1" || footer.at("event_vocabulary_id")!="platform_target_events_v2") fail("UNKNOWN_SCHEMA",2);
    if(!footer.at("complete").get<bool>()) fail("TRACE_TRUNCATED",9);
    if(footer.at("header_sha256")!=hash(header)) fail("TRACE_ARTIFACT_MISMATCH",5);
    Json events=Json::array();U64 seq=0,nbytes=0;std::set<std::string> files;
    for(const auto& c:footer.at("chunks")){
        const auto file=c.at("file").get<std::string>();
        if(file!="events-"+std::to_string(files.size())+".jsonl" || !files.insert(file).second) fail("TRACE_SEQUENCE_MISMATCH",9);
        const auto raw=bytes_of(dir/file);Digest d;d.add(raw);if(d.value()!=c.at("sha256")) fail("TRACE_ARTIFACT_MISMATCH",5);
        if(number(c.at("first_seq"))!=seq || raw.empty() || raw.back()!='\n') fail("TRACE_TRUNCATED",9);
        size_t begin=0;U64 count=0;
        while(begin<raw.size()) {
            const auto end=raw.find('\n',begin);if(end==std::string::npos) fail("TRACE_TRUNCATED",9);
            auto e=parse(raw.substr(begin,end-begin));begin=end+1;
            if(number(e.at("event_seq"))!=seq++ || e.at("event_vocabulary_id")!=header.at("event_vocabulary_id")) fail("TRACE_SEQUENCE_MISMATCH",9);
            event_id(e.at("event"));events.push_back(std::move(e));++count;
        }
        if(!count || number(c.at("count"))!=count || number(c.at("last_seq"))!=seq-1) fail("TRACE_TRUNCATED",9);
        nbytes=add(nbytes,raw.size());
    }
    if(number(footer.at("payload_bytes"))!=nbytes) fail("TRACE_TRUNCATED",9);
    return {std::move(header),std::move(footer),std::move(events)};
}
}
