#pragma once
#include "hbf_eventlab/data/ram_store.hpp"
#include "hbf_eventlab/data/ssd_store.hpp"
#include <nlohmann/json.hpp>

namespace gpu_ra {
// Physical payload belongs to the executor. Page handles retain store extents
// for the lifetime of the model, independently of EventLab's content tokens.
class WeightImage {
    using Page=hbf_eventlab::data::StoreExtent;
    std::unique_ptr<hbf_eventlab::data::ByteStore> store_;
    std::vector<Page> pages_;
    std::filesystem::path path_;
    std::string mode_;
    std::uint64_t read_bytes_=0,write_bytes_=0;
public:
    WeightImage(std::string mode,const std::filesystem::path& path,std::size_t pages);
    void put(std::size_t page,const std::uint8_t* bytes);
    void get(std::size_t page,std::uint8_t* bytes);
    nlohmann::json statistics() const;
};
}
