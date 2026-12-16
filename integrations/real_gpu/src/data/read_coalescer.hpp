#pragma once
#include "mutable_session.hpp"
#include <set>
namespace gpu_ra::rw {
// A cohort cannot span a write, logical arrival, dependency, or version change.
// Submission and result ownership remain per external reader. Only equivalent
// 64 B units are combined. A rejected batch allocates no permanent IDs.
struct Range {
    U64 address,bytes,version,dependency=0;
};
struct Reply {
    bool success=false;
    U64 tick=0;
    Bytes bytes;
};
class ReadCohort {
    struct Slice {std::size_t index;U64 offset,size;};
    struct Parent {std::vector<Slice> parts;bool cancelled=false;};
    MutableSession& s;
    std::vector<Parent> parents;
    std::vector<U64> ids;
    bool reuse,resolved=false;
public:
    ReadCohort(MutableSession& session,U64& serial,const std::vector<Range>& group,bool merge,bool io,U64 delay=0)
        :s(session),reuse(io){
        using namespace hbf_eventlab;
        std::map<std::tuple<U64,U64,U64>,std::size_t> distinct;
        std::vector<Request> model;
        if(group.empty())throw std::invalid_argument("empty cohort");
        const bool stable=s.model().host.activity().drained()&&s.model().device.activity().drained();
        for(auto r:group){
            if(!r.bytes||!r.version)throw std::invalid_argument("missing expected version");
            auto end=checked_add(r.address,r.bytes);
            parents.emplace_back();
            for(U64 a=r.address;a<end;){
                auto base=a-a%64;U64 n=std::min<U64>(end-a,64-a%64);
                auto key=std::make_tuple(base,r.version,r.dependency);
                auto f=distinct.find(key);
                std::size_t k=model.size();
                if(merge&&stable&&f!=distinct.end())k=f->second;
                else{
                    auto id=checked_add(serial,checked_add(k,1));
                    model.push_back({id,base,64,0,{},r.version,delay});ids.push_back(id);
                    distinct.emplace(key,k);
                }
                parents.back().parts.push_back({k,a%64,n});a+=n;
            }
        }
        if(!s.submit(model))throw std::runtime_error("cohort admission failed");
        serial=ids.back();
    }
    ReadCohort(const ReadCohort&)=delete;
    std::size_t requests()const{return ids.size();}
    void cancel(std::size_t i){
        auto& p=parents.at(i);
        if(resolved||p.cancelled)throw std::logic_error("stale consumer");
        p.cancelled=true;
    }
    std::vector<Reply> finish(MutableSession::Fault fault=MutableSession::Fault::None){
        if(resolved)throw std::logic_error("repeat delivery");
        resolved=true;
        std::vector<bool> needed(ids.size(),false);
        for(auto& p:parents)if(!p.cancelled)for(auto u:p.parts)needed[u.index]=true;
        for(std::size_t i=0;i<ids.size();++i)if(!needed[i])s.cancel(ids[i]);
        s.drain();
        auto payload=s.consume_many(ids,reuse,fault);
        std::vector<Reply> output;
        for(auto& p:parents){
            Reply result;result.success=!p.cancelled;
            for(auto part:p.parts){
                auto idx=part.index;
                const auto r=s.result(ids[idx]);
                result.tick=std::max(result.tick,r.tick);
                result.success&=r.success&&payload[idx].has_value();
                if(result.success){
                    auto b=payload[idx]->begin()+part.offset;
                    result.bytes.insert(result.bytes.end(),b,b+part.size);
                }
            }
            if(!result.success)result.bytes.clear();
            output.push_back(std::move(result));
        }
        for(auto id:ids)s.release(id);
        return output;
    }
};
}
