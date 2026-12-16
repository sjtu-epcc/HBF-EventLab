#pragma once
#include "storage.hpp"
#include "llama.h"
#include <filesystem>
#include <map>

namespace gpu_ra::llama_adapter {
struct LoadedInventory {
    core::Inventory inventory;
    std::map<const ggml_tensor*,std::string> tensors;
};
LoadedInventory enumerate(llama_model*, const std::filesystem::path&, const std::string& sha);
}
