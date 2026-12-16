#pragma once
#include "configured_media.hpp"
#include "../data/observation_buffer.hpp"
#include "hbf_eventlab/data/ram_store.hpp"
#include "hbf_eventlab/data/ssd_store.hpp"

namespace gpu_ra {
class SelectedImage final : public ReadMappingSink {
public:
    using Bytes=std::vector<std::uint8_t>;
    using Json=nlohmann::json;
    SelectedImage(const MediaSettings&,U64 base,Bytes image,std::size_t tickets,bool audit,std::size_t slots=4096);
    void add_object(U64 base,Bytes bytes);
    void observe(const hbf_eventlab::StatisticsEvent&) noexcept override;
    void settle_observations() override;
    void freeze(const hbf_eventlab::GpuRemappedInterleaver&) override;
    void bind(U64 parent,U64 backend,U64 address,U64 bytes,bool merged) noexcept override;
    bool reserve(U64 ticket);
    void discard(U64 ticket);
    Bytes payload(U64 ticket,U64 address,U64 bytes);
    Json summary() const;
    const Json& trace() const {return trace_;}
private:
    using Key=std::tuple<unsigned,unsigned,unsigned,U64,unsigned,U64>;
    using Extent=hbf_eventlab::data::StoreExtent;
    struct Version { Key key; Extent extent; };
    struct Pin {
        std::shared_ptr<const Version> version;
        U64 selection=0,attempt=0,source_offset=0;
    };
    struct Attempt { hbf_eventlab::CommandKey command; U64 work=0,global=0; Pin pin; };
    struct Global { bool finished=false,success=false; Pin pin; };
    struct Fragment { U64 address,bytes; Pin pin; };
    struct Reservation {
        std::optional<hbf_eventlab::data::StoreLane> lane;
        std::vector<Fragment> fragments;
    };
    struct Cached { hbf_eventlab::Generation generation; std::shared_ptr<const Version> version; };
    ObservationBuffer observations_;
    void apply_mapping(U64,U64,U64,U64,bool);
    void select(const hbf_eventlab::StatReadSourceSelected&);
    Cached& slot(const hbf_eventlab::CacheFill&);
    static Key key(const hbf_eventlab::PhysicalNandAddress&,U64 epoch);
    std::string mode_;
    std::filesystem::path path_;
    U64 slots_,banks_,limit_,last_selection_=0,previous_global_=0;
    U64 nand_=0,cache_=0,mapped_=0,merged_=0,host_failed_=0,io_bytes_=0,preload_bytes_=0;
    bool frozen_=false,audit_;
    std::map<U64,Bytes> objects_;
    Json trace_=Json::array();
    std::unique_ptr<hbf_eventlab::data::ByteStore> store_;
    std::map<Key,hbf_eventlab::DluKey> programmed_;
    std::map<Key,std::shared_ptr<const Version>> versions_;
    std::map<hbf_eventlab::BankKey,std::vector<Cached>> cache_slots_;
    std::map<U64,Global> globals_;
    std::map<U64,U64> works_;
    std::map<hbf_eventlab::CommandKey,U64> commands_;
    std::map<U64,Attempt> attempts_;
    std::map<U64,Reservation> reservations_;
};
}
