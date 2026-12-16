#include "media_trace.hpp"
#include "media_backend.hpp"
#include "sha256.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>

namespace gpu_ra {
namespace fs=std::filesystem;
using Json=nlohmann::ordered_json;
namespace {
void need(bool b,const std::string& s){ if(!b)throw std::runtime_error(s); }
std::string name(uint64_t i) {
    std::ostringstream s;s<<"chunk-"<<std::setw(7)<<std::setfill('0')<<i<<".bin";return s.str();
}
void save(const fs::path& p,const std::string& data) {
    std::ofstream f(p,std::ios::binary);f.exceptions(std::ios::badbit|std::ios::failbit);
    f.write(data.data(),data.size());f.close();
}
std::string load(const fs::path& p,uint64_t limit) {
    need(fs::is_regular_file(p) && fs::file_size(p)<=limit,"missing or oversized file: "+p.filename().u8string());
    std::ifstream f(p,std::ios::binary);f.exceptions(std::ios::failbit|std::ios::badbit);
    std::string data(fs::file_size(p),'\0');
    if(!data.empty()) f.read(data.data(),data.size());
    return data;
}
std::string link_hash(const std::string& head,uint64_t chunk,std::string_view data) {
    return hbflab::sha256(head+":"+std::to_string(chunk)+":"+hbflab::sha256(data));
}
}
struct MediaTrace::Impl {
    fs::path dir;
    std::string reason, chain;
    uint64_t maximum=0,chunks=0,records=0,bytes=0;
    std::size_t capacity=0;
    std::array<MediaRecord,16> cohort;
    std::vector<MediaRecord> pending;
    void flush() {
        if(pending.empty()) return;
        std::string raw(reinterpret_cast<const char*>(pending.data()),pending.size()*sizeof(MediaRecord));
        need(raw.size()<=maximum-bytes,"media trace payload budget exhausted");
        save(dir/name(chunks),raw);
        chain=link_hash(chain,chunks,raw);
        bytes+=raw.size();records+=pending.size();++chunks;pending.clear();
    }
};
MediaTrace::MediaTrace(const page_service::TraceOptions& opt,const page_service::PlatformConfig& cfg,
                       const page_service::RangeSpec* ranges,std::size_t n):impl_(std::make_unique<Impl>()) {
    auto& s=*impl_; s.dir=opt.directory;s.maximum=opt.payload_budget;s.capacity=opt.chunk_records;
    try {
        need(s.capacity && s.capacity<=8192 && s.maximum,"invalid trace writer bounds");
        s.pending.reserve(s.capacity);
        fs::create_directories(s.dir);
        need(fs::is_empty(s.dir),"trace destination is not empty");
        save(s.dir/"status.json",Json({{"complete",false},{"reason","recording"}}).dump());
        auto identity=Json::parse(opt.identity);
        auto labels=identity.at("region_names");
        need(labels.is_array() && labels.size()==n,"trace region identity mismatch");
        Json mapping=Json::array();
        for(std::size_t i=0;i<n;++i) mapping.push_back({{"name",labels[i]},{"logical",ranges[i].logical},{"bytes",ranges[i].bytes}});
        Json hdr={{"schema","gpu-ra.media.v1"},{"method","ptx"},{"scope","media"},{"encoding","u64le"},
             {"input","immutable page reads; each batch follows full drain of its predecessor"},
             {"initial_state","new deterministic EventLab session; reserve in ascending logical order"},
             {"clock","EventLab picoseconds; epoch times continue from initialized backend; batch arrival=now+1"},
             {"batch_limit",16},{"record_bytes",sizeof(MediaRecord)},{"chunk_records",s.capacity},
             {"media",{{"pages_per_block",cfg.pages_per_block},{"blocks_per_bank",cfg.blocks_per_bank},{"max_events_per_batch",cfg.max_events}}},
             {"identity",identity},{"ranges",mapping}};
        const auto options=backend_options(cfg);
        if(options.media.configured()) hdr.update(media_header(options.media));
        auto data=hdr.dump();save(s.dir/"header.json",data);s.chain=hbflab::sha256(data);
    } catch(const std::exception& e) {s.reason=e.what();}
}
MediaTrace::~MediaTrace()=default;
bool MediaTrace::collecting() const{return impl_->reason.empty();}
void MediaTrace::fail(const std::string& error) {
    auto& s=*impl_;
    if(s.reason.empty()) {
        try {s.flush();} catch(const std::exception& e){s.reason=e.what();}
        if(s.reason.empty())s.reason=error;
    }
    finish(s.records,0,0);
}
MediaRecord& MediaTrace::row(std::size_t slot){return impl_->cohort.at(slot);}
void MediaTrace::append(std::size_t count) {
    auto& s=*impl_;
    if(!s.reason.empty())return;
    try {
        for(std::size_t i=0;i<count;++i) {
            s.pending.push_back(s.cohort.at(i));
            if(s.pending.size()==s.capacity)s.flush();
        }
    } catch(const std::exception& e) {s.reason=e.what();}
}
page_service::TraceResult MediaTrace::finish(uint64_t requests,uint64_t end_ps,unsigned epochs) {
    auto& s=*impl_;
    if(s.reason.empty()) {
        try {s.flush();need(s.records==requests,"recorded request count mismatch");}
        catch(const std::exception& e){s.reason=e.what();}
    }
    if(!s.chain.empty()) {
        try {
            save(s.dir/"status.json",Json({{"complete",s.reason.empty()},{"reason",s.reason},{"chunks",s.chunks},
                {"records",s.records},{"payload_bytes",s.bytes},{"chain",s.chain},{"terminal_requests",requests},
                {"terminal_model_ps",end_ps},{"epochs",epochs}}).dump());
        } catch(const std::exception& e){s.reason=e.what();}
    }
    page_service::TraceResult result{};
    result.complete=s.reason.empty();result.records=s.records;result.bytes=s.bytes;
    std::memcpy(result.error,s.reason.data(),std::min(s.reason.size(),sizeof(result.error)-1));
    return result;
}
std::string replay_trace(const fs::path& dir) {
    auto footer=Json::parse(load(dir/"status.json",65536));
    need(footer.at("complete").get<bool>(),"trace incomplete: "+footer.value("reason",std::string()));
    auto raw_header=load(dir/"header.json",16*1024*1024);
    auto header=Json::parse(raw_header);
    need(header.at("schema")=="gpu-ra.media.v1" && header.at("method")=="ptx" &&
         header.at("scope")=="media" && header.at("encoding")=="u64le" &&
         header.at("record_bytes")==sizeof(MediaRecord) && header.at("batch_limit")==16,"unsupported trace format");
    for(const auto* key:{"ggml_cuda_sha256","gpu_ra_sha256"}) {
        const auto digest=header.at("identity").at(key).get<std::string>();
        need(digest.size()==64 && digest.find_first_not_of("0123456789abcdefABCDEF")==std::string::npos,
             "invalid producer digest");
    }
    need(header.at("clock")=="EventLab picoseconds; epoch times continue from initialized backend; batch arrival=now+1" &&
         header.at("input")=="immutable page reads; each batch follows full drain of its predecessor" &&
         header.at("initial_state")=="new deterministic EventLab session; reserve in ascending logical order","unsupported FIFO arrival or initialization contract");
    if(header.contains("time")) need(header.at("time").at("arrival_source")=="observed_fifo_cohorts","unsupported FIFO time contract");
    auto cfg=header.at("media");
    page_service::PlatformConfig profile{cfg.at("pages_per_block"),cfg.at("blocks_per_bank"),cfg.at("max_events_per_batch")};
    need(profile.max_events && (header.contains("effective_ini") || (profile.pages_per_block==4 &&
         profile.blocks_per_bank>=65536 && profile.blocks_per_bank<=262144)),"unsupported trace geometry");
    const auto chunk_limit=header.at("chunk_records").get<std::size_t>();
    need(chunk_limit && chunk_limit<=8192,"invalid chunk capacity");
    auto opts=backend_options(profile);
    if(header.contains("effective_ini")) configure_backend(opts,header);
    const auto unit=opts.media.configured()?opts.media.request_bytes:4096u;
    std::vector<std::pair<uint64_t,uint64_t>> layout;
    std::set<std::string> names;
    for(auto& r:header.at("ranges")) {
        need(names.insert(r.at("name")).second,"duplicate stable region name");
        layout.emplace_back(r.at("logical"),r.at("bytes"));
    }
    need(!layout.empty(),"empty address map");
    hbflab::TimingBackend backend(opts);
    reserve_layout(backend,opts,layout);
    std::string chain=hbflab::sha256(raw_header);
    std::vector<MediaRecord> batch;
    std::set<uint64_t> visited;
    uint64_t count=0,bytes=0,epoch=0,ordinal=0;
    auto advance=[&] {
        if(batch.empty())return;
        std::vector<hbflab::TimedRead> inputs;
        const uint64_t arrival=backend.now_ps()+1;
        for(const auto& r:batch) {
            need(r.arrival==arrival,"incorrect arrival at request "+std::to_string(r.request));
            inputs.push_back({r.arrival,{{r.logical,uint32_t(r.bytes)}}});
        }
        uint64_t rank=0;
        service_cohort(backend,inputs,[&](std::size_t i,const hbflab::ReadResult& actual) {
            const auto& r=batch.at(i);
            need(r.completion_order==++rank && r.begin==actual.begin_ps && r.end==actual.end_ps &&
                 r.status==uint64_t(actual.status) && r.sectors==actual.sectors,
                 "recomputed completion differs at request "+std::to_string(r.request));
        });
        ++ordinal;batch.clear();
    };
    const uint64_t chunks=footer.at("chunks");
    for(uint64_t part=0;part<chunks;++part) {
        auto raw=load(dir/name(part),chunk_limit*sizeof(MediaRecord));
        need(!raw.empty() && raw.size()%sizeof(MediaRecord)==0 &&
             (part+1==chunks || raw.size()==chunk_limit*sizeof(MediaRecord)),"truncated chunk "+name(part));
        chain=link_hash(chain,part,raw);bytes+=raw.size();
        for(size_t p=0;p<raw.size();p+=sizeof(MediaRecord)) {
            MediaRecord r;std::memcpy(&r,raw.data()+p,sizeof(r));
            if(!batch.empty() && batch.front().batch!=r.batch)advance();
            if(r.epoch!=epoch) {
                need(batch.empty() && r.epoch==epoch+1 && !visited.empty(),"invalid epoch dependency");
                epoch=r.epoch;visited.clear();
            }
            need(r.batch==ordinal && r.predecessor==(ordinal?ordinal-1:UINT64_MAX) &&
                 r.slot==batch.size() && r.request==++count && r.bytes==unit && r.logical%unit==0 &&
                 batch.size()<16 && visited.insert(r.logical).second,"invalid order, dependency or duplicated page at request "+std::to_string(r.request));
            auto range=std::upper_bound(layout.begin(),layout.end(),r.logical,[](uint64_t key,const auto& entry){return key<entry.first;});
            need(range!=layout.begin(),"unmapped media address");
            --range;need(r.logical-range->first<range->second,"media address in mapping gap");
            batch.push_back(r);
        }
    }
    advance();backend.finish();auto stats=backend.statistics();
    need(chain==footer.at("chain") && bytes==footer.at("payload_bytes") && count==footer.at("records") &&
         count==footer.at("terminal_requests") && epoch+1==footer.at("epochs") && backend.now_ps()==footer.at("terminal_model_ps") &&
         stats.requests==count && stats.sectors==((unit+63)/64)*count && stats.input_closed &&
         !stats.host.logical_failed && stats.registered_globals==stats.completed_globals && backend.drained(),"trace identity or terminal mismatch");
    Json result={{"status","passed"},{"method","ptx"},{"scope","media"},{"epochs",epoch+1},
                 {"requests",count},{"batches",ordinal},{"model_end_ps",backend.now_ps()},{"drained",true}};
    if(!stats.configured_result.is_null()) result["media_statistics"]=stats.configured_result;
    return result.dump();
}
}
