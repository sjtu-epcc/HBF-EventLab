#pragma once

#include "hbf_eventlab/data/byte_store.hpp"
#include "hbf_eventlab/data/direct_file.hpp"

namespace hbf_eventlab::data {

// Preserve source compatibility with the physical SSD entry points.
using SsdRegion = StoreRegion;
using SsdFault = StoreFault;
using SsdStatus = StoreStatus;
using SsdStopped = StoreStopped;
using SsdConfig = StoreConfig;
using SsdUsage = StoreUsage;
using SsdWorkingPage = StoreWorkingPage;
using SsdJob = StoreJob;
using SsdCompletion = StoreCompletion;
using SsdExtent = StoreExtent;
using SsdLane = StoreLane;

class SsdStore final : public ByteStore {
public:
    SsdStore(const std::filesystem::path& exclusive_file, const SsdConfig&);
    const DirectFileInfo& info() const noexcept;
};

} // namespace hbf_eventlab::data
