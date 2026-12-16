#pragma once
#include "types.hpp"
#include <variant>

namespace hbf_eventlab {
using CommandKey = std::pair<ChannelId, CommandId>;
struct BankKey {
    ChannelId channel;
    std::uint32_t die, bank;
    friend bool operator<(BankKey a, BankKey b) {
        return std::tie(a.channel,a.die,a.bank)<std::tie(b.channel,b.die,b.bank);
    }
};
struct CacheFill { BankKey bank; std::uint32_t slot; Generation generation; };
struct PendingSourceIdentity { DluKey dlu; Generation generation; std::uint32_t slot; };
struct CacheSourceIdentity { CacheFill fill; std::uint32_t page_byte_offset; };
struct NandSourceIdentity {
    PhysicalNandAddress physical;
    std::uint64_t erase_epoch;
    ReadOperationId read_operation;
    bool written;
    CacheFill fill;
};
using SourceIdentity = std::variant<PendingSourceIdentity,CacheSourceIdentity,NandSourceIdentity>;
}
