#include "hbf_eventlab/gpu/tokensim_latency.hpp"

#include <iostream>

using namespace hbf_eventlab;

int main() {
    const TokenSimLatency model;
    using Pattern = TokenSimAccessPattern;
    // Reference values from TokenSim hbf ca65c0c, converted to integer ps.
    const struct {
        Op op;
        std::uint64_t bytes;
        Pattern pattern;
        std::uint64_t ps;
    } cases[] = {
        {Op::Read, 0, Pattern::Auto, 0},
        {Op::Read, 32, Pattern::Auto, 12000292},
        {Op::Read, 4096, Pattern::Auto, 12037253},
        {Op::Read, 65536, Pattern::Auto, 12547674},
        {Op::Read, 10485760, Pattern::Auto, 88293946},
        {Op::Write, 4096, Pattern::Random, 120037253},
        {Op::Write, 4096, Pattern::Sequential, 120029803},
    };
    for (const auto& test : cases) {
        const auto actual = model.service_time(test.op, test.bytes, test.pattern).value;
        if (actual != test.ps) {
            std::cerr << test.bytes << " bytes: expected " << test.ps << " ps, got " << actual << '\n';
            return 1;
        }
    }
}
