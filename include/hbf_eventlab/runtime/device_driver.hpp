#pragma once
#include <ostream>
#include "hbf_eventlab/runtime/core_data_link.hpp"
#include "hbf_eventlab/runtime/ecc_buffer.hpp"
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
#include <deque>
#include <set>

namespace hbf_eventlab {
struct DeviceActivity {
    std::size_t unsettled_transfers=0, ingress=0, in_flight_requests=0, outstanding=0,
                pending_dlus=0, bank_operations=0, waiting_erases=0, window_reads=0,
                queued_reads=0, egress=0, in_flight_responses=0, feedback_events=0,
                protected_cache_slots=0, filling_cache_slots=0, scheduled_driver_events=0, queued_wakeups=0,
                queued_transfers=0, serializing=0, propagating=0, active_fills=0,
                pending_fills=0, raw_reserved=0, raw_occupied=0;
    std::size_t command_serializing=0, command_propagating=0, command_slot_waiters=0;
    std::size_t retry_reads=0,sram_pending=0,sram_busy=0,sram_tail=0;
    std::size_t ecc_waiting=0,ecc_decoding=0,ecc_reserved=0,ecc_occupied=0;
    std::size_t pending_program_data=0;
    bool drained() const;
};
struct CommandLinkStatistics {
    std::uint64_t grants=0, busy_ps=0, wait_ps=0, max_wait_ps=0, arrivals=0;
};
struct WireClassStatistics {
    std::uint64_t grants=0,busy_ps=0,mixed_wins=0,max_consecutive=0,
                  wait_command_ps=0,wait_data_ps=0,max_wait_ps=0;
};
struct SharedWireStatistics {
    WireClassStatistics command,data;
    std::uint64_t interrupted=0,interrupted_command_ps=0,interrupted_data_ps=0;
};
using TsvGroupKey=std::pair<ChannelId,std::uint32_t>;
struct TsvClassStatistics {
    std::uint64_t grants=0,busy_ps=0,contested=0,peak_channels=0,max_consecutive=0,max_wait_ps=0;
    std::uint64_t own_command_ps=0,own_data_ps=0,other_command_ps=0,other_data_ps=0;
};
struct TsvStatistics {
    TsvClassStatistics command,data;
    std::map<std::uint32_t,std::uint64_t> data_bytes;
};
using EccPoolKey=std::pair<ChannelId,std::uint32_t>;
enum class EccOutcome { Clean, CorrectedWarning, RetryRequired, RefreshRequired };
struct EccDecision {
    EccOutcome outcome=EccOutcome::Clean;
    std::uint8_t info=0;
};
struct EccStatistics {
    std::uint64_t starts=0,completed=0,wait_ps=0,max_wait_ps=0,peak_pending=0,
                  contested=0,service_ps=0,issue_busy_ps=0,peak_inflight=0;
};
using SramKey=std::pair<ChannelId,std::uint64_t>;
struct SramClassStatistics {
    std::uint64_t grants=0,bytes=0,busy_ps=0,wait_ps=0,max_wait_ps=0,peak_depth=0,
                  contested=0,forced=0;
};
struct SramStatistics {
    SramClassStatistics read,write;
    std::uint64_t readbacks=0,delayed_segments=0,completed_reads=0,
                  blocked_selections=0,blocked_selection_wait_ps=0;
};
struct DeviceStatistics {
    std::map<SramKey,SramStatistics> sram_pools;
    std::uint64_t protection_opens=0,protection_waiters=0,protection_handoffs=0,
        protection_timeouts=0,protection_credit_exits=0,protection_bypasses=0,
        protection_invalidations=0,protection_group_skips=0,protection_duration_ps=0;
    std::uint64_t ecc_clean=0,ecc_corrected_warnings=0,ecc_retry_required=0,ecc_refresh_required=0,
        device_retry_exhausted=0,retry_senses=0,retry_transfer_bytes=0,retry_ecc_service_ps=0,
        failed_fill_cancellations=0,preserved_victims=0;
    std::map<EccPoolKey,EccStatistics> ecc_pools;
    std::uint64_t ecc_decodes=0,ecc_service_ps=0,downstream_hold_ps=0;
    std::map<EccPoolKey,EccBufferStatistics> ecc_buffers;
    std::map<TsvGroupKey,TsvStatistics> tsv_groups;
    std::map<CoreLinkKey,SharedWireStatistics> shared_wires;
    std::map<CoreLinkKey,std::map<MediaOperationKind,CommandLinkStatistics>> command_links;
    std::map<CoreLinkKey,CoreLinkStatistics> core_links; // read payloads
    std::map<CoreLinkKey,CoreLinkStatistics> program_links;
    std::uint64_t read_wait_write_ps=0,write_wait_read_ps=0;
    std::uint64_t fill_service_ps=0;
    std::uint64_t sense_service_ps=0,sense_min_ps=0,sense_max_ps=0;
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
        std::uint32_t device_retries=0;
        std::uint8_t retry_stage=0;
    };
    struct PendingFill {
        ReadOperation operation;
        std::optional<CacheFill> slot;
        std::unique_ptr<PageData> snapshot;
        std::optional<Tick> blocked_at;
        std::optional<WaitId> wait;
        bool invalidated=false;
        bool sensed=false,raw_held=false;
        Tick sense_end{};
        std::uint64_t transaction=0;
        EccDecision decision{};
        bool victim_closed=false,slot_bound=false;
        Tick fill_started{};
        std::uint32_t written=0;
    };
    std::map<CoreLinkKey,CoreDataLink> core_links_;
    std::map<CoreLinkKey,std::uint64_t> command_busy_; // link -> serializing ticket
    std::size_t command_propagating_=0, command_slot_waiters_=0;
    enum class WireClass { None, Command, Data };
    struct Wire {
        WireClass last=WireClass::None;
        std::uint64_t owner=0,consecutive=0,commands=0;
        Tick start{};
        WireClock completed{};
        std::uint32_t source=0;
        std::uint64_t pages=0,command_sources=0,data_sources=0;
        std::optional<std::uint32_t> last_command,last_data,selected_command;
        std::uint64_t command_run=0,data_run=0;
        std::map<std::uint32_t,WireClock> service;
        bool scheduled=false, program=false;
    };
    std::map<TsvGroupKey,Wire> wires_,data_wires_;
    TsvGroupKey physical_key(CoreLinkKey k) const {
        return {k.first,config_.grouped()?topology_.group(k.second):k.second};
    }
    using Sources=std::map<std::uint32_t,Tick>;
    std::uint32_t choose_source(const Sources&,std::optional<std::uint32_t>) const;
    void request_tsv_data(CoreLinkKey);
    void select_tsv_data(TsvGroupKey,Wire&);
    void record_tsv(CoreLinkKey,Wire&,WireClass,std::uint64_t,WireClock,std::uint64_t);
    bool command_blocked(CoreLinkKey) const;
    struct CommandStamp {CoreLinkKey key;WireClock clock;};
    using CommandIdKey=std::pair<MediaOperationKind,std::uint64_t>;
    using Stamps=std::map<CommandIdKey,CommandStamp>;
    WireClock wire_clock(CoreLinkKey,WireClass=WireClass::Command) const;
    void arbitrate_data(ChannelId,const Stamps&);
    void take_wire(CoreLinkKey,WireClass,std::uint64_t,Tick,WireClock,std::uint64_t,bool program=false);
    bool track_data() const {return config_.shared_wire() || config_.grouped() || config_.shared_program_data();}
    std::map<std::uint64_t,ProgramOperation> pending_program_data_;
    void program_data_ready(std::uint64_t,ProgramOperation);
    void program_data_arrived(std::uint64_t);
    void program_media_start(std::uint64_t,ProgramOperation);
    void program_event(std::uint64_t,ProgramDataStage,std::uint64_t wait=0,std::uint64_t busy=0,std::uint64_t opposite=0);
    void enqueue_transfer(CoreLinkKey,TransferRequest);
    void release_wire(CoreLinkKey,WireClass,std::uint64_t);
    CoreLinkKey command_key(const MediaCandidateView&) const;
    Tick command_occupancy(MediaOperationKind) const;
    void send_command(MediaCandidateView,std::uint64_t,Tick,std::function<void()>);
    void start_sense(BankKey,std::uint64_t,std::uint64_t);
    std::size_t propagating_=0, active_fills_=0;
    void request_grant(CoreLinkKey);
    void grant_transfer(CoreLinkKey);
    void transfer_ready(BankKey,std::uint64_t);
    void transfer_start(BankKey,std::uint64_t,std::size_t);
    void transfer_finish(BankKey,std::uint64_t);
    void fill_done(BankKey,std::uint64_t);
    void pipeline_event(BankKey,std::uint64_t,ReadStage,std::size_t candidates=0,
                        std::optional<EccGrant> ecc={},std::optional<EccBufferObservation> buffer={});
    std::map<BankKey,std::map<std::uint64_t,PendingFill>> fills_;
    bool read_resource_blocked(Transaction&,PhysicalNandAddress);
    std::optional<ReadOperation> start_read(ReadCandidate,BankKey,std::uint64_t);
    void release_read_bank(BankKey,std::uint64_t);
    struct EccPool {
        PageRequestQueue queue;
        std::vector<Tick> next;
        bool scheduled=false;
    };
    std::map<EccPoolKey,EccPool> ecc_pools_;
    std::size_t ecc_waiting_=0,ecc_decoding_=0;
    std::map<EccPoolKey,EccBufferPool> ecc_buffers_;
    EccPoolKey buffer_key(CoreLinkKey) const;
    bool buffer_full(CoreLinkKey) const;
    void buffer_event(BankKey,std::uint64_t,ReadStage,std::uint64_t wait=0);
    void block_buffer(CoreLinkKey,TransferRequest&);
    void reserve_buffer(CoreLinkKey,const TransferRequest&);
    void arrive_buffer(BankKey,std::uint64_t);
    void release_buffer(BankKey,std::uint64_t);
    std::size_t raw_count(BankKey) const;
    void ecc_ready(BankKey,std::uint64_t);
    void request_ecc(EccPoolKey);
    void grant_ecc(EccPoolKey);
    void start_ecc(BankKey,std::uint64_t,std::size_t,std::optional<EccGrant>);
    void finish_ecc(BankKey,std::uint64_t,EccDecision);
    using FaultPage=std::tuple<ChannelId,std::uint32_t,std::uint32_t,std::uint64_t,PageId>;
    std::map<std::pair<FaultPage,unsigned>,EccDecision> fault_script_;
    std::set<PhysicalBlockKey> fault_seen_,fault_rewriting_;
    std::map<FaultPage,std::uint64_t> fault_ordinals_;
    std::map<FaultPage,std::uint64_t> sense_ordinals_;
    Tick sample_sense(PhysicalNandAddress,std::uint64_t& ordinal);
    struct PageProtection {
        PhysicalNandAddress page;
        std::uint64_t ticket;
        TransferAttemptId origin;
        std::uint8_t expected;
        Tick opened;
        EventId expiry;
        std::set<std::uint64_t> waiters;
    };
    std::map<FaultPage,PageProtection> protections_;
    static FaultPage page_key(PhysicalNandAddress);
    void open_protection(const Transaction&,PhysicalNandAddress,std::uint64_t,std::uint8_t);
    bool protected_miss(const Transaction&,PhysicalNandAddress) const;
    void park_miss(Transaction&,PhysicalNandAddress);
    void protection_event(const PageProtection&,ReadStage,TransferAttemptId);
    void close_protection(FaultPage,ReadStage,std::optional<TransferAttemptId> = {});
    void clear_protections(ReadStage,std::optional<ChannelId> = {},std::optional<PhysicalBlockKey> = {});
    void load_ecc_script();
    EccDecision ecc_decision(PhysicalNandAddress,unsigned);
    struct RetryRead { ReadOperation operation; Tick eligible; };
    // One entry per retained Host command, keyed by its transfer identity.
    std::map<BankKey,std::map<std::uint64_t,RetryRead>> retry_reads_;
    void queue_fill(ReadOperation,BankKey,std::uint64_t);
    void discard_fill(BankKey,std::uint64_t);
    void fail_decode(BankKey,std::uint64_t,EccDecision);
    void data_ready(BankKey,std::uint64_t);
    void sense_done(BankKey,std::uint64_t);
    void try_fill(BankKey,std::uint64_t);
    bool bind_slot(BankKey,std::uint64_t);
    void begin_write(BankKey,std::uint64_t);
    void write_tail(BankKey,std::uint64_t);
    struct SramJob {
        PhysicalNandAddress target;
        std::uint64_t attempt,ticket;
        Tick ready;
        bool write;
        std::optional<ReadOperationId> readback;
        std::uint64_t sequence=0;
    };
    struct SramPool {
        std::deque<SramJob> read,write;
        std::set<std::uint32_t> readers,writers;
        std::uint64_t consecutive=0,sequence=0;
        bool last_write=false,scheduled=false;
    };
    std::map<SramKey,SramPool> sram_;
    std::size_t sram_pending_=0,sram_busy_=0,sram_tail_=0;
    SramKey sram_key(BankKey) const;
    void enqueue_sram(SramJob);
    void request_sram(SramKey);
    void arbitrate_sram(SramKey);
    void sram_complete(SramKey,SramJob,std::uint32_t);
    void finish_hit(std::uint64_t);
    struct Channel {
        Channel(BufferCapacity c,const IReadDispatchPolicy& policy):rx(c),window(policy) {}
        // First observation in the current uninterrupted interval of eligibility.
        Stamps stamps;
        std::map<CommandIdKey,Tick> command_ready;
        BufferBudget rx;
        ReadDispatchWindow window;
        std::optional<EventId> pump,timer,edge;
        ClockDomain grid;
        std::optional<Tick> previous_due,previous_edge;
        bool sampled_ingress=false,sampled_nand=false;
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
    void wake_edge(ChannelId,Tick,bool,std::size_t);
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


