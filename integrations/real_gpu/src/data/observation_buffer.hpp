#pragma once
#include "hbf_eventlab/interfaces/statistics_sink.hpp"
#include <type_traits>
#include <stdexcept>
namespace gpu_ra {
// Only plain event values cross the model/DA boundary. Never copy a vector,
// a string, a byte handle or a map node while executing an observation.
class ObservationBuffer {
    using U=std::uint64_t;
public:
    struct Event {
        enum Kind{Program,Global,Work,Start,Link,Selection,Finished,Assessed,Mapping} kind;
        U a=0,b=0,c=0,d=0;
        bool ok=false;
        hbf_eventlab::StatPageProgrammed program{};
        hbf_eventlab::StatReadSourceSelected selected{};
    };
    static_assert(std::is_nothrow_copy_constructible_v<Event> && std::is_trivially_destructible_v<Event>);
    explicit ObservationBuffer(std::size_t capacity):limit_(capacity) {
        buffer_.reserve(capacity);
        if(!capacity) throw std::invalid_argument("no observation slots");
    }
    void push(const Event& e) noexcept {
        if(failed_||buffer_.size()==limit_){failed_=true;return;}
        buffer_.push_back(e);
    }
    template<class F>void drain(F apply){
        if(failed_)throw std::runtime_error("invalid or exhausted observation stream");
        if(buffer_.empty())return;
        failed_=true; // fail closed on malformed event or allocation error
        for(const auto& e:buffer_)apply(e);
        buffer_.clear();failed_=false;
    }
private:
    std::vector<Event> buffer_;
    const std::size_t limit_;
    bool failed_=false;
};
}
