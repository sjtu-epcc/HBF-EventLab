#include "weight_image.hpp"

namespace gpu_ra {
using namespace hbf_eventlab::data;
WeightImage::WeightImage(std::string mode,const std::filesystem::path& path,std::size_t pages)
    :pages_(pages),path_(path),mode_(std::move(mode)) {
    if(!pages || (mode_!="ram_store" && mode_!="ssd_store")) throw std::invalid_argument("unknown weight store or empty image");
    if(!path_.parent_path().empty()) std::filesystem::create_directories(path_.parent_path());
    StoreConfig config;
    config.region_pages.at(static_cast<std::size_t>(StoreRegion::Nand))=pages;
    store_=open_byte_store(mode_=="ram_store"?"host-ram":"physical-ssd","Host",path_,config,hbf_eventlab::checked_mul(pages,4096));
}
void WeightImage::put(std::size_t page,const std::uint8_t* bytes) {
    auto& handle=pages_.at(page);
    if(handle) throw std::logic_error("duplicate weight page");
    auto extent=store_->allocate_writable(StoreRegion::Nand);
    if(!extent) throw std::runtime_error("weight extent unavailable");
    auto job=store_->try_write(*extent,bytes);
    if(!job) throw std::runtime_error("weight write unavailable");
    auto done=store_->wait(*job);
    if(done.status!=StoreStatus::Ok || done.actual_bytes!=4096) throw std::runtime_error("incomplete weight write");
    handle=std::move(*extent);write_bytes_+=done.actual_bytes;
}
void WeightImage::get(std::size_t page,std::uint8_t* bytes) {
    auto job=store_->try_read(pages_.at(page));
    if(!job) throw std::runtime_error("weight read unavailable");
    auto done=store_->wait(*job,bytes,4096);
    if(done.status!=StoreStatus::Ok || done.actual_bytes!=4096) throw std::runtime_error("incomplete weight read");
    read_bytes_+=done.actual_bytes;
}
nlohmann::json WeightImage::statistics() const {
    nlohmann::json out={{"data_mode",mode_},{"store_path",path_.u8string()},{"external_read_bytes",read_bytes_},
                        {"external_write_bytes",write_bytes_},{"stored_pages",write_bytes_/4096}};
    if(auto* ram=dynamic_cast<const RamStore*>(store_.get())) out["ram_backing_bytes"]=ram->memory().backing_bytes;
    if(auto* ssd=dynamic_cast<const SsdStore*>(store_.get())) {
        out["direct_file_bytes"]=ssd->info().file_bytes;out["direct_io_alignment"]=ssd->info().alignment_bytes;
    }
    return out;
}
}
