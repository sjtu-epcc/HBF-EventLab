#pragma once
#include "hbf_eventlab/architecture/device_description.hpp"
#include "hbf_eventlab/architecture/ucie_profile.hpp"
#include <string>
#include "hbf_eventlab/infrastructure/clock_domain.hpp"
namespace hbf_eventlab {
// Fixed execution time base, not an adjustable hardware parameter.
inline constexpr std::uint64_t picoseconds_per_tick=1;
struct BufferCapacity {
    std::size_t entries;
    std::size_t payload_bytes; // payload only; control metadata consumes an entry
};
struct BufferConfiguration {
    // Model capacities per UCIe channel, NOT mandated adapter depths.
    BufferCapacity ingress{16,16384}, egress{8,512};
};
struct MediaVariationConfiguration {
    std::string sense_model="fixed",sense_scope="per_page";
    Tick sense_half_range{0};
    std::uint64_t seed=0;
};
struct MediaTimingConfiguration {
    // Illustrative, uncalibrated durations. Tick = 1 ps.
    Tick sense{100000}, program{500000}, erase{1000000}, cache_access{100};
};
struct LinkOverheadConfiguration {
    // Model service-byte equivalents, NOT literal AXI packet sizes.
    std::uint64_t request_control_bytes=16;
    std::uint64_t response_control_bytes=16;
    // May be zero; additional delay after serialization, without holding link BW.
    Tick request_fixed_latency{100}, response_fixed_latency{100};
};
struct UcieExecutionConfiguration {
    UcieSpeedGrade speed_grade=UcieSpeedGrade::Grade1;
    LinkOverheadConfiguration overhead;
    std::string accounting="legacy_additive";
    // In payload mode the grade already budgets overhead on data-bearing packets.
    // Pure control still consumes its own lane, including error responses.
    std::uint64_t service_bytes(bool response,std::uint64_t payload) const {
        if(payload && accounting=="effective_payload") return payload;
        return checked_add(response?overhead.response_control_bytes:overhead.request_control_bytes,payload);
    }
    std::uint64_t effective_gbytes_per_second() const { return ucie_speed_profile(speed_grade).effective_gbytes_per_second; }
    Tick serialization(std::uint64_t service_bytes) const;
};
struct ReadDispatchConfiguration {
    std::string policy="window";
    Tick wait{10000}; // 0 releases without an accumulation delay
    std::size_t threshold=32; // 0 disables count trigger; timer/Batch remain active
};
enum class CacheAllocation { EarlyEviction, EarlyReservation, LateAllocation };
enum class BankRelease { FillComplete, RawBufferHandoff, EccBufferHandoff };
enum class SenseOrder { Accepted, ReadyRound };
enum class AllocationTiming { Preset, SenseStart, DataReady };
enum class HitClosure { Preset, Allocation, SenseComplete, TransferStart, DataReady, FillStart };
enum class CoreLinkMode { Auto, Ideal, FixedDelay, SharedLink };
enum class TransferScheduler { Fcfs, RoundRobin };
enum class CoreOrganization { Separate, Shared };
enum class CoreArbitration { CommandFirst, DataFirst, RoundRobin };
enum class TsvMode { Embedded, Grouped };
enum class TsvScope { DataOnly, CommandAndData };
struct TsvConfiguration {
    TsvMode mode=TsvMode::Embedded;
    TsvScope scope=TsvScope::DataOnly;
    TransferScheduler scheduler=TransferScheduler::RoundRobin;
};
struct CoreLinkConfiguration {
    CoreOrganization organization=CoreOrganization::Separate;
    CoreArbitration arbitration=CoreArbitration::RoundRobin;
};
struct CoreCommandLinkConfiguration {
    CoreLinkMode mode=CoreLinkMode::Ideal;
    Tick sense_latency{0}, program_latency{0}, erase_latency{0};
    Tick sense_occupancy{0}, program_occupancy{0}, erase_occupancy{0};
    Tick pipeline_latency{0};
    void validate() const;
};
struct ProgramDataLinkConfiguration {
    CoreLinkMode mode=CoreLinkMode::Ideal;
    Tick transfer{0};
};
struct CoreDataLinkConfiguration {
    CoreLinkMode mode=CoreLinkMode::Auto;
    std::uint64_t bandwidth_bytes_per_second=0;
    Tick pipeline_latency{0};
    TransferScheduler scheduler=TransferScheduler::Fcfs;
    Tick serialization() const;
};
enum class EccMode { Ideal, FixedDelay, EnginePool };
enum class EccScope { CoreChannel, TsvGroup, HostChannel };
enum class EccBufferMode { Coupled, Dedicated, Unlimited };
enum class EccBufferRelease { FillComplete, FillStart };
struct EccBufferConfiguration {
    EccBufferMode mode=EccBufferMode::Coupled;
    EccScope scope=EccScope::HostChannel;
    std::uint32_t pages_per_pool=0;
    EccBufferRelease release=EccBufferRelease::FillComplete;
};
struct EccConfiguration {
    EccMode mode=EccMode::Ideal;
    EccScope scope=EccScope::HostChannel;
    std::uint32_t engines=1;
    Tick latency{0}, initiation_interval{0};
    TransferScheduler scheduler=TransferScheduler::Fcfs;
};
struct EccFaultConfiguration {
    std::string mode="none", script;
    std::uint64_t seed=1;
    std::uint32_t cecc_ppm=0, retry_ppm=0, uecc_ppm=0;
    std::string refresh_effect="persistent";
};
struct ReadRetryConfiguration {
    std::string mode="device_managed";
    std::uint32_t max_device_retries=3;
    Tick retry_setup{0};
    std::string page_protection="none";
    Tick protection_timeout{50000000}; // 50 us, only used with bounded_wait
};
struct SramConfiguration {
    std::string mode="ideal",scope="bank",scheduler="fcfs",miss_return="forward";
    std::uint32_t read_ports=1,write_ports=1,shared_ports=1;
    std::uint64_t read_bandwidth_bytes_per_second=0,write_bandwidth_bytes_per_second=0,
                  shared_bandwidth_bytes_per_second=0;
    std::uint32_t fill_quantum_bytes=4096,max_consecutive=64;
    bool enabled() const {return mode!="ideal";}
    Tick serialization(bool write) const;
    void validate() const;
};
struct BaseClockConfiguration {
    std::string mode="ideal",same_edge="arrival_first";
    Tick period{1000},phase{},timer_resolution{1};
    std::uint64_t phase_seed=0;
    bool align_acceptance=true,align_timer=true,align_nand_issue=true;
    bool enabled() const {return mode!="ideal";}
    ClockDomain domain(ChannelId) const;
    Tick timer_wait(Tick requested) const {
        return ClockDomain{timer_resolution,Tick{0}}.at_or_after(requested);
    }
};
struct ExecutionConfiguration {
    MediaTimingConfiguration media_timing;
    UcieExecutionConfiguration ucie;
    BufferConfiguration buffers;
    ReadDispatchConfiguration read_dispatch;
    std::string nand_scheduler="fcfs";
    std::string ucie_scheduler="fifo";
    SenseOrder sense_order=SenseOrder::ReadyRound;
    // The OCP HBF profile uses two cache pages per Bank. Other counts are
    // an EventLab research extension outside the spec-defined cache model.
    std::uint32_t bank_cache_pages_per_bank=2;
    CacheAllocation cache_allocation=CacheAllocation::EarlyEviction;
    // Raw capacity is reserved before sense. Zero retains the result at the Bank until handoff or fill.
    std::uint32_t raw_pages_per_bank=0;
    BankRelease bank_release=BankRelease::FillComplete;
    Tick read_transfer{0}; // additional fixed delay from NAND completion to data ready
    CoreDataLinkConfiguration core_data_link;
    Tick cache_fill_latency{0};
    AllocationTiming allocation_timing=AllocationTiming::Preset;
    HitClosure victim_hit_closure=HitClosure::Preset;
    CoreCommandLinkConfiguration core_command_link;
    CoreLinkConfiguration core_link;
    TsvConfiguration tsv;
    EccConfiguration ecc;
    EccBufferConfiguration ecc_buffer;
    EccFaultConfiguration ecc_fault;
    ReadRetryConfiguration read_retry;
    SramConfiguration sram;
    ProgramDataLinkConfiguration program_data_link;
    BaseClockConfiguration clock;
    MediaVariationConfiguration media_variation;
    bool shared_program_data() const {return program_data_link.mode==CoreLinkMode::SharedLink;}
    bool buffered_ecc() const {return ecc_buffer.mode!=EccBufferMode::Coupled;}
    bool grouped() const {return tsv.mode==TsvMode::Grouped;}
    bool grouped_commands() const {return grouped() && tsv.scope==TsvScope::CommandAndData;}
    bool track_commands() const {return shared_wire() || grouped_commands();}
    bool shared_wire() const { return core_link.organization==CoreOrganization::Shared; }
    CoreLinkMode link_mode() const {
        if(core_data_link.mode!=CoreLinkMode::Auto) return core_data_link.mode;
        return read_transfer.value ? CoreLinkMode::FixedDelay : CoreLinkMode::Ideal;
    }
    AllocationTiming timing() const {
        if(allocation_timing!=AllocationTiming::Preset) return allocation_timing;
        return cache_allocation==CacheAllocation::LateAllocation ? AllocationTiming::DataReady : AllocationTiming::SenseStart;
    }
    HitClosure closure() const {
        if(victim_hit_closure!=HitClosure::Preset) return victim_hit_closure;
        return cache_allocation==CacheAllocation::EarlyReservation ? HitClosure::SenseComplete : HitClosure::Allocation;
    }
    bool late_slot() const { return timing()==AllocationTiming::DataReady; }
    bool evict_at_issue() const { return !late_slot() && closure()==HitClosure::Allocation; }
    bool separate_read_stages() const {
        return sram.enabled() || ecc_fault.mode!="none" || ecc.mode!=EccMode::Ideal || !evict_at_issue() || read_transfer.value || raw_pages_per_bank ||
               link_mode()==CoreLinkMode::SharedLink || cache_fill_latency.value;
    }
    void validate(const StaticDeviceDescription&) const;
};
} // namespace hbf_eventlab
