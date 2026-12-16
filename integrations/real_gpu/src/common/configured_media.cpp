#include "configured_media.hpp"
#ifdef GPU_RA_ONLINE_AUDIT
#include "read_audit.hpp"
#endif
#include <algorithm>
#include <charconv>
#include <fstream>
#include <sstream>
#include <string_view>

namespace gpu_ra {
using namespace hbf_eventlab;
using Json = nlohmann::json;
namespace {
std::uint64_t natural(const Json& j, const char* key, std::uint64_t fallback, bool allow_zero=false) {
    if (!j.contains(key)) return fallback;
    const auto& value=j.at(key);
    if(value.is_string()) {
        const auto& raw=value.get_ref<const std::string&>();
        std::uint64_t parsed=0;
        auto conversion=std::from_chars(raw.data(),raw.data()+raw.size(),parsed);
        if(!raw.empty() && (raw.size()==1 || raw.front()!='0') && conversion.ec==std::errc{} &&
           conversion.ptr==raw.data()+raw.size() && (allow_zero || parsed)) return parsed;
        throw std::invalid_argument(std::string("invalid recorded bridge parameter: ")+key);
    }
    if (!value.is_number_unsigned() || (!allow_zero && value==0))
        throw std::invalid_argument(std::string("invalid unsigned bridge parameter: ")+key);
    return value.get<std::uint64_t>();
}
GpuControllerConfiguration preload_config(GpuControllerConfiguration config, unsigned channels, unsigned width) {
    if(width)config.issue_width=std::min<std::size_t>(width,config.issue_width);
    config.issue_limit=std::max<std::size_t>(config.issue_limit,channels);
    config.mshrs=std::max<std::size_t>(config.mshrs,channels);
    return config;
}
}
MediaSettings read_media_settings(const Json& j,const std::filesystem::path& directory) {
    MediaSettings out;
    const char* inputs[]={"eventlab_ini","eventlab_ini_text","effective_ini"};
    unsigned count=0;
    for(auto key:inputs) count+=j.contains(key);
    if(count!=1) throw std::invalid_argument("specify one EventLab INI path or text");
    auto resolved=[&]{
        if(j.contains("eventlab_ini")) return read_gpu_backend((directory/std::filesystem::u8path(j.at("eventlab_ini").get<std::string>())).u8string());
        const auto key=j.contains("effective_ini")?"effective_ini":"eventlab_ini_text";
        std::istringstream in(j.at(key).get<std::string>());
        return resolve_gpu_backend(read_configuration(in,key));
    }();
    std::ostringstream effective;
    write_effective_configuration(effective,resolved);
    out.effective_ini=effective.str();
    out.remap=j.value("gpu_remap",out.remap);
    parse_gpu_remap(out.remap);
    out.data_mode=j.value("data_mode",out.data_mode);
    if(out.data_mode!="timing_only" && out.data_mode!="ram_store" && out.data_mode!="ssd_store")
        throw std::invalid_argument("unknown data_mode");
    if(j.contains("time")) {
        out.time=j.at("time");
        const Json contract={{"contract","hbf_target_v1"},{"arrival_source","logical_dependencies"},
                             {"da_transport_role","execution_only"},{"target_ready_boundary","eventlab_host_completion"}};
        auto fifo=contract;
        fifo["contract"]="ptx_observed_fifo_v1";
        fifo["arrival_source"]="observed_fifo_cohorts";
        if(out.time!=contract && out.time!=fifo) throw std::invalid_argument("unsupported time contract");
    }
    const auto unit=natural(j,"gpu_request_bytes",64);
    if(unit!=32 && unit!=64 && unit!=4096) throw std::invalid_argument("gpu_request_bytes must be 32, 64 or 4096");
    out.request_bytes=static_cast<unsigned>(unit);
    if(j.contains("store_path")) out.store_path=directory/std::filesystem::u8path(j.at("store_path").get<std::string>());
    auto& c=out.controller;
    if(j.contains("gpu_max_outstanding") && j.contains("issue_limit") && j.at("gpu_max_outstanding")!=j.at("issue_limit"))
        throw std::invalid_argument("conflicting GPU outstanding limits");
    c.mshrs=natural(j,"gpu_mshrs",128);
    c.issue_limit=natural(j,"gpu_max_outstanding",natural(j,"issue_limit",128));
    c.issue_width=natural(j,"gpu_issue_width",c.issue_width);
    c.cycle=Tick{natural(j,"gpu_cycle_ps",c.cycle.value)};
    c.merge_reads=j.value("gpu_merge_reads",true);
    c.read_window=Tick{natural(j,"gpu_read_window_ps",0,true)};
    c.sector_requests=j.value("sector_requests",true);
    c.write_buffers=natural(j,"write_buffers",c.write_buffers);
    c.write_deadline=Tick{natural(j,"write_deadline_ps",c.write_deadline.value)};
    return out;
}
std::optional<MediaSettings> platform_media(const std::filesystem::path& file,const Json& session) {
    Json options=Json::object();
    const auto has_ini=[](const Json& j) {return j.contains("eventlab_ini") || j.contains("eventlab_ini_text") || j.contains("effective_ini");};
    if(has_ini(session)) return read_media_settings(session,file.parent_path());
    if(file.empty()) return {};
    std::ifstream in(file);
    if(!in) throw std::invalid_argument("cannot open media configuration: "+file.u8string());
    in >> std::ws;
    const bool json=in.peek()=='{';
    if(json) options=Json::parse(in);
    bool overridden=false;
    for(const char* k:{"gpu_remap","gpu_mshrs","gpu_max_outstanding","issue_limit","gpu_merge_reads","gpu_read_window_ps",
                       "gpu_issue_width","gpu_cycle_ps","gpu_request_bytes","data_mode","store_path","time","sector_requests","write_buffers","write_deadline_ps"}) {
        if(session.contains(k)) {options[k]=session.at(k);overridden=true;}
    }
    if(!json && overridden) options["eventlab_ini"]=file.filename().u8string();
    if(!has_ini(options)) {
        if(overridden) throw std::invalid_argument("bridge settings require an EventLab INI");
        return {};
    }
    return read_media_settings(options,file.parent_path());
}
ResolvedSimulationConfiguration resolved_media(const MediaSettings& s) {
    std::istringstream in(s.effective_ini);
    return resolve_gpu_backend(read_configuration(in,"effective_ini"));
}
Json media_header(const MediaSettings& s) {
    const auto& c=s.controller;
    Json header={{"effective_ini",s.effective_ini},{"gpu_remap",s.remap},{"gpu_request_bytes",s.request_bytes},{"gpu_mshrs",c.mshrs},
            {"gpu_max_outstanding",c.issue_limit},{"issue_limit",c.issue_limit},{"gpu_merge_reads",c.merge_reads},
            {"gpu_read_window_ps",c.read_window.value},{"gpu_cycle_ps",c.cycle.value},{"gpu_issue_width",c.issue_width},{"data_mode",s.data_mode}};
    header["sector_requests"]=c.sector_requests;
    header["write_buffers"]=c.write_buffers;
    header["write_deadline_ps"]=c.write_deadline.value;
    if(!s.time.is_null()) header["time"]=s.time;
    return header;
}
Json media_evidence_header(const MediaSettings& s) {
    auto header=media_header(s);
    for(auto& value:header) if(value.is_number_unsigned()) value=std::to_string(value.get<std::uint64_t>());
    return header;
}
ConfiguredMedia::ConfiguredMedia(MediaSettings settings)
    :settings_(std::move(settings)),backend_(resolved_media(settings_),events_,parse_gpu_remap(settings_.remap)),
     controller_(backend_.host,events_,{},preload_config(settings_.controller,backend_.configuration.values().device.geometry.host_channels,settings_.preload_width)),
     reads_(backend_.configuration.values().device.geometry.host_channels),peaks_(reads_.size()) {
    if(auto* port=settings_.data_port) {
        backend_.host.set_statistics_sink(*port);
        backend_.device.set_statistics_sink(*port);
        controller_.set_read_mapping_observer([this,port](auto child,auto backend,U64 address,bool merged) {
            const auto& piece=child_parent_.at(child.value);
            if(piece.address/64!=address/64) throw std::logic_error("controller mapped a different read key");
            port->bind(piece.parent,backend.value,piece.address,piece.bytes,merged);
            if(observer_)observer_->mapped(piece.parent,child.value,backend.value,piece.address,piece.bytes,merged);
#ifdef GPU_RA_ONLINE_AUDIT
            if(active_read_audit){
                auto actual=backend_.interleaver.map(GlobalByteAddress{piece.address});
                active_read_audit->route(child.value,actual.channel,actual.local.value);
            }
#endif
        });
    }
    backend_.device.set_trace([this](const DeviceTrace& e){
        if(!reading_) return;
        std::string_view action(e.action);
        if(observer_)observer_->device(e,backend_.device.reads().outstanding(e.channel));
        if(action=="read-accepted") {
            ++reads_.at(e.channel);
            peaks_.at(e.channel)=std::max<U64>(peaks_.at(e.channel),backend_.device.reads().outstanding(e.channel));
        }
        if(e.target && (action=="sense-issue" || action=="cache-hit")) {
            const auto& p=*e.target; accessed_.emplace(p.channel,p.die,p.bank,p.block,p.page);
            if(action=="sense-issue")
                sensed_versions_.emplace(p.channel,p.die,p.bank,p.block,p.page,backend_.device.media().erase_count(block_of(p)));
        }
    });
    controller_.set_result_observer([this](GlobalRequestId id,const GpuRequestResult& done){
        if(!reading_) {
            if(!done.success) throw std::runtime_error("image preload: "+done.reason);
            return;
        }
        const auto child=child_parent_.find(id.value);
        if(child==child_parent_.end()) throw std::logic_error("unknown read completion");
        auto& parent=parents_.at(child->second.parent);
        if(observer_)observer_->completed(id.value,done.issued.value,done.completed.value,done.success);
        --parent.pending; parent.at=std::max(parent.at,done.completed.value); parent.success &= done.success;
        completed_=std::max(completed_,done.completed.value);
        child_parent_.erase(child);
    });
    backend_.host.start_incremental(); controller_.start();
}
ConfiguredMedia::U64 ConfiguredMedia::capacity() const {
    const auto& g=backend_.configuration.values().device.geometry;
    return checked_mul(g.host_channels,g.channel_bytes());
}
void ConfiguredMedia::seed_group(U64 page) {
    const auto& cfg=backend_.configuration.values();
    const bool subpage=cfg.address.interleave_bytes<4096;
    const auto group_size=subpage ? cfg.device.geometry.host_channels : 1u;
    // Sparse samples and large grouped stripes can start halfway through a NAND
    // block. Materialize its preceding local pages in program order through
    // the same remap. For sub-page stripes each seed fills all peer channels.
    const auto local=backend_.interleaver.map(GlobalByteAddress{page*4096});
    auto logical=backend_.device.layout().logical_view(local);
    const auto last=logical.page;
    for(PageId previous=0;previous<last;++previous) {
        logical.page=previous; logical.byte_offset=0;
        ChannelAddress prefix{local.channel,backend_.device.layout().encode_logical(logical)};
        const auto missing=backend_.interleaver.inverse(prefix).value/4096;
        if(!image_.count(missing)) {
            seed_group(missing); drain(); controller_.retire_completed_history();
        }
    }
    const U64 first=subpage ? backend_.interleaver.map(GlobalByteAddress{page*4096}).local.value/4096*group_size : page;
    for(unsigned i=0;i<group_size;++i) {
        const U64 address=subpage?backend_.interleaver.undo_page_permutation((first+i)*4096):(first+i)*4096;
        if(image_.count(address/4096)) continue;
        U64 content=1;
        if(!subpage) {
            const auto block=backend_.device.layout().logical_view(backend_.interleaver.map(GlobalByteAddress{address})).block;
            content=versions_.try_emplace(block,versions_.size()+1).first->second;
        }
        image_.emplace(address/4096,content);
        GpuTraceRequest work;
        work.request={GlobalRequestId{++next_id_},Op::Write,GlobalByteAddress{address},4096,content};
        work.request.not_before=events_.now();
        controller_.enqueue(std::move(work));
    }
}
void ConfiguredMedia::preload(U64 base,U64 bytes) {
    if(reading_ || !bytes || base%4096 || bytes%4096 || checked_add(base,bytes)>capacity())
        throw std::invalid_argument("invalid read-only weight image");
    for(U64 offset=0;offset<bytes;offset+=4096) {
        const auto page=(base+offset)/4096;
        if(!image_.count(page)) seed_group(page);
        if((offset/4096+1)%16==0) { drain(); controller_.retire_completed_history(); }
    }
    drain(); controller_.retire_completed_history();
}
void ConfiguredMedia::begin_reads() {
    if(reading_) return;
    drain();
    if(settings_.data_port) settings_.data_port->freeze(backend_.interleaver);
    image_peak_=controller_.statistics().peak_resident_fragments;
    controller_.begin_interval(settings_.controller);
    origin_=completed_=now();
    senses_=backend_.device.statistics().senses; hits_=backend_.device.statistics().cache_hits;
    reading_=true;
}
void ConfiguredMedia::enqueue(U64 parent,U64 arrival,U64 address,U64 bytes,std::optional<U64> expected_override) {
    if(!bytes || checked_add(address,bytes)>capacity() || arrival<now()) throw std::invalid_argument("invalid GPU read range or arrival");
    if(!settings_.controller.sector_requests && (address%64 || bytes%64))
        throw std::invalid_argument("partial demand requires sector requests");
    const auto end=address+bytes;
    for(auto page=address/4096;page<=(end-1)/4096;++page)
        if(!image_.count(page)) throw std::out_of_range("read outside preloaded image");
    begin_reads();
    if(settings_.data_port)settings_.data_port->submitted(parent,address,bytes);
    // An arrival callback closes the previous tick without consuming the caller's exclusive horizon.
    for(auto pos=address;pos<end;) {
        const auto count=std::min<U64>(64-pos%64,end-pos);
        GpuTraceRequest work; work.request={GlobalRequestId{++next_id_},Op::Read,GlobalByteAddress{pos},count};
        work.request.not_before=Tick{arrival}; work.request.expected_content=expected_override.value_or(image_.at(pos/4096));
        auto& state=parents_[parent]; ++state.units; ++state.pending;
        child_parent_.emplace(work.request.id.value,Child{parent,pos,count});
        if(arrival==now()) controller_.enqueue(std::move(work));
        else events_.schedule_at(Tick{arrival},EventPhase::Arrival,[this,work=std::move(work)]() mutable {controller_.enqueue(std::move(work));});
        pos+=count;
    }
}
void ConfiguredMedia::step() {
    const auto t=events_.next_time(); if(!t) throw std::logic_error("empty GPU event queue");
    backend_.check_time(*t); events_.run_next();
    if(settings_.data_port) settings_.data_port->settle_observations();
}
bool ConfiguredMedia::advance_before(U64 bound) {
    bool advanced=false;
    while(auto next=events_.next_time()) {
        if(next->value>=bound) break;
        step(); advanced=true;
    }
    return advanced;
}
void ConfiguredMedia::advance_compute(U64 tick) {
    if(tick<now()) throw std::logic_error("target tick regression");
    if(settings_.data_port) {backend_.check_time(Tick{tick});advance_before(tick);}
    backend_.advance_open(Tick{tick});
}
void ConfiguredMedia::wait_parent(U64 parent) {
    while(parents_.at(parent).pending) step();
}
void ConfiguredMedia::drain() {
    if(settings_.data_port) {while(events_.next_time())step();}
    else backend_.drain_events();
    if(!idle()) throw std::runtime_error(std::string(reading_?"read":"preload")+" did not drain: "+controller_.waiting_reason()+
        ", pages="+std::to_string(image_.size())+", accepted="+std::to_string(backend_.device.statistics().accepted)+
        ", programs="+std::to_string(backend_.device.statistics().programs)+", pending="+std::to_string(backend_.device.activity().pending_dlus));
}
bool ConfiguredMedia::idle() {
    return child_parent_.empty() && controller_.drained() && backend_.host.activity().drained() &&
        backend_.device.activity().drained() && !events_.next_time();
}
void ConfiguredMedia::retire(U64 parent) {
    if(parents_.at(parent).pending) throw std::logic_error("unfinished GPU parent");
    if(settings_.data_port)settings_.data_port->completed(parent,parents_.at(parent).success);
    parents_.erase(parent);
    if(parents_.empty() && controller_.drained()) controller_.retire_completed_history();
}
Json ConfiguredMedia::result() const {
    const auto& s=controller_.statistics();
    const auto senses=backend_.device.statistics().senses-senses_, hits=backend_.device.statistics().cache_hits-hits_;
    const auto elapsed=completed_-origin_;
    auto j=media_header(settings_);
    j.update(Json{{"origin_ps",origin_},{"completed_ps",completed_},{"elapsed_ps",elapsed},{"effective_read_GBps",elapsed?1000.*s.requested_read_bytes/elapsed:0.},
        {"issued",s.issued},{"completed",s.completed},{"failed",s.failed},{"mshr_hits",s.mshr_hits},{"max_mshrs",s.max_mshrs},
        {"max_outstanding",s.max_outstanding},{"issue_stalls",s.issue_stalls},{"input_backpressure",s.input_backpressure},
        {"requested_read_bytes",s.requested_read_bytes},{"media_read_bytes",s.media_read_bytes},
        {"read_amplification",s.requested_read_bytes?double(s.media_read_bytes)/s.requested_read_bytes:0.},
        {"per_channel_reads",reads_},{"per_channel_mocs_peak",peaks_},{"senses",senses},{"cache_hits",hits},
        {"cache_hit_rate",senses+hits?double(hits)/(senses+hits):0.},{"unique_accessed_pages",accessed_.size()}});
    const auto& config=backend_.configuration.values();
    const auto& g=config.device.geometry;
    const U64 banks=checked_mul(checked_mul(g.host_channels,g.dies_per_channel),g.banks_per_die);
    j.update(Json{{"hbf_elapsed_ps",elapsed},{"backend_read_bytes",s.media_read_bytes},
        {"nand_sensed_bytes",checked_mul(senses,dlu_bytes)},{"unique_sensed_page_versions",sensed_versions_.size()},
        {"repeated_senses",senses-sensed_versions_.size()},{"total_banks",banks},
        {"pages_per_bank",config.execution.bank_cache_pages_per_bank},
        {"total_cache_bytes",checked_mul(checked_mul(banks,config.execution.bank_cache_pages_per_bank),dlu_bytes)},
        {"cache_denominator","cache_hits + nand_senses"},{"per_channel_unit","accepted read attempts"}});
    return j;
}
}
