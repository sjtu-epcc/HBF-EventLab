#pragma once
#include "hbf_eventlab/policies/round_robin_interleaver.hpp"
#include <string_view>

namespace hbf_eventlab {
enum class GpuRemap { Identity, C10, C11, C12, C10B11, ChannelXor22 };

inline GpuRemap parse_gpu_remap(std::string_view name) {
    if (name == "identity") return GpuRemap::Identity;
    if (name == "c10") return GpuRemap::C10;
    if (name == "c11") return GpuRemap::C11;
    if (name == "c12") return GpuRemap::C12;
    if (name == "c10_b11") return GpuRemap::C10B11;
    if (name == "channel_xor22") return GpuRemap::ChannelXor22;
    throw std::invalid_argument("unknown HBF_EVENTLAB_GPU_REMAP");
}

// Maps compacted bridge addresses at the Host boundary, after GPU MSHR merging.
class GpuRemappedInterleaver final : public IHostInterleaver {
public:
    GpuRemappedInterleaver(unsigned channels, std::uint64_t channel_bytes,
                           std::uint64_t stripe, GpuRemap mode)
        : routing_({}, channels, channel_bytes, stripe), channels_(channels), stripe_(stripe),
          bytes_(checked_mul(channels, channel_bytes)), mode_(mode) {
        if (mode == GpuRemap::C12 && bytes_ % (1ULL << 24))
            throw std::invalid_argument("c12 requires a multiple of 16 MiB");
        if (mode == GpuRemap::ChannelXor22 && (channels % 2 || (stripe & (stripe - 1)) || stripe >= (1ULL << 22)))
            throw std::invalid_argument("channel_xor22 requires paired channels and a stripe below 4 MiB");
        if (mode == GpuRemap::C10 || mode == GpuRemap::C11 || mode == GpuRemap::C10B11) {
            const auto alignment = mode == GpuRemap::C10B11 ? (1ULL << 23) : 8192ULL;
            if (bytes_ % alignment && (bytes_ & (bytes_ - 1)))
                throw std::invalid_argument("capacity does not contain complete GPU page permutation groups");
        }
    }

    // Invert the triangular XORs in reverse order for complete local image pages.
    std::uint64_t undo_page_permutation(std::uint64_t a) const {
        if (mode_ == GpuRemap::C10B11) a ^= ((a >> 23) & 1ULL) << 22;
        if (mode_ == GpuRemap::C10 || mode_ == GpuRemap::C10B11) a ^= ((a >> 22) & 1ULL) << 12;
        if (mode_ == GpuRemap::C11) a ^= ((a >> 23) & 1ULL) << 12;
        if (mode_ == GpuRemap::C12) a ^= ((a >> 24) & 1ULL) << 12;
        return a;
    }

    GlobalByteAddress inverse(ChannelAddress target) const {
        auto local=target.local.value;
        auto ch=target.channel;
        if(ch>=channels_ || local>=bytes_/channels_) throw std::out_of_range("GPU inverse address");
        auto stripe=(local/stripe_)*channels_+ch;
        if(mode_==GpuRemap::ChannelXor22 && ((stripe*stripe_+local%stripe_)>>22 & 1ULL)) stripe^=1ULL;
        return GlobalByteAddress{undo_page_permutation(stripe*stripe_+local%stripe_)};
    }

    ChannelAddress map(GlobalByteAddress address) const override {
        auto a = address.value;
        if (a >= bytes_) throw std::invalid_argument("GPU address outside HBF capacity");
        if (mode_ == GpuRemap::C10 || mode_ == GpuRemap::C10B11)
            a ^= ((address.value >> 22) & 1ULL) << 12;
        if (mode_ == GpuRemap::C11)
            a ^= ((address.value >> 23) & 1ULL) << 12;
        if (mode_ == GpuRemap::C12)
            a ^= ((address.value >> 24) & 1ULL) << 12;
        if (mode_ == GpuRemap::C10B11)
            a ^= ((address.value >> 23) & 1ULL) << 22;
        auto dst = routing_.map(GlobalByteAddress{a});
        if (mode_ == GpuRemap::ChannelXor22)
            dst.channel ^= (address.value >> 22) & 1ULL;
        return dst;
    }
private:
    RoundRobinInterleaver routing_;
    unsigned channels_;
    std::uint64_t stripe_,bytes_;
    GpuRemap mode_;
};
}
