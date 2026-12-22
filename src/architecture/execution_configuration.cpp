#include "hbf_eventlab/architecture/execution_configuration.hpp"
#include <algorithm>
namespace hbf_eventlab {
void CoreCommandLinkConfiguration::validate() const {
    if(mode!=CoreLinkMode::Ideal && mode!=CoreLinkMode::SharedLink && mode!=CoreLinkMode::FixedDelay)
        throw std::invalid_argument("execution.core_command_link.mode: expected ideal, fixed_delay or shared_link");
    if(mode!=CoreLinkMode::FixedDelay && (sense_latency.value || program_latency.value || erase_latency.value))
        throw std::invalid_argument("execution.core_command_link: per-command latency requires fixed_delay");
    if(mode!=CoreLinkMode::SharedLink && (sense_occupancy.value || program_occupancy.value ||
                                        erase_occupancy.value || pipeline_latency.value))
        throw std::invalid_argument("execution.core_command_link: occupancy and pipeline latency require shared_link");
    if(mode==CoreLinkMode::SharedLink && !(sense_occupancy.value || program_occupancy.value || erase_occupancy.value))
        throw std::invalid_argument("execution.core_command_link: shared_link requires at least one positive occupancy");
}
Tick CoreDataLinkConfiguration::serialization() const {
    if(!bandwidth_bytes_per_second)
        throw std::invalid_argument("execution.core_data_link.bandwidth_bytes_per_second: shared_link needs a positive rate");
    const auto n=checked_mul(dlu_bytes,1000000000000ULL);
    return Tick{n/bandwidth_bytes_per_second + (n%bandwidth_bytes_per_second!=0)};
}
Tick SramConfiguration::serialization(bool write) const {
    const auto rate=mode=="shared" ? shared_bandwidth_bytes_per_second :
        write ? write_bandwidth_bytes_per_second : read_bandwidth_bytes_per_second;
    if(!rate)throw std::invalid_argument("execution.sram: active ports require positive bandwidth");
    const auto n=checked_mul(write?fill_quantum_bytes:host_unit_bytes,1000000000000ULL);
    return Tick{n/rate+(n%rate!=0)};
}
void SramConfiguration::validate() const {
    if(mode!="ideal" && mode!="separate" && mode!="shared")
        throw std::invalid_argument("execution.sram.mode: expected ideal, separate or shared");
    if(scope!="bank" && scope!="die" && scope!="core_channel" && scope!="host_channel")
        throw std::invalid_argument("execution.sram.scope: unsupported scope");
    if(scheduler!="fcfs" && scheduler!="read_first" && scheduler!="fill_first" && scheduler!="round_robin")
        throw std::invalid_argument("execution.sram.scheduler: unsupported policy");
    if(miss_return!="forward" && miss_return!="readback")
        throw std::invalid_argument("execution.sram.miss_return: expected forward or readback");
    if(!read_ports || !write_ports || !shared_ports || !max_consecutive)
        throw std::invalid_argument("execution.sram: ports and max_consecutive must be positive");
    if(fill_quantum_bytes<host_unit_bytes || dlu_bytes%fill_quantum_bytes)
        throw std::invalid_argument("execution.sram.fill_quantum_bytes must divide 4096 and be at least 64");
    if(mode!="shared" && (shared_bandwidth_bytes_per_second || shared_ports!=1 || scheduler!="fcfs" || max_consecutive!=64))
        throw std::invalid_argument("execution.sram: shared options require shared mode");
    if(mode!="separate" && (read_bandwidth_bytes_per_second || write_bandwidth_bytes_per_second ||
                           read_ports!=1 || write_ports!=1))
        throw std::invalid_argument("execution.sram: independent ports require separate mode");
    if(!enabled() && (miss_return!="forward" || fill_quantum_bytes!=4096 || scope!="bank"))
        throw std::invalid_argument("execution.sram: nondefault settings require finite ports");
    if(enabled()) {serialization(true);serialization(false);}
}
ClockDomain BaseClockConfiguration::domain(ChannelId ch) const {
    if(!enabled()) return {};
    if(mode=="synchronous") return {period,phase};
    if(!period.value) throw std::invalid_argument("zero clock period");
    // SplitMix64 finalizer. No global RNG or dependence on callback order.
    std::uint64_t x=phase_seed+0x9e3779b97f4a7c15ULL*(std::uint64_t(ch)+1);
    x=(x^(x>>30))*0xbf58476d1ce4e5b9ULL;
    x=(x^(x>>27))*0x94d049bb133111ebULL;
    return {period,Tick{(x^(x>>31))%period.value}};
}
void ExecutionConfiguration::validate(const StaticDeviceDescription& d) const {
    if(clock.mode!="ideal" && clock.mode!="synchronous" && clock.mode!="independent_phase")
        throw std::invalid_argument("execution.clock.mode: expected ideal, synchronous or independent_phase");
    if(!clock.period.value || clock.phase.value>=clock.period.value ||
       (clock.mode=="independent_phase" && clock.phase.value))
        throw std::invalid_argument("execution.clock: invalid period or phase");
    if(clock.same_edge!="arrival_first" && clock.same_edge!="timer_first")
        throw std::invalid_argument("execution.clock.same_edge: expected arrival_first or timer_first");
    if(!clock.timer_resolution.value) throw std::invalid_argument("execution.clock.timer_resolution_ps must be positive");
    (void)clock.timer_wait(read_dispatch.wait);
    core_command_link.validate();
    const auto pm=program_data_link.mode;
    if(pm!=CoreLinkMode::Ideal && pm!=CoreLinkMode::FixedDelay && !shared_program_data())
        throw std::invalid_argument("execution.program_data_link.mode: expected ideal, fixed_delay or shared_link");
    if(pm!=CoreLinkMode::FixedDelay && program_data_link.transfer.value)
        throw std::invalid_argument("execution.program_data_link.transfer_ps requires fixed_delay");
    if(shared_program_data() && link_mode()!=CoreLinkMode::SharedLink)
        throw std::invalid_argument("execution.program_data_link: shared_link requires execution.core_data_link shared_link");
    sram.validate();
    if(read_retry.page_protection!="none" &&
       (read_retry.page_protection!="bounded_wait" || read_retry.mode!="host_managed" ||
        sense_order!=SenseOrder::ReadyRound || !read_retry.protection_timeout.value))
        throw std::invalid_argument("execution.read_retry.page_protection: bounded_wait requires host_managed, ready_round and positive protection_timeout_ps");
    const auto& f=ecc_fault;
    if(f.refresh_effect!="persistent" && !(f.refresh_effect=="until_refresh" && f.mode=="scripted"))
        throw std::invalid_argument("execution.ecc_fault.refresh_effect: until_refresh requires scripted faults");
    const auto total=std::uint64_t(f.cecc_ppm)+f.retry_ppm+f.uecc_ppm;
    if((f.mode!="none" && f.mode!="scripted" && f.mode!="stable_random") ||
       (f.mode=="scripted")!=!f.script.empty() || total>1000000 ||
       (f.mode!="stable_random" && (total || f.seed!=1)))
        throw std::invalid_argument("execution.ecc_fault: invalid mode, script or probabilities");
    if(read_retry.mode!="device_managed" && read_retry.mode!="host_managed")
        throw std::invalid_argument("execution.read_retry.mode: expected device_managed or host_managed");
    if(ecc.mode<EccMode::Ideal || ecc.mode>EccMode::EnginePool ||
       ecc.scope<EccScope::CoreChannel || ecc.scope>EccScope::HostChannel ||
       ecc.scheduler<TransferScheduler::Fcfs || ecc.scheduler>TransferScheduler::RoundRobin)
        throw std::invalid_argument("execution.ecc: invalid mode, scope or scheduler");
    if((ecc.mode==EccMode::Ideal)!=(ecc.latency.value==0))
        throw std::invalid_argument("execution.ecc.latency_ps must be zero for ideal and positive otherwise");
    if(ecc.mode==EccMode::EnginePool) {
        if(!ecc.engines || !ecc.initiation_interval.value || ecc.initiation_interval.value>ecc.latency.value)
            throw std::invalid_argument("execution.ecc: require engines > 0 and 0 < initiation_interval_ps <= latency_ps");
        if(ecc.scope==EccScope::TsvGroup && !grouped())
            throw std::invalid_argument("execution.ecc.scope=tsv_group requires grouped TSV");
    } else if(ecc.engines!=1 || ecc.initiation_interval.value || ecc.scope!=EccScope::HostChannel ||
              ecc.scheduler!=TransferScheduler::Fcfs)
        throw std::invalid_argument("execution.ecc: pool options require engine_pool");
    const auto& buffer=ecc_buffer;
    if(buffer.mode<EccBufferMode::Coupled || buffer.mode>EccBufferMode::Unlimited ||
       buffer.scope<EccScope::CoreChannel || buffer.scope>EccScope::HostChannel ||
       buffer.release<EccBufferRelease::FillComplete || buffer.release>EccBufferRelease::FillStart)
        throw std::invalid_argument("execution.ecc_buffer: unsupported option");
    if((buffer.mode==EccBufferMode::Dedicated)!=(buffer.pages_per_pool>0))
        throw std::invalid_argument("execution.ecc_buffer.pages_per_pool must be positive only for dedicated");
    if(buffered_ecc()) {
        if(ecc.mode==EccMode::Ideal || link_mode()!=CoreLinkMode::SharedLink)
            throw std::invalid_argument("execution.ecc_buffer requires timed ECC and shared_link data");
        if(buffer.scope==EccScope::TsvGroup && !grouped())
            throw std::invalid_argument("execution.ecc_buffer.scope=tsv_group requires grouped TSV");
    } else if(buffer.scope!=EccScope::HostChannel || buffer.release!=EccBufferRelease::FillComplete ||
              bank_release==BankRelease::EccBufferHandoff)
        throw std::invalid_argument("execution.ecc_buffer: coupled has no independent storage or handoff");
    if(tsv.mode<TsvMode::Embedded || tsv.mode>TsvMode::Grouped ||
       tsv.scope<TsvScope::DataOnly || tsv.scope>TsvScope::CommandAndData ||
       tsv.scheduler<TransferScheduler::Fcfs || tsv.scheduler>TransferScheduler::RoundRobin)
        throw std::invalid_argument("execution.tsv: invalid mode, scope or scheduler");
    if(grouped() && link_mode()!=CoreLinkMode::SharedLink)
        throw std::invalid_argument("execution.tsv: grouped requires shared_link data");
    if(grouped_commands() && core_command_link.mode!=CoreLinkMode::SharedLink)
        throw std::invalid_argument("execution.tsv: command_and_data requires shared_link commands");
    if(grouped() && shared_wire() && !grouped_commands())
        throw std::invalid_argument("execution.tsv: shared wires require scope=command_and_data");
    if((!shared_wire() && core_link.organization!=CoreOrganization::Separate) ||
       core_link.arbitration<CoreArbitration::CommandFirst || core_link.arbitration>CoreArbitration::RoundRobin)
        throw std::invalid_argument("execution.core_link: invalid organization or arbitration");
    if(shared_wire() && (core_command_link.mode!=CoreLinkMode::SharedLink || link_mode()!=CoreLinkMode::SharedLink))
        throw std::invalid_argument("execution.core_link: shared requires both command and data modes shared_link");
    if(!bank_cache_pages_per_bank)
        throw std::invalid_argument("execution.bank_cache.pages_per_bank: must be positive");
    if(cache_allocation!=CacheAllocation::EarlyEviction && cache_allocation!=CacheAllocation::EarlyReservation &&
       cache_allocation!=CacheAllocation::LateAllocation)
        throw std::invalid_argument("execution.bank_cache.allocation: unsupported allocation");
    if(bank_release!=BankRelease::FillComplete && bank_release!=BankRelease::RawBufferHandoff &&
       bank_release!=BankRelease::EccBufferHandoff)
        throw std::invalid_argument("execution.read_pipeline.bank_release: unsupported release point");
    if(allocation_timing>AllocationTiming::DataReady || allocation_timing<AllocationTiming::Preset ||
       victim_hit_closure>HitClosure::FillStart || victim_hit_closure<HitClosure::Preset ||
       core_data_link.mode>CoreLinkMode::SharedLink || core_data_link.mode<CoreLinkMode::Auto ||
       core_data_link.scheduler>TransferScheduler::RoundRobin || core_data_link.scheduler<TransferScheduler::Fcfs)
        throw std::invalid_argument("invalid cache or core data link policy");
    if(late_slot() && closure()!=HitClosure::Allocation && closure()!=HitClosure::FillStart)
        throw std::invalid_argument("execution.bank_cache.victim_hit_closure: late selection requires allocation or fill_start");
    if(link_mode()!=CoreLinkMode::SharedLink && (core_data_link.pipeline_latency.value ||
       core_data_link.bandwidth_bytes_per_second || core_data_link.scheduler!=TransferScheduler::Fcfs))
        throw std::invalid_argument("execution.core_data_link: rate, pipeline latency and arbitration require shared_link");
    if(link_mode()!=CoreLinkMode::FixedDelay && read_transfer.value)
        throw std::invalid_argument("execution.read_pipeline.transfer_ps requires fixed_delay or auto");
    if(!raw_pages_per_bank && late_slot())
        throw std::invalid_argument("execution.bank_cache.allocation: late_allocation requires positive execution.raw_buffer.pages_per_bank");
    if(!raw_pages_per_bank && bank_release==BankRelease::RawBufferHandoff)
        throw std::invalid_argument("execution.read_pipeline.bank_release: raw_buffer_handoff requires positive execution.raw_buffer.pages_per_bank");
    const auto& v=media_variation;
    if(v.sense_model!="fixed" && v.sense_model!="uniform")
        throw std::invalid_argument("execution.media_variation.sense_model: expected fixed or uniform");
    if(v.sense_scope!="per_page" && v.sense_scope!="per_operation")
        throw std::invalid_argument("execution.media_variation.sense_scope: expected per_page or per_operation");
    if(v.sense_half_range.value && (v.sense_model=="fixed" || v.sense_half_range.value>=media_timing.sense.value))
        throw std::invalid_argument("execution.media_variation.sense_half_range_ps: requires uniform and a positive lower bound");
    try {
        auto duration=link_mode()==CoreLinkMode::SharedLink ? core_data_link.serialization().value : read_transfer.value;
        duration=checked_add(duration,core_data_link.pipeline_latency.value);
        const auto write_duration=shared_program_data()?duration:program_data_link.transfer.value;
        duration=checked_add(duration,ecc.latency.value);
        duration=checked_add(duration,cache_fill_latency.value);
        if(sram.enabled()) {
            const auto read=checked_add(sram.serialization(false).value,media_timing.cache_access.value);
            duration=checked_add(duration,checked_mul(dlu_bytes/sram.fill_quantum_bytes,sram.serialization(true).value));
            if(sram.miss_return=="readback")duration=checked_add(duration,read);
        }
        const auto& c=core_command_link;
        const auto service=[&](Tick latency,Tick occupancy,Tick media) {
            return checked_add(checked_add(latency.value,occupancy.value),checked_add(c.pipeline_latency.value,media.value));
        };
        (void)checked_add(service(c.sense_latency,c.sense_occupancy,
                                  Tick{checked_add(media_timing.sense.value,v.sense_half_range.value)}),duration);
        (void)checked_add(service(c.program_latency,c.program_occupancy,media_timing.program),write_duration);
        (void)service(c.erase_latency,c.erase_occupancy,media_timing.erase);
    } catch(const std::overflow_error&) {
        throw std::invalid_argument("execution.read_pipeline/core_command_link: service duration overflow");
    }
    if(sense_order!=SenseOrder::Accepted && sense_order!=SenseOrder::ReadyRound)
        throw std::invalid_argument("execution.nand_scheduler.sense_order: unsupported ordering");
    const auto& speed=ucie_speed_profile(ucie.speed_grade);
    if(d.geometry().host_channels>speed.max_modules)
        throw std::invalid_argument("device.geometry.host_channels: exceeds selected UCIe speed grade module limit");
    if(d.geometry().dies_per_channel>speed.max_stack_height)
        throw std::invalid_argument("device.geometry.dies_per_channel: exceeds selected UCIe speed grade stack limit");
    if(d.capabilities().read_burst)
        throw std::invalid_argument("device.capabilities.read_burst: current DeviceDriver supports only 64B reads");
    if(!media_timing.sense.value) throw std::invalid_argument("execution.media_timing.sense_ps: must be positive");
    if(!media_timing.program.value) throw std::invalid_argument("execution.media_timing.program_ps: must be positive");
    if(!media_timing.erase.value) throw std::invalid_argument("execution.media_timing.erase_ps: must be positive");
    if(!media_timing.cache_access.value) throw std::invalid_argument("execution.media_timing.cache_access_ps: must be positive");
    if(ucie.accounting!="legacy_additive" && ucie.accounting!="effective_payload")
        throw std::invalid_argument("execution.ucie.accounting: expected legacy_additive or effective_payload");
    if(!ucie.overhead.request_control_bytes) throw std::invalid_argument("execution.ucie.request_control_bytes: must be positive");
    if(!ucie.overhead.response_control_bytes) throw std::invalid_argument("execution.ucie.response_control_bytes: must be positive");
    if(!buffers.ingress.entries) throw std::invalid_argument("execution.buffers.ingress_entries: must be positive");
    if(!buffers.egress.entries) throw std::invalid_argument("execution.buffers.egress_entries: must be positive");
    if(buffers.egress.payload_bytes<host_unit_bytes)
        throw std::invalid_argument("execution.buffers.egress_payload_bytes: must fit one 64B read result");
    if(buffers.ingress.payload_bytes<(d.capabilities().write_burst?dlu_bytes:host_unit_bytes))
        throw std::invalid_argument("execution.buffers.ingress_payload_bytes: must fit largest advertised write transaction");
    try {
        const auto largest_write=d.capabilities().write_burst?dlu_bytes:host_unit_bytes;
        const auto request=ucie.serialization(std::max(ucie.service_bytes(false,0),ucie.service_bytes(false,largest_write)));
        const auto response=ucie.serialization(std::max(ucie.service_bytes(true,0),ucie.service_bytes(true,host_unit_bytes)));
        (void)checked_add(request.value,ucie.overhead.request_fixed_latency.value);
        (void)checked_add(response.value,ucie.overhead.response_fixed_latency.value);
    } catch(const std::overflow_error&) {
        throw std::invalid_argument("execution.ucie: service bytes or transfer duration overflow");
    }
}
Tick UcieExecutionConfiguration::serialization(std::uint64_t bytes) const {
    const auto bandwidth=effective_gbytes_per_second();
    const auto ps=checked_mul(bytes,1000);
    return Tick{ps/bandwidth+(ps%bandwidth!=0)};
}
}
