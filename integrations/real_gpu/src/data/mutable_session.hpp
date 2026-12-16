#pragma once
#include "configured_media.hpp"
#include "hbf_eventlab/data/ram_store.hpp"
#include "hbf_eventlab/data/ssd_store.hpp"
#include <bitset>
#include <memory>

namespace gpu_ra::rw {
using U64=std::uint64_t;
using Bytes=std::vector<std::uint8_t>;
struct Request {
    U64 id, address, size;
    U64 content=0; // zero for reads
    Bytes write;
    std::optional<U64> expected;
    U64 delay_ps=0;
};
enum class Origin { None, Pending, Nand, Cache };
struct Result {
    bool finished=false, success=false, cancelled=false;
    U64 tick=0, selection=0, generation=0, epoch=0;
    Origin origin=Origin::None;
};
struct Counters {
    U64 reads=0, pending=0, cache=0, nand=0, attempts=0, fragments=0, retired=0;
    U64 issue=0, programmed=0, failed=0, erased=0, replay=0, missing=0;
    U64 delivered=0, cache_bytes=0, nand_bytes=0, pending_bytes=0, rejected=0;
    U64 replay_pending=0,replay_timeout=0,cache_slots=0;
};
// All model operations are confined to the owner thread. A read is one Host unit.
// Bulk reads are submitted atomically as multiple units. IDs never repeat.
class MutableSession {
public:
    using Fault=hbf_eventlab::data::StoreFault;
    using Outcome=hbf_eventlab::ProgramOutcome;
    explicit MutableSession(const MediaSettings&,std::size_t capacity=512,bool observe=true);
    ~MutableSession();
    bool submit(const std::vector<Request>& batch);
    bool step();
    void drain();
    U64 now() const;
    Result result(U64 id) const;
    std::optional<Bytes> consume(U64 id,Fault fault=Fault::None);
    // Return one entry per ticket. Reuse is local to this batch and never
    // crosses an extent identity, model source or physical generation.
    std::vector<std::optional<Bytes>> consume_many(const std::vector<U64>& ids,bool reuse=true,Fault=Fault::None);
    void cancel(U64 id);
    void release(U64 id);
    // Defer physical payload publication, never alter logical transport time.
    void hold(bool);
    void program_policy(std::function<Outcome(const hbf_eventlab::ProgramOperation&)>);
    void next_write_fault(Fault);
    void next_program_fault(Fault);
    void damage_nand_for_test(U64 read_id);
    Counters counters() const;
    // Tear down a terminal store failure only after logical work has completed.
    hbf_eventlab::data::StoreUsage close_failed();
    hbf_eventlab::data::StoreUsage close();
    const hbf_eventlab::ConfiguredGpuBackend& model() const;
private:
    struct State;
    std::unique_ptr<State> s;
};
}
