#include "hbf_eventlab/statistics/event_stream.hpp"
#include <algorithm>
#include <iomanip>
#include <locale>
#include <sstream>

namespace hbf_eventlab {
namespace {
std::string quoted(const std::string& text) {
    std::ostringstream out;out.imbue(std::locale::classic());out<<'"';
    for(unsigned char c:text) {
        if(c=='"'||c=='\\')out<<'\\'<<c;
        else if(c<32)out<<"\\u00"<<std::hex<<std::setw(2)<<std::setfill('0')<<unsigned(c)<<std::dec;
        else out<<c;
    }
    out<<'"';return out.str();
}
// Every event is serialized by value. References across lines use stable IDs;
// a flush is never an artificial completion or a new DLU generation.
struct Record {
    std::ostringstream out;
    explicit Record(std::uint64_t seq) {out.imbue(std::locale::classic());out<<"{\"schema_version\":1,\"sequence\":"<<seq;}
    void type(const char* s){out<<",\"type\":"<<quoted(s);}
    void field(const char* key,std::uint64_t value){out<<','<<quoted(key)<<':'<<value;}
    void flag(const char* key,bool value){out<<','<<quoted(key)<<':'<<(value?"true":"false");}
    void text(const char* key,const std::string& value){out<<','<<quoted(key)<<':'<<quoted(value);}
    void at(Tick value){field("at",value.value);}
    template<class T>void optional_id(const char* key,std::optional<T> value){out<<','<<quoted(key)<<':';if(value)out<<value->value;else out<<"null";}
    template<class T>void optional_number(const char* key,std::optional<T> value){out<<','<<quoted(key)<<':';if(value)out<<static_cast<std::uint64_t>(*value);else out<<"null";}
    template<class T>void ids(const char* key,const std::vector<T>& values){out<<','<<quoted(key)<<":[";bool comma=false;for(auto v:values){if(comma)out<<',';comma=true;out<<v.value;}out<<']';}
    void write(const StatSramGrant& e) {
        type("SramGrant");
        field("at",e.at.value);
        field("ready",e.ready.value);
        field("attempt",e.attempt);
        field("ticket",e.ticket);
        field("channel",e.target.channel);
        field("die",e.target.die);
        field("bank",e.target.bank);
        field("block",e.target.block);
        field("page",e.target.page);
        field("pool",e.pool);
        field("port",e.port);
        field("bytes",e.bytes);
        field("offset",e.offset);
        field("busy_ps",e.busy_ps);
        field("depth",e.depth);
        flag("write",e.write);
        flag("readback",e.readback);
        flag("contested",e.contested);
        flag("forced",e.forced);
    }
    void write(const StatRefresh& e) {
        type("Refresh");at(e.at);field("task",e.task);text("action",e.action);
        field("channel",e.block.channel);field("die",e.block.die);field("bank",e.block.bank);
        field("block",e.block.block);field("page",e.page);field("content",e.content);
        field("status",unsigned(e.status));field("reason",e.reason);field("bytes",e.bytes);optional_id("attempt",e.attempt);
    }
    void write(const StatGlobalDefined& e){type("GlobalDefined");field("id",e.id.value);field("op",unsigned(e.op));field("bytes",e.bytes);field("release",e.release.value);}
    void write(const StatInputRegistered& e){type("InputRegistered");field("id",e.id.value);field("offered",e.offered.value);field("registered",e.registered.value);}
    void write(const StatWorkDefined& e){type("WorkDefined");field("id",e.id.value);field("parent",e.parent.value);field("channel",e.address.channel);field("local_byte",e.address.local.value);optional_number("content",e.content);}
    void write(const StatGlobalReleased& e){type("GlobalReleased");field("id",e.id.value);at(e.at);}
    void write(const StatWorkFinished& e){type("WorkFinished");field("id",e.id.value);at(e.at);flag("success",e.success);text("reason",e.reason);}
    void write(const StatGlobalFinished& e){type("GlobalFinished");field("id",e.id.value);at(e.at);flag("success",e.success);text("reason",e.reason);}
    void write(const StatAttemptStarted& e){
        type("AttemptStarted");field("id",e.id.value);at(e.at);const auto& c=e.command;
        field("command",c.id.value);field("op",unsigned(c.op));field("channel",c.address.channel);field("local_byte",c.address.local.value);
        field("bytes",c.size_bytes);field("axi_id",c.axi_id);field("read_hint",unsigned(c.read_hint));optional_number("read_group",c.read_group);
        if(c.retry_stage) field("retry_stage",c.retry_stage);
    }
    void write(const StatAttemptLinked& e){type("AttemptLinked");field("id",e.id.value);field("unit",e.unit.value);field("queued_at",e.queued_at.value);field("unit_attempt",e.unit_attempt);flag("replay",e.replay);field("replay_pass",e.replay_pass);optional_number("content",e.content);ids("work",e.work);}
    void write(const StatAttemptAdvanced& e){type("AttemptAdvanced");field("id",e.id.value);field("stage",unsigned(e.stage));at(e.at);}
    void write(const StatAttemptDelivered& e){type("AttemptDelivered");field("id",e.id.value);at(e.at);field("op",unsigned(e.op));field("status",e.status);if(e.op==Op::Read && e.additional_info)field("additional_info",e.additional_info);}
    void write(const StatAttemptAssessed& e){type("AttemptAssessed");field("id",e.id.value);at(e.at);flag("success",e.success);}
    void write(const StatPendingInitialized& e){type("PendingInitialized");field("channel",e.channel);field("limit",e.limit);at(e.at);}
    void write(const StatDluObserved& e){
        type("DluObserved");at(e.at);const auto& d=e.observation;
        field("change",unsigned(d.change));field("channel",d.key.channel);field("dlu",d.key.dlu.value);field("generation",d.generation.value);
        field("phase",unsigned(d.phase));field("received_fragments",d.received_fragments);field("first_arrival",d.first_arrival.value);field("deadline",d.deadline.value);
        optional_id("command",d.command);optional_number("status",d.status);field("additional_info",d.additional_info);
    }
    void write(const StatBankOperationStarted& e){
        type("BankOperationStarted");at(e.at);
        if(e.sense_service_ps) {
            field("sense_service_ps",e.sense_service_ps);
            field("sense_ordinal",e.sense_ordinal);
        }
        field("ticket",e.ticket);field("kind",unsigned(e.kind));const auto& a=e.target;
        field("channel",a.channel);field("die",a.die);field("bank",a.bank);field("block",a.block);field("page",a.page);field("byte_offset",a.byte_offset);
    }
    void write(const StatTsvGrant& e) {
        type("TSVGrant");at(e.at);field("ticket",e.ticket);field("channel",e.channel);
        field("core_channel",e.core_channel);field("tsv_group",e.tsv_group);
        text("selected_class",e.command?"command":"data");flag("shared",e.shared);
        text("scheduler",e.round_robin?"round_robin":"fcfs");
        field("eligible_channels",e.eligible_channels);field("wire_ps",e.wire_ps);
        field("own_command_ps",e.own_command_ps);field("own_data_ps",e.own_data_ps);
        field("other_command_ps",e.other_command_ps);field("other_data_ps",e.other_data_ps);
    }
    void write(const StatCoreLinkGrant& e) {
        type("CoreLinkGrant");at(e.at);field("ticket",e.ticket);field("channel",e.channel);
        field("core_channel",e.core_channel);text("selected_class",e.selected_class);
        text("previous_class",e.previous_class);text("arbitration_policy",e.arbitration_policy);
        field("command_candidates",e.command_candidates);field("data_candidates",e.data_candidates);
        field("wire_ps",e.wire_ps);field("wait_command_ps",e.wait_command_ps);field("wait_data_ps",e.wait_data_ps);
    }
    void write(const StatClockBoundary& e) {
        type("ClockBoundary");at(e.stage==ClockStage::Timer?e.edge:e.at);
        text("stage",e.stage==ClockStage::Timer?"timer":e.stage==ClockStage::Nand?"nand":"acceptance");
        field("channel",e.channel);field("ready",e.at.value);field("edge",e.edge.value);
        field("phase_ps",e.phase.value);field("count",e.count);field("wait_ps",e.edge.value-e.at.value);
    }
    void write(const StatProgramData& e) {
        type("ProgramData");at(e.at);field("ticket",e.ticket);text("stage",program_data_name(e.stage));
        field("core_channel",e.core_channel);field("wait_ps",e.wait_ps);
        field("busy_ps",e.busy_ps);field("opposite_ps",e.opposite_ps);
        const auto& a=e.target;
        field("channel",a.channel);field("die",a.die);field("bank",a.bank);field("block",a.block);field("page",a.page);
    }
    void write(const StatCoreCommand& e) {
        type("CoreCommand");at(e.at);field("ticket",e.ticket);field("kind",unsigned(e.kind));
        field("eligible",e.eligible.value);field("core_channel",e.core_channel);text("stage",command_stage_name(e.stage));
        const auto& a=e.target;
        field("channel",a.channel);field("die",a.die);field("bank",a.bank);field("block",a.block);field("page",a.page);
    }
    void write(const StatReadStage& e) {
        type("ReadStage");at(e.at);field("ticket",e.ticket);field("channel",e.channel);
        field("core_channel",e.core_channel);text("stage",read_stage_name(e.stage));field("candidates",e.candidates);
        if(e.protection) {
            field("attempt",e.protection->attempt.value);
            field("expected_stage",e.protection->expected_stage);
            field("elapsed_ps",e.protection->elapsed_ps);
        }
        if(e.decode) {
            field("attempt",e.decode->attempt.value);field("internal_retries",e.decode->internal_retries);
            field("retry_stage",e.decode->stage);field("decode_status",e.decode->status);
            field("additional_info",e.decode->info);
        }
        if(e.buffer) {
            field("buffer_pool",e.buffer->pool);field("buffer_capacity",e.buffer->capacity);
            field("buffer_reserved",e.buffer->reserved);field("buffer_occupied",e.buffer->occupied);
            field("buffer_wait_ps",e.buffer->wait_ps);
        }
        if(e.ecc) {
            field("ecc_pool",e.ecc->pool);field("engine",e.ecc->engine);field("wait_ps",e.ecc->wait_ps);
            field("latency_ps",e.ecc->latency_ps);field("initiation_interval_ps",e.ecc->initiation_interval_ps);
        }
    }
    void write(const StatBankOperationFinished& e){type("BankOperationFinished");at(e.at);field("ticket",e.ticket);}
    void write(const StatReadWindowEntered& e){type("ReadWindowEntered");at(e.at);field("id",e.id.value);
        if(e.nominal_due) {
            field("nominal_due",e.nominal_due->value);field("sample_edge",e.sample_edge.value().value);
            flag("previous_timer",e.previous_timer);
        }
    }
    void write(const StatReadWindowRemoved& e){type("ReadWindowRemoved");at(e.at);field("id",e.id.value);}
    void write(const StatReadWindowReleased& e){type("ReadWindowReleased");at(e.at);field("channel",e.channel);ids("members",e.members);field("reason",unsigned(e.reason));field("first_arrival",e.first_arrival.value);field("deadline",e.deadline.value);}
    void write(const StatReadServed& e){type("ReadServed");at(e.at);field("id",e.id.value);field("kind",unsigned(e.kind));optional_number("bank_ticket",e.bank_ticket);}
    std::string finish(){out<<"}\n";return out.str();}
};
}
StatisticsEventStream::StatisticsEventStream(std::ostream& out,std::size_t bytes):out_(out),limit_(bytes) {
    if(!bytes)throw std::invalid_argument("statistics event buffer must be positive");
    if(!out_)throw std::runtime_error("statistics event stream is not writable");
}
void StatisticsEventStream::write(const std::string& text) {
    if(failed_)throw std::runtime_error("statistics event stream previously failed");
    try {out_.write(text.data(),static_cast<std::streamsize>(text.size()));if(!out_)throw std::runtime_error("statistics event stream write failed");}
    catch(...) {failed_=true;throw;}
}
void StatisticsEventStream::append(std::string record) {
    // An individual record may exceed the buffer limit (e.g. a large read set).
    // Serialize it once and write directly; do not truncate or split the JSON.
    if(record.size()>limit_-buffer_.size())flush();
    if(record.size()>=limit_) {write(record);flush();return;}
    buffer_+=record;peak_=std::max(peak_,buffer_.size());
    if(buffer_.size()==limit_)flush();
}
void StatisticsEventStream::observe(const StatisticsEvent& e) {
    if(closed_||failed_)throw std::logic_error("statistics event stream is closed or failed");
    const auto next=checked_add(sequence_,1);Record record(next);
    std::visit([&](const auto& value){record.write(value);},e);
    append(record.finish());sequence_=next;
}
void StatisticsEventStream::flush() {
    if(failed_)throw std::runtime_error("statistics event stream previously failed");
    try {
        if(!buffer_.empty())write(buffer_);
        out_.flush();if(!out_)throw std::runtime_error("statistics event stream flush failed");
        buffer_.clear(); // discard only after a successful stream flush
    } catch(...) {failed_=true;throw;}
}
void StatisticsEventStream::finish(Tick at,const std::string& stop) {
    if(closed_)return;
    const auto next=checked_add(sequence_,1);Record record(next);record.type("StreamEnd");record.at(at);record.text("stop_reason",stop);
    append(record.finish());flush();sequence_=next;closed_=true;
}
} // namespace hbf_eventlab
