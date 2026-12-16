#pragma once
#include "configured_media.hpp"
#include "hbflab/backend.hpp"
#include <algorithm>

namespace gpu_ra {
// Read-only platform facade shared by the PTX and Publish adapters.
class ConfiguredReads {
    using U64=std::uint64_t;
    using Read=hbflab::ReadResult;
    using Input=hbflab::TimedRead;
    using Status=hbflab::Status;
    ConfiguredMedia media_;
    std::map<U64,U64> ranges_, arrivals_;
    U64 allocated_=0,last_arrival_=0;
    std::size_t limit_=0;
    bool closed_=false;
    hbflab::BackendStats stats_;
    void check_input(const Input& in) const {
        for(const auto& span:in.spans) {
            auto it=ranges_.upper_bound(span.logical);
            if(it==ranges_.begin() || !span.bytes || hbf_eventlab::checked_add(span.logical,span.bytes)>(--it)->second)
                throw std::out_of_range("read outside registered weights");
        }
    }
    void submit(U64 id,const Input& in) {
        if(closed_ || !id || arrivals_.count(id) || in.arrival_ps<now() || in.arrival_ps==UINT64_MAX)
            throw std::invalid_argument("invalid weight request or arrival");
        check_input(in);
        arrivals_.emplace(id,in.arrival_ps);
        for(const auto& span:in.spans) media_.enqueue(id,in.arrival_ps,span.logical,span.bytes);
        ++stats_.requests;
    }
    Read take(U64 id) {
        const auto arrival=arrivals_.at(id);
        Read r{Status::Ok,arrival,arrival,0};
        auto it=media_.completions().find(id);
        if(it!=media_.completions().end()) {
            const auto& c=it->second;
            r={c.success?Status::Ok:Status::BackendError,arrival,c.at,static_cast<std::uint32_t>(c.units)};
            stats_.sectors+=c.units; media_.retire(id);
        }
        arrivals_.erase(id);return r;
    }
public:
    explicit ConfiguredReads(MediaSettings options):media_(std::move(options)) {}
    ConfiguredMedia& media(){return media_;}
    U64 now() const {return media_.now();}
    void gap(U64 bytes) {
        if(limit_ || closed_ || !bytes || bytes%4096 || hbf_eventlab::checked_add(allocated_,bytes)>media_.capacity())
            throw std::invalid_argument("invalid image gap");
        allocated_+=bytes;
    }
    U64 reserve_at(U64 base,U64 bytes) {
        if(limit_ || closed_ || base<allocated_) throw std::invalid_argument("invalid image reservation");
        media_.preload(base,bytes); allocated_=base+bytes;
        if(!ranges_.empty() && ranges_.rbegin()->second==base) ranges_.rbegin()->second=allocated_;
        else ranges_.emplace(base,allocated_);
        return base;
    }
    U64 reserve(U64 bytes){return reserve_at(allocated_,bytes);}
    std::vector<Read> batch(const std::vector<Input>& inputs) {
        if(limit_ || inputs.empty() || closed_) throw std::logic_error("invalid synchronous batch");
        media_.begin_reads(); U64 previous=now();
        for(const auto& in:inputs) {
            if(in.arrival_ps<previous) throw std::invalid_argument("unsorted arrivals");
            previous=in.arrival_ps;
            try {check_input(in);} catch(const std::out_of_range&) {return std::vector<Read>(inputs.size(),{Status::InvalidRange,now(),now(),0});}
        }
        for(std::size_t i=0;i<inputs.size();++i) submit(i+1,inputs[i]);
        media_.drain();std::vector<Read> results;
        for(std::size_t i=0;i<inputs.size();++i) results.push_back(take(i+1));
        return results;
    }
    Read target(U64 id,U64 at,U64 address,std::uint32_t bytes) {
        if(at!=now() || limit_ || !bytes) throw std::invalid_argument("invalid synchronous target");
        submit(id,{at,{{address,bytes}}});
        media_.wait_parent(id);return take(id);
    }
    void begin(std::size_t limit) {
        if(closed_ || limit_ || !limit || !drained()) throw std::logic_error("invalid stream start");
        media_.begin_reads();limit_=limit;last_arrival_=now();
    }
    void submit_stream(U64 id,const Input& in) {
        if(!limit_ || arrivals_.size()>=limit_ || in.arrival_ps<=now() || in.arrival_ps<last_arrival_ || in.spans.empty())
            throw std::invalid_argument("invalid streaming request");
        submit(id,in);last_arrival_=in.arrival_ps;
    }
    bool advance(U64 bound) {
        if(!limit_) throw std::logic_error("GPU stream is closed");
        return media_.advance_before(bound);
    }
    std::vector<hbflab::StreamReadResult> completed() {
        std::vector<U64> ids;
        for(const auto& item:media_.completions()) if(!item.second.pending) ids.push_back(item.first);
        std::vector<hbflab::StreamReadResult> out;
        for(auto id:ids) out.push_back({id,take(id)});
        return out;
    }
    bool drained(){return arrivals_.empty() && media_.idle();}
    void end(){if(!limit_ || !drained()) throw std::logic_error("unfinished GPU stream");limit_=0;}
    void finish(){if(limit_ || !arrivals_.empty()) throw std::logic_error("unfinished reads");media_.drain();closed_=true;}
    hbflab::BackendStats stats() const {
        auto out=stats_;out.input_closed=closed_;out.device=media_.device().statistics();out.host=media_.host().statistics();
        out.registered_globals=media_.registered();out.registered_fragments=media_.fragments();
        out.completed_globals=media_.completed_globals();out.peak_resident_fragments=media_.peak_resident();
        out.configured_result=media_.result();return out;
    }
};
}
