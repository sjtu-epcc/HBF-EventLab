#pragma once
#include "hbf_eventlab/interfaces/address.hpp"

namespace hbf_eventlab {
enum class GpuPagePlacement { Interleave, Contiguous, Grouped };
// Choose a global channel for a logical page before sparse image allocation.
// Stack and channel striping are independent. Contiguous ranges have equal sizes.
class GpuChannelLayout {
public:
    GpuChannelLayout(std::uint64_t bytes, unsigned stacks, unsigned channels,
                     unsigned stack_mode, unsigned channel_mode)
        : stacks_(stacks), channels_(channels), stack_mode_(stack_mode),
          channel_mode_(channel_mode), pages_(bytes / 4096) {
        if (!stacks || !channels || stacks > 16 / channels || !pages_ || bytes % 4096 || pages_ % stacks ||
            stack_mode > 1 || channel_mode > 1 ||
            (channel_mode && (pages_ / stacks) % channels))
            throw std::invalid_argument("invalid GPU channel layout");
    }

    unsigned channel(std::uint64_t page, bool route_all = false) const {
        // Outside the aperture stripe by absolute page. The sparse allocator
        // keeps the original page as its key, so disjoint pages cannot alias.
        if (route_all && page >= pages_)
            return static_cast<unsigned>((page % stacks_) * channels_ + (page / stacks_) % channels_);
        if (page >= pages_) throw std::out_of_range("page outside GPU channel layout");
        const auto span = pages_ / stacks_;
        const auto stack = stack_mode_ ? page / span : page % stacks_;
        const auto local = stack_mode_ ? page % span : page / stacks_;
        const auto lane = channel_mode_ ? local / (span / channels_) : local % channels_;
        return static_cast<unsigned>(stack * channels_ + lane);
    }

private:
    unsigned stacks_, channels_, stack_mode_, channel_mode_;
    std::uint64_t pages_;
};

class GpuPageInterleaver final:public IHostInterleaver {
public:
    GpuPageInterleaver(unsigned channels,std::uint64_t channel_bytes,GpuPagePlacement mode=GpuPagePlacement::Interleave,
                      std::uint64_t group_pages=2,GlobalByteAddress base={})
        :channels_(channels),pages_(channel_bytes/4096),mode_(mode),group_(group_pages),base_(base) {
        if(!channels||!channel_bytes||channel_bytes%4096||!group_pages||
           (mode==GpuPagePlacement::Grouped&&pages_%group_pages))throw std::invalid_argument("invalid GPU page placement geometry");
        (void)checked_mul(channel_bytes,channels);(void)checked_mul(group_pages,channels);
    }
    ChannelAddress map(GlobalByteAddress address) const override {
        if(address<base_)throw std::invalid_argument("GPU address below base");
        const auto relative=address.value-base_.value,page=relative/4096,offset=relative%4096;
        if(page>=checked_mul(pages_,channels_))throw std::invalid_argument("GPU address outside HBF capacity");
        unsigned channel;std::uint64_t local;
        if(mode_==GpuPagePlacement::Contiguous){channel=static_cast<unsigned>(page/pages_);local=page%pages_;}
        else if(mode_==GpuPagePlacement::Grouped){channel=static_cast<unsigned>((page/group_)%channels_);local=(page/(group_*channels_))*group_+page%group_;}
        else{channel=static_cast<unsigned>(page%channels_);local=page/channels_;}
        return {channel,LocalByteAddress{checked_add(checked_mul(local,4096),offset)}};
    }
private:
    unsigned channels_;std::uint64_t pages_;GpuPagePlacement mode_;std::uint64_t group_;GlobalByteAddress base_;
};
} // namespace hbf_eventlab

