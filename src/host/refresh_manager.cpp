#include "hbf_eventlab/host/host_driver.hpp"
#include <algorithm>

namespace hbf_eventlab {
void HostDriver::set_refresh_source(RefreshSource source) {
    if(loaded_ || started_ || refresh_source_ || !source)
        throw std::logic_error("attach refresh source once before input/start");
    refresh_source_=std::move(source);
}

bool HostDriver::refresh_blocks(const LogicalBlockKey& b) const {
    return refresh_locks_.count({b.channel,b.die})!=0;
}

void HostDriver::refresh_event(const RefreshTask& task,const char* action,PageId page,std::uint64_t bytes,
                               std::optional<TransferAttemptId> attempt) {
    if(statistics_sink_)statistics_sink_->observe(StatRefresh{events_.now(),task.id,task.key.block,
        task.key.content,task.status,task.reason,action,page,bytes,attempt});
}

void HostDriver::notice_refresh(const RefreshNotice& n) {
    const ContentKey key{n.block,n.expected_content.value_or(0)};
    const auto existing=refresh_index_.find(key);
    if(n.expected_content && existing!=refresh_index_.end()) {
        auto& task=refresh_tasks_.at(existing->second);
        ++stats_.refresh_merged;
        if(n.status==ReadStatus::RefreshRequired && task.status!=n.status) {
            task.status=n.status;task.reason=n.reason;
            ++stats_.refresh_upgrades;
            refresh_event(task,"upgrade",n.page);
        }
        refresh_event(task,"merge",n.page);
        return;
    }
    next_refresh_=checked_add(next_refresh_,1);
    RefreshTask task{next_refresh_,key,events_.now(),n.status,n.reason,{},{},{},false,{}};
    const auto current=written_content_.find(n.block);
    if(!n.expected_content || current==written_content_.end()) {
        ++stats_.refresh_unavailable;
        stats_.last_refresh=events_.now();
        refresh_event(task,"unavailable",n.page);
        return;
    }
    if(current->second!=key.content) {
        ++stats_.refresh_cancelled;
        stats_.last_refresh=events_.now();
        refresh_event(task,"stale",n.page);
        return;
    }
    if(config_.refresh.max_defer.value && config_.refresh.policy!="immediate") {
        const auto at=Tick{checked_add(task.queued.value,config_.refresh.max_defer.value)};
        task.deadline=schedule(at,[this,id=task.id] {
            auto& t=refresh_tasks_.at(id);
            t.deadline.reset();t.due=true;
            request_pump(t.key.block.channel);
        });
    }
    ++stats_.refresh_queued;
    refresh_event(task,"queued",n.page);
    refresh_index_.emplace(key,task.id);
    refresh_tasks_.emplace(task.id,std::move(task));
}

bool HostDriver::prepare_refresh(RefreshTask& t) {
    const auto last=port_.description().geometry().pages_per_block-1;
    // No destructive Page 0 before both coverage and source identity are proven.
    for(PageId p=0;p<=last;++p)if(!page_succeeded(t.key,p,0))return false;
    if(retention_.pin_prefix(t.key,last))return true;
    if(!refresh_source_)return false;
    // A snapshot prevents the provider from changing data during a replay.
    for(PageId p=0;p<=last;++p)for(std::uint32_t i=0;i<fragments_per_dlu;++i) {
        const auto data=refresh_source_(t.key,p,i);
        if(!data || data->global.value%host_unit_bytes || data->token!=token_for(t.key.content,data->global))
            return false;
        LogicalNandAddress logical{};
        try {logical=splitter_.fragment(data->global,t.key.content).logical;}
        catch(const std::out_of_range&) {return false;}
        if(!(logical.block==t.key.block) || logical.page!=p || logical.byte_offset!=i*host_unit_bytes)
            return false;
        t.snapshot.push_back(*data);
    }
    return true;
}

void HostDriver::end_refresh(std::uint64_t id,const char* action) {
    auto& t=refresh_tasks_.at(id);
    const auto b=t.key.block;
    if(t.deadline) {events_.cancel(*t.deadline);owned_events_.erase(*t.deadline);}
    if(t.locked) {
        stats_.refresh_exclusive_ps=checked_add(stats_.refresh_exclusive_ps,events_.now().value-t.locked->value);
        // Queue overlap is an exposure metric. Dependencies may also delay a read.
        for(auto uid:channels_[b.channel].queue) {
            const auto& u=units_.at(uid);
            if(u.op!=Op::Read || !u.enqueue_sequence || u.fragments.front().logical.block.die!=b.die)continue;
            const auto from=std::max(t.locked->value,u.queued_at.value);
            if(from<events_.now().value) {
                ++stats_.refresh_read_overlaps;
                stats_.refresh_read_overlap_ps=checked_add(stats_.refresh_read_overlap_ps,events_.now().value-from);
            }
        }
        refresh_locks_.erase({b.channel,b.die});
        retention_.unpin(t.key);
    }
    stats_.last_refresh=events_.now();
    refresh_event(t,action);
    refresh_index_.erase(t.key);
    refresh_tasks_.erase(id);
    request_pump(b.channel);
}

bool HostDriver::advance_refresh() {
    // One state transition per closure iteration. No self-polling on a busy Die.
    // Idleness considers eligible foreground reads, not future releases.
    const auto& cfg=config_.refresh;
    for(auto& entry:refresh_tasks_) {
        auto& t=entry.second;
        const auto b=t.key.block;
        auto& version=versions_.at(t.key);
        if(t.started) {
            if(version.aborted) {
                // Keep the fence until all previously launched writes have retired.
                if(!unsettled_.at(b).empty())continue;
                ++stats_.refresh_failed;
                end_refresh(t.id,"failed");return true;
            }
            // After a write failure advance() already drives all recovery tasks.
            // Otherwise visit only live refresh jobs, never completed history.
            if(!write_error_seen_) {
                auto* rewrite=recovery_.active(t.key);
                if(!rewrite)throw std::logic_error("refresh lost its block rewrite");
                if(advance_recovery(t.key,*rewrite))return true;
            }
            continue;
        }
        if(written_content_.at(b)!=t.key.content || version.aborted) {
            ++stats_.refresh_cancelled;
            end_refresh(t.id,"stale");return true;
        }
        if(!t.locked) {
            if(refresh_locks_.size()>=cfg.max_active_tasks || refresh_blocks(b) || !version_done(t.key))continue;
            if(!t.due && cfg.policy=="deferred" && unfinished_globals_)continue;
            if(!t.due && cfg.policy=="idle_die") {
                bool busy=false;
                for(const auto& a:attempts_) {
                    const auto& u=units_.at(a.second.unit);
                    const auto target=u.fragments.front().logical.block;
                    if(u.op==Op::Read && target.channel==b.channel && target.die==b.die) {
                        busy=true;break;
                    }
                }
                if(busy)continue;
                for(auto uid:channels_[b.channel].queue) {
                    const auto& u=units_.at(uid);
                    if(u.op==Op::Read && u.fragments.front().logical.block.die==b.die && eligible(u)) {
                        busy=true;break;
                    }
                }
                if(busy)continue;
            }
            if(!prepare_refresh(t)) {
                ++stats_.refresh_unavailable;
                end_refresh(t.id,"unavailable");return true;
            }
            refresh_event(t,"backup_ready");
            if(t.deadline) {
                events_.cancel(*t.deadline);owned_events_.erase(*t.deadline);t.deadline.reset();
            }
            t.locked=events_.now();
            refresh_locks_.emplace(std::make_pair(b.channel,b.die),t.id);
            refresh_event(t,"drain");
            return true;
        }
        bool outstanding=false;
        for(const auto& a:attempts_) {
            const auto& u=units_.at(a.second.unit);
            const auto target=u.fragments.front().logical.block;
            if(target.channel==b.channel && target.die==b.die && (u.op==Op::Read || target==b)) {
                outstanding=true;break;
            }
        }
        if(outstanding)continue;
        t.started=events_.now();
        ++stats_.refresh_started;
        stats_.refresh_wait_ps=checked_add(stats_.refresh_wait_ps,t.started->value-t.queued.value);
        refresh_event(t,"start");
        auto& task=recovery_.start_refresh(t.key,port_.description().geometry().pages_per_block-1,
                                          ++version.next_pass);
        make_replay(t.key,task);
        request_pump(b.channel);
        return true;
    }
    return false;
}
} // namespace hbf_eventlab
