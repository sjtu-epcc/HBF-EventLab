#pragma once
#include "selected_image.hpp"
#include "../data/mutable_session.hpp"
namespace gpu_ra {
class RuntimeSession {
public:
    using U64=std::uint64_t;
    using Bytes=SelectedImage::Bytes;
    struct Result { U64 issued,completed; bool success,cancelled; Bytes payload; };
    RuntimeSession(MediaSettings,U64 base,Bytes input,std::size_t ticket_limit,std::size_t fragment_limit,bool audit,bool observe,bool writable=false);
    void replace(Bytes);
    std::optional<U64> try_submit(U64 address,U64 bytes,U64 arrival,std::optional<U64> expected={});
    void cancel(U64 ticket);
    // Single-owner incremental API for immutable reads. The caller controls the
    // exclusive horizon. Resolve only tickets returned by poll_completed().
    std::optional<U64> next_event_time() const;
    bool advance_until(U64 exclusive_ps);
    std::vector<U64> poll_completed() const;
    void drain();
    void observe_reads(ReadTelemetry* observer);
    Result resolve(U64 ticket);
    void advance(U64 tick) {
        if(rw_)throw std::logic_error("versioned region accepts immediate requests only");
        timing_->advance_compute(tick);
    }
    U64 now() const { return rw_?rw_->now():timing_->now(); }
    nlohmann::json snapshot() const;
private:
    struct Request { U64 address,bytes,issued,units; bool cancelled=false; };
    U64 base_,size_,limit_,fragment_limit_,reserved_units_=0,serial_=0,refused_=0,cancelled_=0;
    std::map<U64,Request> active_;
    std::unique_ptr<rw::MutableSession> rw_;
    U64 version_=0,failed_=0;
    std::unique_ptr<SelectedImage> data_;
    std::unique_ptr<ConfiguredMedia> timing_;
};
}
