#pragma once
#include <ostream>
#include "hbf_eventlab/interfaces/host_port.hpp"
#include "hbf_eventlab/interfaces/statistics_sink.hpp"
#include "hbf_eventlab/runtime/read_path.hpp"
#include "hbf_eventlab/runtime/bank_cache.hpp"
#include "hbf_eventlab/runtime/link_buffers.hpp"
#include "hbf_eventlab/policies/reference_address_layout.hpp"
#include "hbf_eventlab/policies/read_dispatch.hpp"
#include "hbf_eventlab/policies/execution_policies.hpp"
#include <variant>
#include <memory>
#include <queue>

namespace hbf_eventlab {
struct DeviceActivity {
    std::size_t unsettled_transfers=0, ingress=0, in_flight_requests=0, outstanding=0,
                pending_dlus=0, bank_operations=0, waiting_erases=0, window_reads=0,
                queued_reads=0, egress=0, in_flight_responses=0, feedback_events=0,
                protected_cache_slots=0, filling_cache_slots=0, scheduled_driver_events=0, queued_wakeups=0,
                pending_fills=0, raw_reserved=0, raw_occupied=0;
    bool drained() const;
};
struct DeviceStatistics {
    std::uint64_t handoffs=0, request_transfers=0, accepted=0, delivered=0,
                  senses=0, cache_hits=0, programs=0, erases=0, window_batches=0,
                  cache_blocked=0, ingress_attempts=0, reserved_hits=0,
                  fill_waits=0, fill_wait_ps=0, fills_completed=0, raw_full_checks=0,
                  peak_raw_reserved_per_bank=0, sense_completions=0, data_ready=0;
};
struct DeviceTrace {
    const char* action;
    Tick at;
    ChannelId channel;
    std::uint64_t identity;
    std::optional<PhysicalNandAddress> target;
};
// Autonomous local-device execution. HostDriver supplies Global splitting/recovery.
// All mutation lives on the EventQueue thread. Events and supplied policies outlive driver.
class DeviceDriver : public IHostPort {
public:
    using Receiver=std::function<void(const DeliveredResponse&)>;
    DeviceDriver(StaticDeviceDescription,ExecutionConfiguration,EventQueue&,
                 std::unique_ptr<INandSchedulingPolicy> = {},
                 std::unique_ptr<IUcieArbitrationPolicy> = {},
                 std::unique_ptr<IReadDispatchPolicy> = {});
    ~DeviceDriver();
    DeviceDriver(const DeviceDriver&)=delete;
    DeviceDriver& operator=(const DeviceDriver&)=delete;
    std::vector<WaitObservation> channel_send_blockers(ChannelId) const override;
    // Taken starts serialization and reserves RX; no synchronous callback.
    // NotTaken retains source ownership: subscribe returned keys before retrying.
    HandoffResult try_submit(const LocalTransaction&,Receiver,AcceptanceObserver = {}) override;
    AdmissionWaitRegistry& notifications() { return signals_; }
    void set_runtime_profile(RuntimeProfile& profile) {
        if(next_attempt_)throw std::logic_error("attach Device diagnostics before input");
        signals_.set_runtime_profile(profile);
    }
    const StaticDeviceDescription& description() const { return description_; }
    const ExecutionConfiguration& configuration() const { return config_; }
    const CoreChannelTopology& topology() const { return topology_; }
    const ReferenceAddressLayout& layout() const { return layout_; }
    const NandMediaState& media() const { return media_; }
    const WritePath& writes() const { return writes_; }
    const ReadPath& reads() const { return reads_; }
    const BankCache& cache() const { return cache_; }
    const BufferBudget& ingress(ChannelId ch) const;
    const BufferBudget& egress(ChannelId ch) const { return egress_.budget(ch); }
    const DeviceRuntimeState& resources() const { return runtime_; }
    // Read-only diagnostic for verifying configured retirement budget.
    std::uint64_t capacity_hole_limit(ChannelId ch) const { return capacity_.hole_limit(ch); }
    DeviceActivity activity() const;
    const DeviceStatistics& statistics() const { return stats_; }
    // Attach before the first transfer. No sink means no measurement history.
    void set_statistics_sink(IStatisticsSink&);
    // Fault input and optional streaming diagnostics; no unbounded history in Device.
    void set_program_outcome(std::function<ProgramOutcome(const ProgramOperation&)> f) { outcome_=std::move(f); }
    void set_read_order_observations(std::ostream& out) { read_order_out_=&out; }
    void set_trace(std::function<void(const DeviceTrace&)> f) { trace_=std::move(f); }
    void declare_discardable(ChannelId,std::uint64_t);
    bool quiesce_pair(ChannelId,std::uint64_t,std::uint64_t);
    void cancel_quiesce(ChannelId,std::uint64_t,std::uint64_t);
    RemapResult commit_swap(ChannelId,std::uint64_t,std::uint64_t);
private:
    enum class Stage { Link, Ingress, Accepted, Egress, ResponseLink, Feedback };
    struct Transaction {
        TransferAttemptId id;
        LocalTransaction input;
        Receiver receiver;
        AcceptanceObserver acceptance;
        Stage stage=Stage::Link;
        std::uint64_t accepted_sequence=0;
        std::uint64_t sense_round=0; // assigned once, when a released miss first passes its read dependencies
        std::optional<WaitId> wait;
        std::optional<ReadCandidate> read;
        bool observed_order_wait=false;
        bool released=false,cache_pending=false,response_ready=false;
        std::optional<ReadResultLease> cache_result;
        std::optional<PhysicalNandAddress> target;
        std::optional<ReadResultId> egress;
        bool egress_in_path=false;
        std::optional<DeviceResponse> delivered;
    };
    struct PendingFill {
        ReadOperation operation;
        std::optional<CacheFill> slot;
        std::unique_ptr<PageData> snapshot;
        std::optional<Tick> blocked_at;
        std::optional<WaitId> wait;
        bool invalidated=false;
        bool sensed=false;
    };
    std::map<BankKey,std::map<std::uint64_t,PendingFill>> fills_;
    bool read_resource_blocked(Transaction&,PhysicalNandAddress);
    std::optional<ReadOperation> start_read(ReadCandidate,BankKey,std::uint64_t);
    void release_read_bank(BankKey,std::uint64_t);
    void data_ready(BankKey,std::uint64_t);
    void sense_done(BankKey,std::uint64_t);
    void try_fill(BankKey,std::uint64_t);
    struct Channel {
        Channel(BufferCapacity c,const IReadDispatchPolicy& policy):rx(c),window(policy) {}
        BufferBudget rx;
        ReadDispatchWindow window;
        std::optional<EventId> pump,timer;
        std::optional<WaitId> response_wait;
        bool request_busy=false,response_busy=false;
        std::size_t request_flights=0,response_flights=0,feedback=0;
        // Transaction nodes are stable in the owning map until feedback removes
        // them. Keep handoff order without another tree lookup on each scan.
        std::map<std::uint64_t,Transaction*> transactions;
        // Keep handoff order in each pump phase, as in the active directory.
        std::map<std::uint64_t,Transaction*> ingress_ready, read_candidates, reads_to_check;
        std::map<std::uint64_t,Transaction*> responses_ready;
        std::optional<std::pair<std::size_t,std::size_t>> egress_blocked_at;
        // The built-in FIFO chooses the earliest accepted response that has
        // acquired Egress space. A smaller key can become ready later.
        using EgressKey=std::pair<std::uint64_t,std::uint64_t>;
        std::priority_queue<EgressKey,std::vector<EgressKey>,std::greater<EgressKey>> egress_fifo;
        std::map<std::uint64_t,Transaction*> egress_custom;
        std::map<DluKey,std::uint64_t> programs;
        std::map<CandidateId,std::uint64_t> erases;
    };
    EventId schedule(Tick,EventPhase,std::function<void()>);
    void pump(ChannelId);
    void request_pump(ChannelId);
    void watch_responses(ChannelId);
    void mark_response_ready(ChannelId,CommandId);
    void clear_read_candidate(Transaction&);
    void wait(Transaction&,const std::vector<WaitKey>&);
    bool admit(Transaction&);
    void release_batches(ChannelId,const std::vector<DispatchBatch>&);
    void update_timer(ChannelId);
    void remove_window(Transaction&);
    bool try_cache(Transaction&);
    void execute_media(ChannelId);
    void queue_responses(ChannelId);
    void start_response(ChannelId);
    void deliver(std::uint64_t);
    void notify_cache(BankKey);
    void notify_bank(BankKey);
    const Transaction* prior_sense(const Transaction&,BankKey) const;
    void observe_served_page(const Transaction&,const PhysicalNandAddress&);
    void end_order_wait(Transaction&);
    void notify_sense_order(const Transaction&);
    void emit(const char*,ChannelId,std::uint64_t,std::optional<PhysicalNandAddress> = {});
    Transaction* find(ChannelId,CommandId);
    static WaitKey bank_wait(WaitReason,BankKey);
    StaticDeviceDescription description_;
    ExecutionConfiguration config_;
    EventQueue& events_;
    CoreChannelTopology topology_;
    ReferenceAddressLayout layout_;
    ZoneMapping zones_;
    BlockReplacement replacements_;
    NandMediaState media_;
    CapacityRetirementCoordinator capacity_;
    AdmissionWaitRegistry signals_;
    CommandAdmission admission_;
    BankCache cache_;
    EgressBuffer egress_;
    WritePath writes_;
    ReadPath reads_;
    DeviceRuntimeState runtime_;
    std::unique_ptr<INandSchedulingPolicy> nand_policy_;
    std::unique_ptr<IUcieArbitrationPolicy> link_policy_;
    std::unique_ptr<IReadDispatchPolicy> dispatch_policy_;
    std::vector<std::unique_ptr<Channel>> channels_;
    std::map<std::uint64_t,Transaction> transactions_;
    std::map<CommandKey,std::uint64_t> identities_;
    std::set<EventId> events_owned_;
    std::uint64_t next_attempt_=0;
    std::uint64_t last_sense_round_=0;
    DeviceStatistics stats_;
    IStatisticsSink* statistics_sink_=nullptr;
    std::function<ProgramOutcome(const ProgramOperation&)> outcome_=[](const auto&){return ProgramOutcome::Success;};
    std::ostream* read_order_out_=nullptr;
    std::function<void(const DeviceTrace&)> trace_;
};
} // namespace hbf_eventlab


