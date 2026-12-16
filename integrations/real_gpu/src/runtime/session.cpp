#include "session.hpp"
namespace gpu_ra {
using namespace hbf_eventlab;
RuntimeSession::RuntimeSession(MediaSettings settings,U64 base,Bytes input,std::size_t tickets,
                               std::size_t units,bool audit,bool observe,bool writable)
    :base_(base),size_(input.size()),limit_(tickets),fragment_limit_(units) {
    if(settings.time.is_null() || settings.time.at("arrival_source")!="logical_dependencies" ||
       !limit_ || !fragment_limit_ || !size_ || base_%dlu_bytes)
        throw std::invalid_argument("missing time, image or admission contract");
    if(writable) {
        if(base||!observe||settings.data_mode=="timing_only"||size_>65536)
            throw std::invalid_argument("versioned region requires external storage and zero-based block-prefix layout");
        auto resolved=resolved_media(settings);const auto& cfg=resolved.values();
        if(cfg.address.interleave_bytes!=4096 || settings.remap!="identity")
            throw std::invalid_argument("versioned region requires unpermuted 4 KiB stripes");
        rw_=std::make_unique<rw::MutableSession>(settings,units);
        replace(std::move(input));
        return;
    }
    if(observe) {
        data_=std::make_unique<SelectedImage>(settings,base,std::move(input),limit_,audit);
        settings.data_port=data_.get();
    } else if(settings.data_mode!="timing_only") throw std::invalid_argument("data delivery requires source observations");
    timing_=std::make_unique<ConfiguredMedia>(std::move(settings));
    timing_->preload(base,checked_mul(checked_add(size_,dlu_bytes-1)/dlu_bytes,dlu_bytes));
    timing_->begin_reads();
}
void RuntimeSession::replace(Bytes bytes) {
    if(!rw_||bytes.size()!=size_)throw std::invalid_argument("expected a complete mutable region");
    const auto padded=checked_mul(checked_add(size_,4095)/4096,4096);
    bytes.resize(padded,0);
    const U64 id=checked_add(serial_,1),v=checked_add(version_,1);
    if(!rw_->submit({rw::Request{id,base_,padded,v,std::move(bytes),{}}}))
        throw std::runtime_error("cannot reserve version");
    serial_=id;rw_->drain();
    auto result=rw_->result(id);rw_->release(id);
    if(!result.success){++failed_;throw std::runtime_error("version not committed");}
    version_=v;
}
std::optional<RuntimeSession::U64> RuntimeSession::try_submit(U64 address,U64 bytes,U64 arrival,std::optional<U64> expected) {
    const auto end=checked_add(address,bytes);
    if(!bytes || address<base_ || end-base_>size_ || arrival<now())
        throw std::invalid_argument("read outside frozen image or before frontier");
    const U64 units=(end-1)/host_unit_bytes-address/host_unit_bytes+1;
    if(units>fragment_limit_) throw std::length_error("parent exceeds admission capacity");
    if(active_.size()==limit_ || units>fragment_limit_-reserved_units_) {++refused_;return {};}
    const auto id=checked_add(serial_,1);
    if(rw_) {
        if(arrival!=now())throw std::invalid_argument("future arrival requires a scheduled session");
        std::vector<rw::Request> pieces;
        for(U64 k=0;k<units;++k)pieces.push_back({checked_add(id,k),address-address%64+k*64,64,0,{},expected.value_or(version_)});
        if(!rw_->submit(pieces)){++refused_;return {};}
        active_.emplace(id,Request{address,bytes,arrival,units});reserved_units_+=units;
        serial_=pieces.back().id;return id;
    }
    if(data_ && !data_->reserve(id)) {++refused_;return {};}
    active_.emplace(id,Request{address,bytes,arrival,units});
    try {
        timing_->enqueue(id,arrival,address,bytes,expected);
    } catch(...) {
        active_.erase(id); if(data_) data_->discard(id); throw;
    }
    reserved_units_+=units;serial_=id;
    return id;
}
std::optional<RuntimeSession::U64> RuntimeSession::next_event_time() const {
    if(!timing_) throw std::logic_error("immutable reads only");
    auto t=timing_->next_time();
    if(t)return t->value;
    return {};
}
std::vector<RuntimeSession::U64> RuntimeSession::poll_completed() const {
    if(!timing_) throw std::logic_error("immutable reads only");
    std::vector<U64> result;
    for(const auto& [id,c]:timing_->completions())
        if(!c.pending) result.push_back(id);
    return result;
}
bool RuntimeSession::advance_until(U64 bound) {
    if(bound<now())throw std::invalid_argument("regressing exclusive horizon");
    if(!poll_completed().empty())return false;
    bool ran=false;
    while(auto t=next_event_time()){
        if(*t>=bound)break;
        // Settle a whole timestamp (including deadline events) before handing
        // control back. Feedback can first arrive at the following ps.
        timing_->advance_before(*t+1);
        ran=true;
        if(!poll_completed().empty())break;
    }
    return ran;
}
void RuntimeSession::drain() {
    if(!timing_||!active_.empty())throw std::logic_error("unreleased read tickets");
    timing_->drain();
}
void RuntimeSession::observe_reads(ReadTelemetry* observer) {
    if(!timing_||!data_||!active_.empty())throw std::logic_error("expected idle selected-image reader");
    timing_->set_telemetry(observer);
}
void RuntimeSession::cancel(U64 ticket) {
    auto& r=active_.at(ticket);
    if(r.cancelled) throw std::logic_error("duplicate cancellation");
    r.cancelled=true;++cancelled_;
}
RuntimeSession::Result RuntimeSession::resolve(U64 ticket) {
    const auto request=active_.at(ticket);
    if(rw_) {
        Result result{request.issued,request.issued,true,request.cancelled,{}};
        if(request.cancelled)for(U64 k=0;k<request.units;++k)rw_->cancel(ticket+k);
        rw_->drain();
        for(U64 k=0;k<request.units;++k) {
            auto r=rw_->result(ticket+k);
            result.success&=r.success;result.completed=std::max(result.completed,r.tick);
        }
        if(result.success) {
            std::vector<U64> units;
            for(U64 k=0;k<request.units;++k)units.push_back(ticket+k);
            auto payloads=rw_->consume_many(units);
            for(U64 k=0;k<request.units;++k) {
                auto& bytes=payloads[k];
                if(!bytes)throw std::runtime_error("missing versioned payload");
                auto skip=k?0:request.address%64;
                auto n=std::min<U64>(64-skip,request.bytes-result.payload.size());
                result.payload.insert(result.payload.end(),bytes->begin()+skip,bytes->begin()+skip+n);
            }
        }
        if(!result.success&&!result.cancelled)++failed_;
        for(U64 k=0;k<request.units;++k)rw_->release(ticket+k);
        active_.erase(ticket);reserved_units_-=request.units;
        return result;
    }
    timing_->wait_parent(ticket);
    const auto parent=timing_->completions().at(ticket);
    Result result{request.issued,parent.at,parent.success,request.cancelled,{}};
    const auto release=[&] {
        if(data_) data_->discard(ticket);
        timing_->retire(ticket);active_.erase(ticket);reserved_units_-=request.units;
    };
    try {
        if(data_ && result.success && !result.cancelled) result.payload=data_->payload(ticket,request.address,request.bytes);
    } catch(...) {release();throw;}
    release();
    return result;
}
nlohmann::json RuntimeSession::snapshot() const {
    if(rw_) {
        auto c=rw_->counters();
        nlohmann::json j={{"semantics","versioned_region_v1"},{"version",version_},{"failed",failed_},
            {"pending_parents",active_.size()},{"admission_refusals",refused_},{"cancelled",cancelled_},
            {"data",{{"nand_selections",c.nand},{"cache_selections",c.cache},{"pending_selections",c.pending},
                     {"programs",c.programmed},{"erases",c.erased},{"delivered",c.delivered}}}};
        auto result=j;result["media_statistics"]=std::move(j);return result;
    }
    auto j=timing_->result();
    j["pending_parents"]=active_.size(); j["admission_refusals"]=refused_; j["cancelled"]=cancelled_;
    j["pending_dlus"]=timing_->device().activity().pending_dlus;
    if(data_) j["data"]=data_->summary();
    auto result=j;
    result["media_statistics"]=std::move(j);
    if(data_) result["selections"]=data_->trace();
    return result;
}
}
