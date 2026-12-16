#pragma once
#include <cstddef>
#include <cstdint>

namespace hbf_eventlab::data {
enum class ReadTransferKind { RamPartialCopy, WindowsOverlapped, LinuxSynchronous };

// Optional correctness witness, invoked only on an actual NAND source read.
// All borrowed pointers expire when observe returns. Windows supplies a native
// event after submission. Linux reports copied bytes (or errno in submit_error)
// after pread returns, before the worker publishes completion.
struct ReadTransferObservation {
    std::uint64_t offset;
    std::size_t bytes, copied;
    const std::uint8_t* destination;
    const void* operation;
    void* completion_event;
    unsigned submit_error;
    ReadTransferKind kind = ReadTransferKind::RamPartialCopy;
};
class ReadTransferProbe {
public:
    virtual ~ReadTransferProbe() = default;
    virtual void observe(ReadTransferObservation) noexcept = 0;
    // A diagnostic RAM read can fail after the observed prefix reaches the
    // real worker buffer. Existing observers continue the remainder normally.
    virtual bool fail_partial_ram_read() const noexcept { return false; }
};
}
