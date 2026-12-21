#pragma once
#include "hbf_eventlab/common/host_protocol.hpp"
#include "hbf_eventlab/common/write_observation.hpp"
#include "hbf_eventlab/interfaces/execution_policy.hpp"
#include "hbf_eventlab/interfaces/read_dispatch.hpp"
#include <string>
#include <vector>
#include <variant>

namespace hbf_eventlab {
// Observation only: sinks must not change admission, scheduling, or event time.
// One sink belongs to one Host/Device run. Attach before load/first handoff and
// keep it alive until both producers are destroyed. Timestamps are event times.
struct StatRefresh {
    Tick at;
    std::uint64_t task;
    LogicalBlockKey block;
    std::uint64_t content;
    ReadStatus status;
    std::uint8_t reason;
    std::string action;
    PageId page;
    std::uint64_t bytes;
    std::optional<TransferAttemptId> attempt;
};
struct StatGlobalDefined { GlobalRequestId id; Op op; std::uint64_t bytes; Tick release; };
struct StatInputRegistered { GlobalRequestId id; Tick offered,registered; };
struct StatWorkDefined {
    LogicalWorkId id; GlobalRequestId parent; ChannelAddress address;
    std::optional<std::uint64_t> content;
};
struct StatGlobalReleased { GlobalRequestId id; Tick at; };
struct StatWorkFinished { LogicalWorkId id; Tick at; bool success; std::string reason; };
struct StatGlobalFinished { GlobalRequestId id; Tick at; bool success; std::string reason; };
struct StatAttemptStarted { TransferAttemptId id; HostCommand command; Tick at; };
struct StatAttemptLinked {
    TransferAttemptId id; SendUnitId unit; Tick queued_at;
    std::uint64_t unit_attempt; bool replay; std::uint64_t replay_pass;
    std::optional<std::uint64_t> content;
    // Normal commands provide original IDs. Replay resolves the original write
    // footprint by (channel, local address, content); no fabricated new work IDs.
    std::vector<LogicalWorkId> work;
};
enum class AttemptMilestone { RxArrival, Accepted };
struct StatAttemptAdvanced { TransferAttemptId id; AttemptMilestone stage; Tick at; };
struct StatAttemptDelivered {
    TransferAttemptId id; Tick at; Op op; std::uint8_t status; std::uint8_t additional_info=0;
};
// Host verification can fail even when the device returned ReadStatus::Success.
struct StatAttemptAssessed { TransferAttemptId id; Tick at; bool success; };
struct StatPendingInitialized { ChannelId channel; std::uint32_t limit; Tick at; };
struct StatDluObserved { Tick at; AssemblyObservation observation; };
// Bank ticket identity is owned by DeviceRuntimeState; observe only successful issues.
struct StatBankOperationStarted { std::uint64_t ticket; MediaOperationKind kind; PhysicalNandAddress target; Tick at;
    std::uint64_t sense_service_ps=0, sense_ordinal=0;
};
struct StatBankOperationFinished { std::uint64_t ticket; Tick at; };
enum class ReadStage { SenseFinish, TransferReady, TransferStart, TransferFinish,
                       DataReady, FillWait, FillStart, FillComplete, EccReady, EccStart, EccFinish,
                       EccBufferBlocked, EccBufferReserved, EccBufferArrived,
                       EccBufferReleased, RawBufferReleased, ProtectionOpen, ProtectionWait,
                       ProtectionHandoff, ProtectionTimeout, ProtectionCredit, ProtectionBypass, ProtectionInvalidate };
inline const char* read_stage_name(ReadStage s) {
    switch(s) {
    case ReadStage::ProtectionOpen: return "protection-open";
    case ReadStage::ProtectionWait: return "protection-wait";
    case ReadStage::ProtectionHandoff: return "protection-handoff";
    case ReadStage::ProtectionTimeout: return "protection-timeout";
    case ReadStage::ProtectionCredit: return "protection-credit";
    case ReadStage::ProtectionBypass: return "protection-bypass";
    case ReadStage::ProtectionInvalidate: return "protection-invalidate";
    case ReadStage::SenseFinish: return "sense-finish";
    case ReadStage::TransferReady: return "transfer-ready";
    case ReadStage::TransferStart: return "transfer-start";
    case ReadStage::TransferFinish: return "transfer-finish";
    case ReadStage::EccBufferBlocked: return "ecc-buffer-blocked";
    case ReadStage::EccBufferReserved: return "ecc-buffer-reserved";
    case ReadStage::EccBufferArrived: return "ecc-buffer-arrived";
    case ReadStage::EccBufferReleased: return "ecc-buffer-released";
    case ReadStage::RawBufferReleased: return "raw-buffer-released";
    case ReadStage::EccReady: return "ecc-ready";
    case ReadStage::EccStart: return "ecc-start";
    case ReadStage::EccFinish: return "ecc-finish";
    case ReadStage::DataReady: return "data-ready";
    case ReadStage::FillWait: return "fill-wait";
    case ReadStage::FillStart: return "fill-start";
    case ReadStage::FillComplete: return "cache-fill";
    }
    throw std::invalid_argument("unknown read stage");
}
enum class CommandStage { Grant, Serialized, Arrived };
inline const char* command_stage_name(CommandStage s) {
    switch(s) {
    case CommandStage::Grant: return "command-grant";
    case CommandStage::Serialized: return "command-serialized";
    case CommandStage::Arrived: return "command-arrived";
    }
    throw std::invalid_argument("invalid command stage");
}
// One non-preemptible port interval. attempt identifies the original read.
struct StatSramGrant {
    Tick at,ready;
    std::uint64_t attempt,ticket,pool,busy_ps,depth;
    PhysicalNandAddress target;
    std::uint32_t port,bytes,offset;
    bool write,readback,contested,forced;
};
struct StatTsvGrant {
    Tick at;
    ChannelId channel;
    std::uint32_t core_channel,tsv_group;
    std::uint64_t ticket;
    bool command,shared,round_robin;
    std::uint64_t eligible_channels,wire_ps,own_command_ps,own_data_ps,other_command_ps,other_data_ps;
};
struct StatCoreLinkGrant {
    Tick at;
    ChannelId channel;
    std::uint32_t core_channel;
    std::uint64_t ticket;
    std::string selected_class,previous_class,arbitration_policy;
    std::uint64_t command_candidates,data_candidates,wire_ps,wait_command_ps,wait_data_ps;
};
enum class ProgramDataStage { Ready, Grant, Serialized, Arrived, ReadInterference };
inline const char* program_data_name(ProgramDataStage s) {
    switch(s) {
    case ProgramDataStage::Ready:return "program-data-ready";
    case ProgramDataStage::Grant:return "program-data-grant";
    case ProgramDataStage::Serialized:return "program-data-serialized";
    case ProgramDataStage::Arrived:return "program-data-arrived";
    case ProgramDataStage::ReadInterference:return "read-wait-program-data";
    }
    throw std::invalid_argument("invalid program data stage");
}
struct StatProgramData {
    Tick at;
    std::uint64_t ticket;
    PhysicalNandAddress target;
    std::uint32_t core_channel;
    ProgramDataStage stage;
    std::uint64_t wait_ps=0,busy_ps=0,opposite_ps=0;
};
struct StatCoreCommand {
    std::uint64_t ticket;
    Tick at, eligible;
    MediaOperationKind kind;
    PhysicalNandAddress target;
    std::uint32_t core_channel;
    CommandStage stage;
};
struct EccGrant {
    std::uint32_t pool,engine;
    std::uint64_t wait_ps,latency_ps,initiation_interval_ps;
};
struct EccBufferObservation {
    std::uint32_t pool,capacity; // zero capacity denotes unlimited
    std::uint64_t reserved,occupied,wait_ps;
};
struct PhysicalReadObservation {
    TransferAttemptId attempt;
    std::uint32_t internal_retries;
    std::uint8_t stage, status, info;
};
struct ProtectionObservation {
    TransferAttemptId attempt;
    std::uint8_t expected_stage;
    std::uint64_t elapsed_ps;
};
struct StatReadStage {
    std::uint64_t ticket;
    Tick at;
    ChannelId channel;
    std::uint32_t core_channel;
    ReadStage stage;
    std::uint64_t candidates; // queue depth including the winner at a shared grant
    std::optional<EccGrant> ecc{}; // engine_pool, ecc-start only
    std::optional<EccBufferObservation> buffer{};
    std::optional<PhysicalReadObservation> decode{};
    std::optional<ProtectionObservation> protection{};
};
// One coalesced boundary per channel and stage, not per queued request.
enum class ClockStage { Acceptance, Timer, Nand };
struct StatClockBoundary {
    ChannelId channel;
    ClockStage stage;
    Tick at,edge,phase;
    std::uint64_t count;
};
struct StatReadWindowEntered {
    TransferAttemptId id; Tick at;
    std::optional<Tick> nominal_due{},sample_edge{};
    bool previous_timer=false;
};
struct StatReadWindowRemoved { TransferAttemptId id; Tick at; };
struct StatReadWindowReleased {
    ChannelId channel; std::vector<TransferAttemptId> members;
    ReadReleaseReason reason; Tick first_arrival,deadline,at;
};
enum class ReadServiceKind { Cache, Sense };
// Actual cache pin / successful sense issue, not an arrival-time prediction.
struct StatReadServed { TransferAttemptId id; ReadServiceKind kind; std::optional<std::uint64_t> bank_ticket; Tick at; };
using StatisticsEvent=std::variant<StatGlobalDefined,StatInputRegistered,StatWorkDefined,StatGlobalReleased,
    StatWorkFinished,StatGlobalFinished,StatAttemptStarted,StatAttemptLinked,
    StatAttemptAdvanced,StatAttemptDelivered,StatAttemptAssessed,StatPendingInitialized,StatDluObserved,StatBankOperationStarted,StatBankOperationFinished,
    StatReadWindowEntered,StatReadWindowRemoved,StatReadWindowReleased,StatReadServed,StatReadStage,StatCoreCommand,StatCoreLinkGrant,StatTsvGrant,StatRefresh,StatSramGrant,StatProgramData,StatClockBoundary>;
class IStatisticsSink {
public:
    virtual ~IStatisticsSink()=default;
    virtual void observe(const StatisticsEvent&)=0;
};
} // namespace hbf_eventlab
