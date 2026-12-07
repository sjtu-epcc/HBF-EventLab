#pragma once

#include "hbf_eventlab/common/types.hpp"
#include <cmath>
#include <limits>
#include <stdexcept>

namespace hbf_eventlab {

enum class TokenSimAccessPattern { Auto, Random, Sequential };

struct TokenSimDirection {
    std::uint64_t fixed_ps;
    long double sequential_bytes_per_s;
    long double random_bytes_per_s;
};

struct TokenSimLatency {
    static constexpr std::uint64_t random_bytes = 4096;
    static constexpr std::uint64_t sequential_bytes = 10 * 1024 * 1024;
    static constexpr std::uint64_t default_seq_bw = 128ULL * (1ULL << 30);

    TokenSimDirection read{12000000, default_seq_bw, 0.8L * default_seq_bw};
    TokenSimDirection write{120000000, default_seq_bw, 0.8L * default_seq_bw};

    // TokenSim hbf ca65c0c: per-operation cost, rounded up to simulation ticks.
    Tick service_time(Op op, std::uint64_t bytes,
                      TokenSimAccessPattern pattern = TokenSimAccessPattern::Auto) const {
        if (bytes == 0) return Tick{0};
        const auto& direction = op == Op::Read ? read : write;
        const auto random = direction.random_bytes_per_s;
        const auto sequential = direction.sequential_bytes_per_s;
        if (!std::isfinite(random) || !std::isfinite(sequential) || random <= 0 || sequential <= 0)
            throw std::invalid_argument("TokenSim bandwidth must be finite and positive");

        long double bandwidth = random;
        if (pattern == TokenSimAccessPattern::Sequential ||
            (pattern == TokenSimAccessPattern::Auto && bytes >= sequential_bytes)) {
            bandwidth = sequential;
        } else if (pattern == TokenSimAccessPattern::Auto && bytes > random_bytes) {
            const auto position = std::log(static_cast<long double>(bytes) / random_bytes) /
                                  std::log(static_cast<long double>(sequential_bytes) / random_bytes);
            bandwidth += (sequential - random) * position;
        }
        const auto transfer = std::ceil(static_cast<long double>(bytes) * 1.0e12L / bandwidth);
        if (!std::isfinite(transfer) || transfer >= std::ldexp(1.0L, 64))
            throw std::overflow_error("TokenSim service time exceeds the tick range");
        return Tick{checked_add(direction.fixed_ps, static_cast<std::uint64_t>(transfer))};
    }
};

} // namespace hbf_eventlab
