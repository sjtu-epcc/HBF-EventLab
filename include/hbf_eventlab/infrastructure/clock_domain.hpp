#pragma once
#include "hbf_eventlab/common/types.hpp"

namespace hbf_eventlab {
// Integer ps. A clock is a grid, never a periodic source of events.
struct ClockDomain {
    Tick period{1}, phase{};
    Tick at_or_after(Tick t) const {
        if(!period.value || phase.value>=period.value) throw std::invalid_argument("invalid clock grid");
        if(t<phase) return phase;
        const auto rem=(t.value-phase.value)%period.value;
        return rem?Tick{checked_add(t.value,period.value-rem)}:t;
    }
    Tick strictly_after(Tick t) const {return at_or_after(Tick{checked_add(t.value,1)});}
};
} // namespace hbf_eventlab
