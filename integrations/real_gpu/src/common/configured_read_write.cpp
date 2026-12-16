#include "configured_read_write.hpp"
#include <algorithm>
namespace gpu_ra::rw {
using namespace hbf_eventlab;
namespace {
const MediaSettings& validate(const MediaSettings& m,U64 b){
    if(!m.configured()||(m.data_mode!="ram_store"&&m.data_mode!="ssd_store")||b<65||b>65536||m.data_port)
        throw std::invalid_argument("versioned_region_v2 requires its own payload store and page budget");
    return m;
}
}
ConfiguredReadWrite::ConfiguredReadWrite(const MediaSettings& m,U64 b,bool merge,bool share)
 :transport(validate(m,b),b),budget(b),fold(merge),reuse(share){
    const auto& g=transport.model().configuration.values().device.geometry;
    capacity=checked_mul(g.host_channels,g.channel_bytes());
}
void ConfiguredReadWrite::check() const{
    if(poisoned||closed)throw std::logic_error("inactive versioned session");
}
void ConfiguredReadWrite::add(U64 id,U64 base,U64 size){
    check();
    if(!id||!size||base%64||size%64||checked_add(base,size)>capacity||objects.count(id))
        throw std::invalid_argument("invalid object extent");
    for(auto& e:objects){
        auto& o=e.second;
        if(base<o.base+o.bytes&&o.base<base+size)throw std::invalid_argument("overlapping objects");
    }
    objects.emplace(id,Extent{base,size});
}
U64 ConfiguredReadWrite::version(U64 id)const{check();return objects.at(id).version;}
LogicalNandAddress ConfiguredReadWrite::map(U64 a) const{
    auto& m=transport.model();
    return m.device.layout().logical_view(m.interleaver.map(GlobalByteAddress{a}));
}
U64 ConfiguredReadWrite::inverse(Block b,U64 p,U64 off) const{
    auto& m=transport.model();
    auto local=m.device.layout().encode_logical({b,PageId(p),std::uint32_t(off)});
    return m.interleaver.inverse({b.channel,local}).value;
}
U64 ConfiguredReadWrite::enqueue(U64 key,U64 off,U64 size,U64 expected,U64 arrival,Bytes in){
    check();auto& o=objects.at(key);
    bool write=!in.empty();
    if(!size||checked_add(off,size)>o.bytes||arrival<now()||(!write&&!expected)||
       (write&&(in.size()!=size||off%64||size%64||(!expected&&(off||size!=o.bytes)))))
        throw std::invalid_argument("bad versioned request");
    if(jobs.size()>=budget)throw std::length_error("queue full");
    auto id=checked_add(ticket,1);
    jobs.emplace(id,Job{key,off,size,expected,arrival,std::move(in)});
    try{queue.push_back(id);}catch(...){jobs.erase(id);throw;}
    return ticket=id;
}
void ConfiguredReadWrite::cancel(U64 id){
    check();auto& j=jobs.at(id);
    if(j.done||j.cancelled)throw std::logic_error("stale cancellation");
    j.cancelled=true;
}
void ConfiguredReadWrite::rewrite(const Job& j,Extent& o){
    U64 begin=o.base+j.offset,end=begin+j.size;
    std::map<Block,U64> required;
    for(auto a=begin;a<end;a+=64){
        auto pos=map(a);
        auto& n=required[pos.block];n=std::max(n,U64(pos.page)+1);
    }
    U64 total=allocated;
    for(auto& pair:required){
        auto it=layout.find(pair.first);
        U64 before=it==layout.end()?0:it->second.count;
        pair.second=std::max(before,pair.second);
        total=checked_add(total,pair.second-before);
    }
    // One extra slot for the replacement page. No destructive work before admission.
    if(total>=budget)throw std::length_error("physical page budget exceeded");
    auto content=checked_add(stamp,1);
    auto next=checked_add(o.version,1);
    auto delay=[&](){return j.arrival>now()?j.arrival-now():0;};
    for(auto& [b,n]:required){
        auto& old=layout[b];
        std::vector<Bytes> pages(n,Bytes(4096));
        // Preserve neighbouring objects and untouched bytes via real model reads
        // before issuing page zero. Never patch a live store extent directly.
        for(U64 p=0;p<n;++p){
            std::vector<Range> prior;
            std::vector<U64> offsets;
            for(U64 k=0;k<4096;k+=64){
                auto a=inverse(b,p,k);
                if(a>=begin&&a<end)std::copy_n(j.input.data()+(a-begin),64,pages[p].data()+k);
                else if(p<old.count){prior.push_back({a,64,old.content});offsets.push_back(k);}
            }
            if(!prior.empty()){
                ReadCohort reads(transport,serial,prior,fold,reuse,delay());
                auto result=reads.finish();
                for(std::size_t i=0;i<prior.size();++i){
                    if(!result[i].success)throw std::runtime_error("partial write lost source");
                    std::copy_n(result[i].bytes.begin(),64,pages[p].data()+offsets[i]);
                }
            }
        }
        for(U64 p=0;p<n;++p){
            std::vector<Request> work;
            U64 start=inverse(b,p,0);bool contiguous=true;
            for(U64 k=64;k<4096;k+=64)if(inverse(b,p,k)!=start+k){contiguous=false;break;}
            U64 width=contiguous?4096:64;
            for(U64 k=0;k<4096;k+=width)
                work.push_back({++serial,inverse(b,p,k),width,content,
                    Bytes(pages[p].begin()+k,pages[p].begin()+k+width),{},delay()});
            if(!transport.submit(work))throw std::runtime_error("block rewrite rejected");
            transport.drain();
            bool ok=true;
            for(auto& w:work){ok&=transport.result(w.id).success;transport.release(w.id);}
            if(!ok)throw std::runtime_error("write barrier failed");
        }
        old={n,content};
    }
    stamp=content;allocated=total;o.version=next;
}
void ConfiguredReadWrite::read_batch(const std::vector<U64>& group){
    auto& head=jobs.at(group.front());
    std::vector<Range> parts;
    std::vector<U64> owners;
    auto flush=[&](){
        if(parts.empty())return;
        ReadCohort c(transport,serial,parts,fold,reuse,head.arrival>now()?head.arrival-now():0);
        auto out=c.finish();
        for(std::size_t i=0;i<parts.size();++i){
            auto& r=jobs.at(owners[i]).reply;
            if(!out[i].success)throw std::runtime_error("invalid read result");
            r.tick=std::max(r.tick,out[i].tick);
            r.bytes.insert(r.bytes.end(),out[i].bytes.begin(),out[i].bytes.end());
        }
        owners.clear();parts.clear();
    };
    for(auto id:group){
        auto& j=jobs.at(id);auto& o=objects.at(j.object);
        U64 begin=o.base+j.offset,end=begin+j.size;
        for(U64 a=begin;a<end;){
            auto n=std::min<U64>(64-a%64,end-a);
            parts.push_back({a,n,layout.at(map(a).block).content,j.object});owners.push_back(id);
            a+=n;
            if(parts.size()==64)flush();
        }
    }
    flush();
    for(auto id:group){auto& j=jobs.at(id);j.reply.success=true;j.done=true;}
}
bool ConfiguredReadWrite::progress(){
    check();if(queue.empty())return false;
    auto id=queue.front();queue.pop_front();
    auto& j=jobs.at(id);
    auto& o=objects.at(j.object);
    if(j.cancelled||o.version!=j.expected){j.done=true;j.reply.tick=now();return true;}
    try{
        if(!j.input.empty()){
            rewrite(j,o);j.reply={true,now(),{}};j.done=true;
        }else{
            std::vector<U64> group{id};
            while(!queue.empty()){
                auto& another=jobs.at(queue.front());
                if(!another.input.empty()||another.cancelled||another.object!=j.object||
                   another.expected!=j.expected||another.arrival!=j.arrival)break;
                group.push_back(queue.front());queue.pop_front();
            }
            read_batch(group);
        }
    }catch(...){poisoned=true;throw;}
    return true;
}
Reply ConfiguredReadWrite::take(U64 id){
    check();auto& j=jobs.at(id);
    if(!j.done)throw std::logic_error("ticket not ready");
    auto r=std::move(j.reply);jobs.erase(id);return r;
}
Reply ConfiguredReadWrite::wait(U64 id){
    check();while(!ready(id))if(!progress())throw std::logic_error("lost ticket");
    return take(id);
}
void ConfiguredReadWrite::close(){
    if(closed)throw std::logic_error("duplicate close");
    if(!poisoned&&!jobs.empty())throw std::logic_error("pending tickets");
    auto retire=[&](){
        if(!poisoned)return transport.close();
        try{return transport.close_failed();}catch(const std::logic_error&){return transport.close();}
    };
    auto u=retire();
    closed=true;
    if(u.extents||u.working_pages||u.jobs||u.outstanding_jobs||u.buffers)throw std::runtime_error("store leak");
}
}
