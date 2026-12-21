#pragma once
#include "hbf_eventlab/architecture/execution_configuration.hpp"
#include "hbf_eventlab/runtime/device_runtime_state.hpp"
#include <deque>
#include <optional>

namespace hbf_eventlab {
using CoreLinkKey=std::pair<ChannelId,std::uint32_t>;
// Snapshot of cumulative wire service, including any partially serialized packet.
struct WireClock { std::uint64_t command=0,data=0,own_command=0,own_data=0,program=0; };
struct TransferRequest {
    BankKey bank;
    std::uint64_t ticket;
    Tick ready;
    WireClock clock{};
    // Only used for transfers. Exclude capacity stalls from eligible wire waits.
    std::optional<Tick> blocked{};
    WireClock pause{};
    std::uint64_t buffer_wait=0;
    bool program=false; // Base -> Core, never consumes an ECC decode entry
};
struct CoreLinkStatistics {
    std::uint64_t pages=0, bytes=0, busy_ps=0, wait_ps=0, max_wait_ps=0,
                  peak_pending=0, contested_grants=0;
};
// Tickets refer to live PendingFill or ProgramQueued operations. No payload copies.
class PageRequestQueue {
public:
    void enqueue(TransferRequest);
    TransferRequest select(TransferScheduler);
    // A full decode pool pauses reads only. Keep their original FCFS positions.
    std::size_t eligible() const {return queue_.size()-blocked_;}
    Tick oldest() const {
        for(const auto& r:queue_) if(!r.blocked) return r.ready;
        throw std::logic_error("no eligible transfer");
    }
    std::size_t pending() const { return queue_.size(); }
protected:
    std::size_t blocked_=0;
    std::deque<TransferRequest> queue_;
    std::optional<BankKey> last_;
};
class CoreDataLink : public PageRequestQueue {
public:
    template<class F> void update_read_waiters(F visit) {
        blocked_=0;
        for(auto& r:queue_) if(!r.program) {
            visit(r);
            blocked_+=r.blocked.has_value();
        }
    }
    TransferRequest grant(TransferScheduler policy) {
        if(busy) throw std::logic_error("invalid core link grant");
        auto result=select(policy);
        busy=true;
        return result;
    }
    bool busy=false, arbitration_scheduled=false;
};
} // namespace hbf_eventlab
