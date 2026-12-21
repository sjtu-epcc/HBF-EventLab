#include "hbf_eventlab/host/workload.hpp"
namespace hbf_eventlab {
void HostConfiguration::validate() const {
    if(refresh.mode!="notify_only" && refresh.mode!="on_status")
        throw std::invalid_argument("host.refresh.mode: expected notify_only or on_status");
    if(refresh.policy!="immediate" && refresh.policy!="idle_die" && refresh.policy!="deferred")
        throw std::invalid_argument("host.refresh.policy: expected immediate, idle_die or deferred");
    if(!refresh.max_active_tasks)throw std::invalid_argument("host.refresh.max_active_tasks: must be positive");
    if(!max_open_dlus_per_channel) throw std::invalid_argument("host.max_open_dlus_per_channel: must be positive");
    // Both guards may be disabled explicitly. Monotonic identities still use
    // checked arithmetic, and active work is never silently discarded.
    if(max_pending_retries && !pending_retry_delay.value)
        throw std::invalid_argument("host.retry.pending_delay_ps: must be positive when Pending retries are enabled");
    if(writes!=WriteCommandMode::Fragment64 && writes!=WriteCommandMode::Burst4096)
        throw std::invalid_argument("host.write_mode: unsupported value");
    if(hints!=ReadHintMode::AllRegular && hints!=ReadHintMode::TailBatch)
        throw std::invalid_argument("host.read_hint_mode: unsupported value");
}
}
