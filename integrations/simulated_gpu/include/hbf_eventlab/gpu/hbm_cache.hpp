#pragma once
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <memory>
#include <string>

namespace hbf_eventlab::hbm {
using U = std::uint64_t;
enum class Replacement { lru, fifo, random };
enum class Mapping { modulo, xor_fold };
enum class Tag { sram, hbm };
enum class Miss { forward, reread };
enum class Operation { hbf_read, hit, reread, fill, tag_read, tag_write };

// Addresses on the HBF port are logical byte offsets. HBM uses physical bytes.
struct Transfer {
    Operation op;
    U address, bytes;
    bool write() const { return op == Operation::fill || op == Operation::tag_write; }
};
using Done = std::function<void()>;
struct Ports {
    // On rejection no callback is retained. Accepted operations complete asynchronously.
    std::function<bool(Transfer, Done)> issue;
    std::function<void(U id, bool hit)> reply;
};
struct Config {
    U total_bytes = 80ULL << 30;
    // Ratio in billionths, for reproducible integer capacity arithmetic.
    U ratio = 0;
    static constexpr U scale = 1000000000;
    U line = 4096, ways = 8, seed = 1;
    U tag_cycles = 2, tags_per_cycle = 8, mshrs = 256;
    U concurrent_fills = 32, fill_queue = 64, request_queue = 512;
    U bytes_per_cycle = 1024;
    bool clear_each_kernel = false;
    Replacement replacement = Replacement::lru;
    Mapping mapping = Mapping::modulo;
    Tag tag = Tag::sram;
    Miss miss = Miss::forward;
};
struct Layout {
    U ordinary, region, sets, data, metadata, padding;
};
Config read_config(std::istream&);
Layout layout(const Config&, U ordinary_required);
struct Stats {
    U accesses=0, hits=0, misses=0, merged=0, fills=0, evictions=0, replies=0;
    U tag_lookups=0, tag_read_bytes=0, tag_write_bytes=0, hbf_bytes=0;
    U hit_bytes=0, reread_bytes=0, fill_bytes=0, demand_bytes=0;
    U mshr_stalls=0, way_stalls=0, fill_stalls=0, port_stalls=0, bandwidth_stalls=0;
    U ticks=0, mshr_sum=0, fill_queue_sum=0, max_mshr=0, max_fill_queue=0;
    U last_fill=0, last_reply=0, max_active_fills=0, clears=0;
};

// Future management policies may issue placement hints or authorize writebacks.
// The hardware-managed read-only controller accepts neither today.
struct Management {
    virtual ~Management() = default;
    virtual void hint(U address, U bytes, bool retain) = 0;
    virtual void write(U address, U bytes, Done) = 0;
};
class Cache final : public Management {
public:
    Cache(Config, U ordinary_required, Ports);
    ~Cache();
    bool full() const;
    void read(U id, U address, U bytes);
    void tick(); // once per DRAM clock
    bool busy() const;
    void clear();
    void kernel_boundary();
    const Stats& stats() const;
    void hint(U, U, bool) override;
    void write(U, U, Done) override;
private:
    struct Impl;
    std::unique_ptr<Impl> p;
};
}
