#pragma once
#include "hbf_eventlab/interfaces/statistics_sink.hpp"
#include <iosfwd>
#include <map>

namespace hbf_eventlab {
struct GlobalTiming {
    GlobalRequestId id; Op op; std::uint64_t bytes; Tick scheduled_release;
    std::optional<Tick> released,finished;
    LogicalResult result=LogicalResult::Pending;
    std::size_t children=0,remaining=0,failed=0;
    std::optional<Tick> last_child_finished;
    std::string reason;
    std::optional<Tick> offered,registered;
};
struct LogicalTiming {
    LogicalWorkId id; GlobalRequestId parent; ChannelAddress address;
    std::optional<std::uint64_t> content;
    std::optional<Tick> finished;
    LogicalResult result=LogicalResult::Pending;
    bool cancelled_before_release=false;
    std::string reason;
};
struct AttemptTiming {
    TransferAttemptId id; HostCommand command; Tick handoff;
    std::optional<Tick> rx_arrival,accepted,delivered,assessed;
    std::optional<std::uint8_t> status;
    std::uint8_t additional_info=0;
    std::optional<bool> host_success;
    std::optional<SendUnitId> unit;
    std::optional<Tick> queued_at;
    std::uint64_t unit_attempt=0,replay_pass=0;
    bool replay=false;
    std::vector<LogicalWorkId> work;
};
struct ResultCounts {
    std::uint64_t total=0,success=0,failed=0,pending=0,cancelled_before_release=0;
};
struct LatencySummary {
    std::uint64_t count=0,min=0,max=0,p50=0,p95=0,p99=0;
    long double mean=0;
};
struct PendingCounts {
    std::uint64_t total=0,collecting=0,ready_waiting=0,programming=0;
};
struct PendingIntegrals {
    long double total=0,collecting=0,ready_waiting=0,programming=0;
};
struct PendingSummary {
    Tick observed_from;
    std::uint32_t limit=0;
    PendingCounts current,peak;
    PendingIntegrals area,mean; // Area: context*tick; mean: contexts.
    std::uint64_t at_limit_ticks=0,opened=0,retired=0;
};
struct PendingSample { Tick at; std::uint64_t sequence; ChannelId channel; PendingCounts counts; };
enum class DluTermination { ProgramSuccess, ProgramFail, PriorProgramFail, AssemblyTimeout };
const char* to_string(DluTermination);
using DluContextKey=std::tuple<ChannelId,std::uint64_t,std::uint64_t>; // channel, local DLU, generation
struct DluProgress {
    Tick at; std::uint64_t sequence; AssemblyChange change; WritePhase phase;
    std::uint32_t received_fragments;
    std::optional<CommandId> command;
};
struct DluTiming {
    DluKey key; Generation generation; Tick opened_at,deadline;
    std::optional<Tick> ready_at,program_started_at,retired_at,program_queued_at;
    WritePhase phase=WritePhase::Collecting;
    std::uint32_t received_fragments=0;
    std::optional<DluTermination> termination;
    std::optional<WriteStatus> status;
    std::uint8_t additional_info=0;
    // Capture attempt identity at membership time: CommandId may later be reused.
    // A standalone WritePath observer has no transport attempt, represented by null.
    std::map<CommandId,std::optional<TransferAttemptId>> members;
    std::vector<DluProgress> progress;
};
struct BankTiming {
    std::uint64_t ticket; MediaOperationKind kind; PhysicalNandAddress target;
    Tick issued_at; std::optional<Tick> completed_at;
    std::uint64_t sense_service_ps=0,sense_ordinal=0;
};
struct SramSummary {
    std::uint64_t grants=0,read_bytes=0,write_bytes=0,readbacks=0,wait_ps=0,
                  observed_busy_ps=0,contested=0,forced=0;
};
struct ProgramDataSummary {
    std::uint64_t ready=0,grants=0,pages=0,bytes=0,wait_ps=0,observed_busy_ps=0,program_queued_ps=0,
                  read_wait_write_ps=0,write_wait_read_ps=0;
};
struct ClockSummary {
    std::uint64_t margins=0,same_edge=0,within_100ps=0,within_500ps=0,within_1ns=0,within_5ns=0,within_10ns=0;
    std::uint64_t acceptance_edges=0,acceptance_ps=0,timers=0,timer_ps=0,nand_edges=0,nand_ps=0;
};
class ResolvedSimulationConfiguration;
struct BandwidthSummary {
    Tick begin{},end{};
    std::map<std::string,std::uint64_t> bytes;
    std::map<std::string,double> GBps, busy_fraction, rate_over_peak;
    std::optional<double> sense_per_host_read, sense_per_unique_page;
    std::uint64_t distinct_sensed_pages=0;
};
struct StatisticsSummary {
    ClockSummary clock;
    ProgramDataSummary program_data;
    SramSummary sram;
    Tick at;
    std::map<Op,ResultCounts> globals,logical_work,attempts;
    // Keys include read/write, level, and outcome. No mixed-status latency pool.
    std::map<std::string,LatencySummary> latency;
    std::map<std::pair<Op,std::uint8_t>,std::uint64_t> responses;
    std::map<ChannelId,PendingSummary> pending_channels;
    std::map<std::string,std::uint64_t> refresh_counts;
    std::uint64_t refresh_bytes=0;
    std::uint64_t replay_attempts=0,retried_unit_attempts=0,host_verification_failures=0;
};
struct ReadTiming {
    std::optional<Tick> window_entered_at,window_left_at,service_at;
    std::optional<ReadReleaseReason> release_reason; // null for cache/terminal removal
    std::optional<ReadServiceKind> service; // null: no Cache/Sense service observed
    std::optional<std::uint64_t> bank_ticket;
};
// Exact finite-workload collector. Stores O(work + attempts + assembly changes); this is
// measurement storage in the simulator, not modeled device buffering.
// Missing milestones stay optional (JSON null); zero is a valid measured time.
class StatisticsCollector final : public IStatisticsSink {
public:
    static constexpr unsigned schema_version=2;
    void observe(const StatisticsEvent&) override;
    const auto& globals() const {return globals_;}
    const auto& logical_work() const {return work_;}
    const auto& attempts() const {return attempts_;}
    const auto& pending_timeline() const {return pending_timeline_;}
    const auto& dlu_contexts() const {return dlus_;}
    const auto& tsv_grants() const {return tsv_grants_;}
    const auto& core_link_grants() const {return core_link_grants_;}
    const auto& core_commands() const {return core_commands_;}
    const auto& refresh_events() const {return refresh_events_;}
    const auto& program_data_events() const {return program_data_;}
    const auto& sram_grants() const {return sram_grants_;}
    const auto& read_stages() const {return read_stages_;}
    const auto& bank_operations() const {return bank_operations_;}
    const auto& read_paths() const {return read_paths_;}
    const auto& read_window_releases() const {return read_window_releases_;}
    StatisticsSummary summarize(Tick at) const;
    // Schema 2, ticks (not wall-clock time). The caller supplies run stop metadata.
    // Completion window (begin,end]. A resolved config enables capacity normalization.
    BandwidthSummary bandwidth(Tick begin,Tick end,const ResolvedSimulationConfiguration* config=nullptr) const;
    void write_json(std::ostream&,Tick at,const std::string& stop_reason,
                    const ResolvedSimulationConfiguration* config=nullptr) const;
private:
    void record(const StatGlobalDefined&); void record(const StatWorkDefined&);
    void record(const StatInputRegistered&);
    void record(const StatGlobalReleased&); void record(const StatWorkFinished&);
    void record(const StatGlobalFinished&); void record(const StatAttemptStarted&);
    void record(const StatAttemptLinked&); void record(const StatAttemptAdvanced&);
    void record(const StatAttemptDelivered&); void record(const StatAttemptAssessed&);
    void record(const StatPendingInitialized&); void record(const StatDluObserved&);
    std::map<ChannelId,PendingSummary> pending_summary(Tick) const;
    void write_pending_json(std::ostream&,Tick) const;
    void record(const StatTsvGrant&);
    void record(const StatClockBoundary&);
    ClockSummary clock_;
    void record(const StatProgramData&);
    std::vector<StatProgramData> program_data_;
    void record(const StatSramGrant&);
    std::vector<StatSramGrant> sram_grants_;
    void record(const StatCoreLinkGrant&);
    void record(const StatCoreCommand&);
    void record(const StatReadStage&);
    void record(const StatRefresh&);
    void record(const StatBankOperationStarted&); void record(const StatBankOperationFinished&);
    void write_bank_json(std::ostream&,Tick) const;
    void record(const StatReadWindowEntered&); void record(const StatReadWindowRemoved&);
    void record(const StatReadWindowReleased&); void record(const StatReadServed&);
    void write_read_json(std::ostream&) const;
    std::map<TransferAttemptId,ReadTiming> read_paths_;
    std::vector<StatReadWindowReleased> read_window_releases_;
    std::vector<StatTsvGrant> tsv_grants_;
    std::vector<StatCoreLinkGrant> core_link_grants_;
    std::vector<StatCoreCommand> core_commands_;
    std::vector<StatReadStage> read_stages_;
    std::vector<StatRefresh> refresh_events_;
    std::map<std::uint64_t,BankTiming> bank_operations_;
    std::map<std::tuple<ChannelId,std::uint32_t,std::uint32_t>,std::uint64_t> active_banks_;
    void note(Tick);
    std::map<GlobalRequestId,GlobalTiming> globals_;
    std::map<LogicalWorkId,LogicalTiming> work_;
    std::map<TransferAttemptId,AttemptTiming> attempts_;
    std::map<std::pair<ChannelId,CommandId>,TransferAttemptId> command_attempts_;
    struct PendingState { PendingSummary summary; Tick last; };
    std::map<ChannelId,PendingState> pending_;
    std::map<DluContextKey,DluTiming> dlus_;
    std::map<DluKey,Generation> live_dlus_;
    std::vector<PendingSample> pending_timeline_;
    std::uint64_t next_pending_sequence_=0;
    std::map<std::tuple<ChannelId,std::uint64_t,std::uint64_t>,LogicalWorkId> write_index_;
    Tick latest_{};
};
} // namespace hbf_eventlab
