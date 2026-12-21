#include "hbf_eventlab/statistics/collector.hpp"
#include <ostream>
#include <stdexcept>

namespace hbf_eventlab {
void StatisticsCollector::record(const StatBankOperationStarted& e) {
    const auto key=std::make_tuple(e.target.channel,e.target.die,e.target.bank);
    if(!e.ticket||bank_operations_.count(e.ticket)||active_banks_.count(key))
        throw std::logic_error("statistics: duplicate ticket or overlapping Bank operation");
    if(e.kind!=MediaOperationKind::Read&&e.kind!=MediaOperationKind::Program&&e.kind!=MediaOperationKind::Erase)
        throw std::logic_error("statistics: invalid media operation kind");
    bank_operations_.emplace(e.ticket,BankTiming{e.ticket,e.kind,e.target,e.at,{},e.sense_service_ps,e.sense_ordinal});
    active_banks_.emplace(key,e.ticket);note(e.at);
}
void StatisticsCollector::record(const StatBankOperationFinished& e) {
    auto& op=bank_operations_.at(e.ticket);
    if(op.completed_at||e.at<op.issued_at)throw std::logic_error("statistics: invalid Bank completion");
    const auto key=std::make_tuple(op.target.channel,op.target.die,op.target.bank);
    if(active_banks_.at(key)!=e.ticket)throw std::logic_error("statistics: stale Bank completion");
    op.completed_at=e.at;active_banks_.erase(key);note(e.at);
}
void StatisticsCollector::record(const StatProgramData& e) {
    if(!e.ticket || e.wait_ps>e.at.value || e.opposite_ps>e.wait_ps ||
       (e.stage==ProgramDataStage::Grant)!=(e.busy_ps!=0))
        throw std::logic_error("statistics: invalid program data event");
    program_data_.push_back(e);
    note(e.at);
}
void StatisticsCollector::record(const StatSramGrant& e) {
    if(!e.attempt || !e.busy_ps || !e.bytes || e.at<e.ready || !e.depth)
        throw std::logic_error("statistics: invalid SRAM grant");
    sram_grants_.push_back(e);
    note(e.at);
}
void StatisticsCollector::record(const StatTsvGrant& e) {
    if(!e.ticket || !e.eligible_channels || !e.wire_ps ||
       checked_add(checked_add(e.own_command_ps,e.own_data_ps),
                   checked_add(e.other_command_ps,e.other_data_ps))>e.at.value)
        throw std::logic_error("statistics: invalid TSV grant");
    tsv_grants_.push_back(e);
    note(e.at);
}
void StatisticsCollector::record(const StatCoreLinkGrant& e) {
    if(!e.ticket || !e.wire_ps || checked_add(e.wait_command_ps,e.wait_data_ps)>e.at.value)
        throw std::logic_error("statistics: invalid wire interval");
    core_link_grants_.push_back(e);
    note(e.at);
}
void StatisticsCollector::record(const StatCoreCommand& e) {
    if(!e.ticket || e.at<e.eligible) throw std::logic_error("statistics: invalid core command");
    core_commands_.push_back(e);
    note(e.at);
}
void StatisticsCollector::record(const StatReadStage& e) {
    const auto& op=bank_operations_.at(e.ticket);
    if(op.kind!=MediaOperationKind::Read || op.target.channel!=e.channel || e.at<op.issued_at)
        throw std::logic_error("statistics: invalid read stage");
    read_stages_.push_back(e);
    note(e.at);
}
void StatisticsCollector::write_bank_json(std::ostream& out,Tick at) const {
    out<<",\"bank_operations\":[";bool comma=false;
    for(const auto& entry:bank_operations_) {
        if(comma)out<<',';comma=true;const auto& op=entry.second;const auto& a=op.target;
        const char* kind=op.kind==MediaOperationKind::Read?"sense":op.kind==MediaOperationKind::Program?"program":"erase";
        out<<"{\"ticket\":"<<op.ticket<<",\"kind\":\""<<kind<<"\",\"channel\":"<<a.channel<<",\"die\":"<<a.die
           <<",\"bank\":"<<a.bank<<",\"block\":"<<a.block<<",\"page\":"<<a.page<<",\"issued_at\":"<<op.issued_at.value
           <<",\"completed_at\":";
        if(op.completed_at)out<<op.completed_at->value;else out<<"null";
        if(op.sense_service_ps)
            out<<",\"sense_service_ps\":"<<op.sense_service_ps<<",\"sense_ordinal\":"<<op.sense_ordinal;
        out<<",\"observed_busy_ticks\":"<<(op.completed_at?op.completed_at->value:at.value)-op.issued_at.value<<'}';
    }
    out<<']';
    if(!program_data_.empty()) {
        out<<",\"program_data_events\":[";
        comma=false;
        for(const auto& e:program_data_) {
            if(comma)out<<',';
            comma=true;
            const auto& a=e.target;
            out<<"{\"at\":"<<e.at.value<<",\"stage\":\""<<program_data_name(e.stage)
               <<"\",\"ticket\":"<<e.ticket<<",\"channel\":"<<a.channel<<",\"core_channel\":"<<e.core_channel
               <<",\"die\":"<<a.die<<",\"bank\":"<<a.bank<<",\"block\":"<<a.block<<",\"page\":"<<a.page
               <<",\"wait_ps\":"<<e.wait_ps<<",\"busy_ps\":"<<e.busy_ps<<",\"opposite_ps\":"<<e.opposite_ps<<'}';
        }
        out<<']';
    }
    if(!sram_grants_.empty()) {
        out<<",\"sram_grants\":[";
        comma=false;
        for(const auto& e:sram_grants_) {
            if(comma)out<<',';
            comma=true;
            out<<"{\"at\":"<<e.at.value;
            out<<",\"ready\":"<<e.ready.value;
            out<<",\"attempt\":"<<e.attempt;
            out<<",\"ticket\":"<<e.ticket;
            out<<",\"channel\":"<<e.target.channel;
            out<<",\"die\":"<<e.target.die;
            out<<",\"bank\":"<<e.target.bank;
            out<<",\"block\":"<<e.target.block;
            out<<",\"page\":"<<e.target.page;
            out<<",\"pool\":"<<e.pool;
            out<<",\"port\":"<<e.port;
            out<<",\"bytes\":"<<e.bytes;
            out<<",\"offset\":"<<e.offset;
            out<<",\"busy_ps\":"<<e.busy_ps;
            out<<",\"depth\":"<<e.depth;
            out<<",\"write\":"<<(e.write?"true":"false");
            out<<",\"readback\":"<<(e.readback?"true":"false");
            out<<",\"contested\":"<<(e.contested?"true":"false");
            out<<",\"forced\":"<<(e.forced?"true":"false");
            out<<'}';
        }
        out<<']';
    }
    if(!core_commands_.empty()) {
        out<<",\"core_commands\":[";
        comma=false;
        for(const auto& e:core_commands_) {
            if(comma) out<<',';
            comma=true;
            const auto& a=e.target;
            const char* kind=e.kind==MediaOperationKind::Read?"sense":e.kind==MediaOperationKind::Program?"program":"erase";
            out<<"{\"ticket\":"<<e.ticket<<",\"kind\":\""<<kind<<"\",\"stage\":\""<<command_stage_name(e.stage)
               <<"\",\"at\":"<<e.at.value<<",\"eligible\":"<<e.eligible.value<<",\"channel\":"<<a.channel
               <<",\"core_channel\":"<<e.core_channel<<",\"die\":"<<a.die<<",\"bank\":"<<a.bank
               <<",\"block\":"<<a.block<<",\"page\":"<<a.page<<'}';
        }
        out<<']';
    }
    if(!tsv_grants_.empty()) {
        out<<",\"tsv_grants\":[";
        comma=false;
        for(const auto& e:tsv_grants_) {
            if(comma) out<<',';
            comma=true;
            out<<"{\"ticket\":"<<e.ticket<<",\"at\":"<<e.at.value<<",\"channel\":"<<e.channel
               <<",\"core_channel\":"<<e.core_channel<<",\"tsv_group\":"<<e.tsv_group
               <<",\"selected_class\":\""<<(e.command?"command":"data")
               <<"\",\"shared\":"<<(e.shared?"true":"false")
               <<",\"scheduler\":\""<<(e.round_robin?"round_robin":"fcfs")
               <<"\",\"eligible_channels\":"<<e.eligible_channels<<",\"wire_ps\":"<<e.wire_ps
               <<",\"own_command_ps\":"<<e.own_command_ps<<",\"own_data_ps\":"<<e.own_data_ps
               <<",\"other_command_ps\":"<<e.other_command_ps<<",\"other_data_ps\":"<<e.other_data_ps<<'}';
        }
        out<<']';
    }
    if(!core_link_grants_.empty()) {
        out<<",\"core_link_grants\":[";
        comma=false;
        for(const auto& e:core_link_grants_) {
            if(comma) out<<',';
            comma=true;
            out<<"{\"ticket\":"<<e.ticket<<",\"at\":"<<e.at.value<<",\"channel\":"<<e.channel
               <<",\"core_channel\":"<<e.core_channel<<",\"selected_class\":\""<<e.selected_class
               <<"\",\"previous_class\":\""<<e.previous_class<<"\",\"arbitration_policy\":\""<<e.arbitration_policy
               <<"\",\"command_candidates\":"<<e.command_candidates<<",\"data_candidates\":"<<e.data_candidates
               <<",\"wire_ps\":"<<e.wire_ps<<",\"wait_command_ps\":"<<e.wait_command_ps
               <<",\"wait_data_ps\":"<<e.wait_data_ps<<'}';
        }
        out<<']';
    }
    if(read_stages_.empty()) return;
    out<<",\"read_stages\":[";
    comma=false;
    for(const auto& e:read_stages_) {
        if(comma) out<<',';
        comma=true;
        out<<"{\"ticket\":"<<e.ticket<<",\"at\":"<<e.at.value<<",\"channel\":"<<e.channel
           <<",\"core_channel\":"<<e.core_channel<<",\"stage\":\""<<read_stage_name(e.stage)
           <<"\",\"candidates\":"<<e.candidates;
        if(e.protection) out<<",\"attempt\":"<<e.protection->attempt.value
            <<",\"expected_stage\":"<<unsigned(e.protection->expected_stage)
            <<",\"elapsed_ps\":"<<e.protection->elapsed_ps;
        if(e.decode) out<<",\"attempt\":"<<e.decode->attempt.value<<",\"internal_retries\":"<<e.decode->internal_retries
                        <<",\"retry_stage\":"<<unsigned(e.decode->stage)<<",\"decode_status\":"<<unsigned(e.decode->status)
                        <<",\"additional_info\":"<<unsigned(e.decode->info);
        if(e.buffer) out<<",\"buffer_pool\":"<<e.buffer->pool<<",\"buffer_capacity\":"<<e.buffer->capacity
                        <<",\"buffer_reserved\":"<<e.buffer->reserved<<",\"buffer_occupied\":"<<e.buffer->occupied
                        <<",\"buffer_wait_ps\":"<<e.buffer->wait_ps;
        if(e.ecc) out<<",\"ecc_pool\":"<<e.ecc->pool<<",\"engine\":"<<e.ecc->engine
                     <<",\"wait_ps\":"<<e.ecc->wait_ps<<",\"latency_ps\":"<<e.ecc->latency_ps
                     <<",\"initiation_interval_ps\":"<<e.ecc->initiation_interval_ps;
        out<<'}';
    }
    out<<']';
}
} // namespace hbf_eventlab
