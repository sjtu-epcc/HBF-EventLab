#include "hbf_eventlab/runtime/device_driver.hpp"
#include <algorithm>

namespace hbf_eventlab {
SramKey DeviceDriver::sram_key(BankKey b) const {
    const auto& scope=config_.sram.scope;
    if(scope=="host_channel")return {b.channel,0};
    if(scope=="core_channel")return {b.channel,topology_.core_channel(b.die)};
    if(scope=="die")return {b.channel,b.die};
    return {b.channel,static_cast<std::uint64_t>(b.die)*description_.geometry().banks_per_die+b.bank};
}

void DeviceDriver::enqueue_sram(SramJob job) {
    const auto key=sram_key(bank_of(job.target));
    auto& pool=sram_[key];
    auto& queue=job.write?pool.write:pool.read;
    auto& stats=stats_.sram_pools[key];
    auto& s=job.write?stats.write:stats.read;
    job.sequence=pool.sequence=checked_add(pool.sequence,1);
    queue.push_back(job);
    ++sram_pending_;
    s.peak_depth=std::max<std::uint64_t>(s.peak_depth,queue.size());
    emit(job.write?"sram-write-ready":"sram-read-ready",key.first,job.attempt,job.target);
    request_sram(key);
}

void DeviceDriver::request_sram(SramKey key) {
    auto& p=sram_.at(key);
    if(p.scheduled || (p.read.empty() && p.write.empty()))return;
    const auto& c=config_.sram;
    // The completion already scheduled on each occupied port is the wakeup.
    if(c.mode=="shared") {
        if(p.readers.size()>=c.shared_ports)return;
    } else if((p.read.empty() || p.readers.size()>=c.read_ports) &&
              (p.write.empty() || p.writers.size()>=c.write_ports))return;
    p.scheduled=true;
    schedule(events_.now(),EventPhase::Arrival,[this,key]{arbitrate_sram(key);});
}

void DeviceDriver::arbitrate_sram(SramKey key) {
    auto& p=sram_.at(key);
    p.scheduled=false;
    const auto& c=config_.sram;
    const bool shared=c.mode=="shared";
    auto& stats=stats_.sram_pools.at(key);
    for(;;) {
        const bool can_read=!p.read.empty() && p.readers.size()<(shared?c.shared_ports:c.read_ports);
        const bool can_write=!p.write.empty() && (shared?p.readers.size()<c.shared_ports:p.writers.size()<c.write_ports);
        if(!can_read && !can_write)return;
        const bool mixed=shared && can_read && can_write;
        bool write=!can_read,forced=false;
        if(mixed) {
            if(c.scheduler=="fcfs")write=p.write.front().sequence<p.read.front().sequence;
            else if(c.scheduler=="round_robin")write=!p.last_write;
            else {
                write=c.scheduler=="fill_first";
                forced=p.last_write==write && p.consecutive>=c.max_consecutive;
                if(forced)write=!write;
            }
        }
        auto& queue=write?p.write:p.read;
        const auto depth=queue.size();
        const auto job=queue.front();
        queue.pop_front();
        --sram_pending_;
        const auto bank=bank_of(job.target);
        std::uint32_t offset=job.target.byte_offset;
        if(write) {
            auto& f=fills_.at(bank).at(job.ticket);
            offset=f.written;
            if(!offset) {
                emit("sram-fill-grant",key.first,job.attempt,job.target);
                // A pinned victim may require one of the reads queued on this
                // same port. Leave only a CacheSpace subscription in that case.
                if(!bind_slot(bank,job.ticket)) {
                    ++stats.blocked_selections;
                    stats.blocked_selection_wait_ps=checked_add(stats.blocked_selection_wait_ps,
                                                               events_.now().value-job.ready.value);
                    continue;
                }
                begin_write(bank,job.ticket);
            } else if(job.ready<events_.now())++stats.delayed_segments;
        }
        const auto busy=c.serialization(write);
        const auto bytes=static_cast<std::uint32_t>(write?c.fill_quantum_bytes:host_unit_bytes);
        auto& ports=write && !shared?p.writers:p.readers;
        std::uint32_t port=0;
        while(ports.count(port))++port;
        ports.insert(port);
        ++sram_busy_;
        p.consecutive=mixed?(p.last_write==write?checked_add(p.consecutive,1):1):0;
        p.last_write=write;
        auto& s=write?stats.write:stats.read;
        const auto wait=events_.now().value-job.ready.value;
        ++s.grants;
        s.contested+=mixed;
        s.forced+=forced;
        stats.readbacks+=job.readback.has_value();
        s.bytes=checked_add(s.bytes,bytes);
        s.busy_ps=checked_add(s.busy_ps,busy.value);
        s.wait_ps=checked_add(s.wait_ps,wait);
        s.max_wait_ps=std::max(s.max_wait_ps,wait);
        emit(write?"sram-write-grant":"sram-read-grant",key.first,job.attempt,job.target);
        if(statistics_sink_)statistics_sink_->observe(StatSramGrant{events_.now(),job.ready,job.attempt,
            job.ticket,key.second,busy.value,depth,job.target,port,bytes,offset,write,
            job.readback.has_value(),mixed,forced});
        schedule(Tick{checked_add(events_.now().value,busy.value)},EventPhase::Completion,
                 [this,key,job,port]{sram_complete(key,job,port);});
    }
}

void DeviceDriver::sram_complete(SramKey key,SramJob job,std::uint32_t port) {
    auto& p=sram_.at(key);
    const auto& c=config_.sram;
    auto& ports=job.write && c.mode!="shared"?p.writers:p.readers;
    if(!ports.erase(port))throw std::logic_error("SRAM port released twice");
    --sram_busy_;
    const auto bank=bank_of(job.target);
    if(job.write) {
        auto& f=fills_.at(bank).at(job.ticket);
        f.written+=c.fill_quantum_bytes;
        emit("sram-segment-complete",key.first,job.attempt,job.target);
        if(f.written==dlu_bytes)write_tail(bank,job.ticket);
        else {
            job.ready=events_.now();
            enqueue_sram(job);
        }
    } else {
        // Result latency does not monopolize the port. Egress separately
        // takes over the pin when response space becomes available.
        ++sram_tail_;
        auto complete=[this,key,job] {
            --sram_tail_;
            ++stats_.sram_pools.at(key).completed_reads;
            emit("sram-read-complete",key.first,job.attempt,job.target);
            if(job.readback) {
                reads_.finish_read(*job.readback);
                request_pump(key.first);
            } else finish_hit(job.attempt);
        };
        const auto latency=config_.media_timing.cache_access.value;
        if(!latency)complete();
        else schedule(Tick{checked_add(events_.now().value,latency)},EventPhase::Completion,complete);
    }
    request_sram(key);
}
} // namespace hbf_eventlab
