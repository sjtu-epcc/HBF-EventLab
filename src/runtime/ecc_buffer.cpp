#include "hbf_eventlab/runtime/device_driver.hpp"
#include <algorithm>

namespace hbf_eventlab {
EccBufferStatistics EccBufferStatistics::snapshot(Tick at) const {
    if(at<updated) throw std::logic_error("ECC buffer time reversed");
    auto s=*this;
    const auto dt=at.value-updated.value;
    s.updated=at;
    s.reserved_page_ps=checked_add(reserved_page_ps,checked_mul(dt,reserved));
    s.occupied_page_ps=checked_add(occupied_page_ps,checked_mul(dt,occupied));
    if(capacity && reserved==capacity) s.full_time_ps=checked_add(full_time_ps,dt);
    return s;
}

void EccBufferPool::reserve(std::uint64_t ticket,Tick now,std::uint64_t wait,EccBufferStatistics& s) {
    if(full() || !entries_.emplace(ticket,Entry{now}).second)
        throw std::logic_error("invalid ECC buffer reservation");
    s=s.snapshot(now);
    s.capacity=capacity_;
    ++s.reserved;
    s.peak_reserved=std::max(s.peak_reserved,s.reserved);
    s.buffer_wait_pages+=wait!=0;
    s.buffer_wait_ps=checked_add(s.buffer_wait_ps,wait);
    s.max_wait_ps=std::max(s.max_wait_ps,wait);
}

void EccBufferPool::arrive(std::uint64_t ticket,Tick now,EccBufferStatistics& s) {
    auto& entry=entries_.at(ticket);
    if(entry.arrived) throw std::logic_error("duplicate ECC buffer handoff");
    entry.arrived=true;
    s=s.snapshot(now);
    ++s.occupied;
    s.peak_occupied=std::max(s.peak_occupied,s.occupied);
}

void EccBufferPool::release(std::uint64_t ticket,Tick now,EccBufferStatistics& s) {
    const auto& entry=entries_.at(ticket);
    if(!entry.arrived) throw std::logic_error("ECC buffer released before handoff");
    s=s.snapshot(now);
    s.holding_time_ps=checked_add(s.holding_time_ps,now.value-entry.at.value);
    --s.reserved;
    --s.occupied;
    ++s.released;
    entries_.erase(ticket);
}

EccPoolKey DeviceDriver::buffer_key(CoreLinkKey k) const {
    switch(config_.ecc_buffer.scope) {
    case EccScope::CoreChannel: return k;
    case EccScope::TsvGroup: return {k.first,topology_.group(k.second)};
    case EccScope::HostChannel: return {k.first,0};
    }
    throw std::logic_error("invalid buffer scope");
}

bool DeviceDriver::buffer_full(CoreLinkKey k) const {
    if(config_.ecc_buffer.mode!=EccBufferMode::Dedicated) return false;
    auto it=ecc_buffers_.find(buffer_key(k));
    return it!=ecc_buffers_.end() && it->second.full();
}

void DeviceDriver::buffer_event(BankKey b,std::uint64_t ticket,ReadStage stage,std::uint64_t wait) {
    const auto key=buffer_key({b.channel,topology_.core_channel(b.die)});
    const auto& s=stats_.ecc_buffers.at(key);
    pipeline_event(b,ticket,stage,0,{},EccBufferObservation{key.second,s.capacity,s.reserved,s.occupied,wait});
}

void DeviceDriver::block_buffer(CoreLinkKey k,TransferRequest& r) {
    if(r.blocked) throw std::logic_error("duplicate ECC buffer block");
    r.blocked=events_.now();
    r.pause=wire_clock(k,WireClass::Data);
    buffer_event(r.bank,r.ticket,ReadStage::EccBufferBlocked);
}

void DeviceDriver::reserve_buffer(CoreLinkKey k,const TransferRequest& r) {
    const auto key=buffer_key(k);
    auto& pool=ecc_buffers_.try_emplace(key,config_.ecc_buffer.pages_per_pool).first->second;
    pool.reserve(r.ticket,events_.now(),r.buffer_wait,stats_.ecc_buffers[key]);
    buffer_event(r.bank,r.ticket,ReadStage::EccBufferReserved,r.buffer_wait);
    if(!pool.full()) return;
    // All pending read requests from a logical source share a destination pool.
    for(auto it=core_links_.lower_bound({k.first,0});it!=core_links_.end() && it->first.first==k.first;++it)
        if(buffer_key(it->first)==key)
            it->second.update_read_waiters([&](TransferRequest& q){block_buffer(it->first,q);});
}

void DeviceDriver::arrive_buffer(BankKey b,std::uint64_t ticket) {
    const auto key=buffer_key({b.channel,topology_.core_channel(b.die)});
    ecc_buffers_.at(key).arrive(ticket,events_.now(),stats_.ecc_buffers.at(key));
    buffer_event(b,ticket,ReadStage::EccBufferArrived);
    auto& p=fills_.at(b).at(ticket);
    if(p.raw_held) {
        p.raw_held=false;
        buffer_event(b,ticket,ReadStage::RawBufferReleased);
        notify_cache(b);
    }
    if(config_.bank_release==BankRelease::EccBufferHandoff) release_read_bank(b,ticket);
    request_pump(b.channel);
}

void DeviceDriver::release_buffer(BankKey b,std::uint64_t ticket) {
    const auto key=buffer_key({b.channel,topology_.core_channel(b.die)});
    auto& pool=ecc_buffers_.at(key);
    const bool wake=pool.full();
    pool.release(ticket,events_.now(),stats_.ecc_buffers.at(key));
    buffer_event(b,ticket,ReadStage::EccBufferReleased);
    if(!wake) return;
    for(auto it=core_links_.lower_bound({b.channel,0});it!=core_links_.end() && it->first.first==b.channel;++it) {
        const auto k=it->first;
        if(buffer_key(k)!=key || !it->second.pending()) continue;
        const auto now=wire_clock(k,WireClass::Data);
        // Remove wire service during capacity stalls, including partial packets.
        // Keep original ready time for FCFS. Only eligible intervals count as wire wait.
        it->second.update_read_waiters([&](TransferRequest& r) {
            if(!r.blocked) throw std::logic_error("missing ECC buffer block");
            r.buffer_wait=checked_add(r.buffer_wait,events_.now().value-r.blocked->value);
            r.clock.command+=now.command-r.pause.command;
            r.clock.data+=now.data-r.pause.data;
            r.clock.program+=now.program-r.pause.program;
            r.clock.own_command+=now.own_command-r.pause.own_command;
            r.clock.own_data+=now.own_data-r.pause.own_data;
            r.blocked.reset();
        });
        request_grant(k);
    }
}
} // namespace hbf_eventlab
