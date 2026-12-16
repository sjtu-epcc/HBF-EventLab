#pragma once
#include "model.hpp"
#include <iomanip>

namespace gpu_ra {
inline std::string chunk_name(uint64_t index) {
    std::ostringstream name; name<<"chunk-"<<std::setw(7)<<std::setfill('0')<<index<<".jsonl"; return name.str();
}
class MediaRecord {
    fs::path dir_;
    unsigned rows_per_chunk_,pending_=0;
    uint64_t budget_,used_=0,rows_=0,chunks_=0;
    std::string pending_bytes_,chain_,error_;
    bool closed_=false;
    void flush() {
        if(!pending_) return;
        std::ofstream file(dir_/chunk_name(chunks_),std::ios::binary); file.exceptions(std::ios::failbit|std::ios::badbit);
        file.write(pending_bytes_.data(),pending_bytes_.size()); file.close();
        chain_=digest(chain_+digest(pending_bytes_)); ++chunks_; rows_+=pending_; used_+=pending_bytes_.size();
        pending_=0; pending_bytes_.clear();
    }
    Json state(bool done,const Json& terminal) const {
        return {{"enabled",true},{"scope","media"},{"complete",done},{"exact_replay",done},{"chunks",chunks_},{"rows",rows_},
           {"payload_bytes",used_},{"chain",chain_},{"error",error_},{"terminal",terminal}};
    }
public:
    MediaRecord(const Arguments& o,Json header):dir_(o.trace),rows_per_chunk_(o.chunk),budget_(o.budget) {
        try {
            new_directory(dir_); header["format"]="gpu-ra.adapter-media.v1"; header["chunk_records"]=rows_per_chunk_;
            header["scope"]="media"; header["unit"]="ps"; write_json(dir_/"header.json",header);
            chain_=file_sha256(dir_/"header.json"); write_json(dir_/"status.json",state(false,nullptr));
        } catch(const std::exception& e){error_=e.what();}
    }
    void row(Json input,Json output) {
        if(!error_.empty() || closed_) return;
        try {
            const auto index=rows_+pending_;
            auto line=Json({{"seq",index+1},{"after",index},{"input",std::move(input)},{"observed",std::move(output)}}).dump()+"\n";
            require(line.size()<=16384,"media record exceeds format bound");
            require(used_<=budget_ && pending_bytes_.size()+line.size()<=budget_-used_,"trace payload budget exhausted");
            pending_bytes_+=line; if(++pending_==rows_per_chunk_) flush();
        } catch(const std::exception& e){error_=e.what();}
    }
    Json finish(const Json& terminal) {
        try {
            if(error_.empty()) flush();
            closed_=true; auto status=state(error_.empty(),terminal); write_json(dir_/"status.json",status); return status;
        } catch(const std::exception& e){error_=e.what();return state(false,terminal);}
    }
};
inline Json replay_header(const fs::path& path,const std::string& method) {
    auto h=read_json(path/"header.json"); require(h.at("format")=="gpu-ra.adapter-media.v1" && h.at("method")==method &&
        h.at("unit")=="ps" && h.at("scope")=="media" && h.at("chunk_records").get<unsigned>()>=1 &&
        h.at("chunk_records").get<unsigned>()<=8192,"unsupported trace format/method/clock");
    return h;
}
template<class Consume> Json read_chunks(const fs::path& dir,const Json& header,Consume consume) {
    auto status=read_json(dir/"status.json"); require(status.at("complete")==true,"trace is incomplete");
    uint64_t rows=0,total=0; std::string chain=file_sha256(dir/"header.json");
    const auto chunks=status.at("chunks").get<uint64_t>(); require(chunks && chunks<=status.at("rows").get<uint64_t>(),"invalid chunk count");
    auto max=header.at("chunk_records").get<unsigned>();
    for(uint64_t i=0;i<chunks;++i){
        auto path=dir/chunk_name(i); require(fs::is_regular_file(path) && fs::file_size(path)<=uint64_t(max)*16384,"missing or oversized chunk "+std::to_string(i));
        auto payload=bytes(path); require(!payload.empty() && payload.back()=='\n',"truncated chunk "+std::to_string(i));
        std::istringstream lines(payload); std::string line; unsigned count=0;
        while(std::getline(lines,line)){
            require(++count<=max && line.size()<16384,"chunk record limit"); auto row=Json::parse(line);
            require(row.at("seq")==rows+1 && row.at("after")==rows,"broken record dependency at "+std::to_string(rows+1));
            consume(row.at("input"),row.at("observed")); ++rows;
        }
        require(count && (i+1==chunks || count==max),"chunk has missing rows");
        chain=digest(chain+digest(payload)); total+=payload.size();
    }
    require(rows==status.at("rows") && chain==status.at("chain") && total==status.at("payload_bytes"),"trace identity mismatch");
    return status.at("terminal");
}
inline Json no_trace() {return {{"enabled",false},{"scope",""},{"exact_replay",false}};}
}
