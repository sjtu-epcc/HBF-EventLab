#pragma once
#include "../data/read_coalescer.hpp"
#include <deque>
namespace gpu_ra::rw {
// Single-owner queue. A ticket owns its input snapshot or completed output.
// Writes are FIFO barriers. There is no implicit fallback to token images.
class ConfiguredReadWrite {
    using Block=hbf_eventlab::LogicalBlockKey;
    struct Extent { U64 base,bytes,version=0; };
    struct Revision { U64 count=0,content=0; };
    struct Job {
        U64 object,offset,size,expected,arrival;
        Bytes input;
        bool cancelled=false,done=false;
        Reply reply;
    };
    MutableSession transport;
    std::map<Block,Revision> layout;
    std::map<U64,Extent> objects;
    std::map<U64,Job> jobs;
    std::deque<U64> queue;
    U64 serial=0,ticket=0,stamp=0,allocated=0,capacity=0;
    const U64 budget;
    const bool fold,reuse;
    bool poisoned=false,closed=false;
    hbf_eventlab::LogicalNandAddress map(U64 address) const;
    U64 inverse(Block,U64,U64) const;
    void rewrite(const Job&,Extent&);
    void read_batch(const std::vector<U64>&);
    void check() const;
public:
    explicit ConfiguredReadWrite(const MediaSettings&,U64 pages=512,bool merge=true,bool share=true);
    void add(U64 object,U64 base,U64 size);
    U64 version(U64 object) const;
    U64 now() const {return transport.now();}
    U64 enqueue(U64 object,U64 off,U64 size,U64 expected,U64 arrival,Bytes write={});
    void cancel(U64 id);
    bool progress();
    bool ready(U64 id) const {return jobs.at(id).done;}
    Reply take(U64 id);
    Reply wait(U64 id);
    void close();
    const MutableSession& media() const{return transport;}
    void program_policy(std::function<MutableSession::Outcome(const hbf_eventlab::ProgramOperation&)> f){transport.program_policy(std::move(f));}
};
}
