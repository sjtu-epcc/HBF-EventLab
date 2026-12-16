#pragma once
#include "inventory.hpp"
#include "platform_support.hpp"
#include <set>

namespace gpu_ra::llama_adapter {
using Arguments=std::map<std::string,std::filesystem::path>;
Arguments arguments(int argc,char** argv,const std::set<std::string>& keys);
core::Json scope(const std::filesystem::path& catalog,const std::string& id);
std::set<size_t> select(const core::Inventory&,const core::Json&);
gpu_ra::Json inventory_command(int argc,char** argv);
gpu_ra::Json plan_command(int argc,char** argv);
gpu_ra::Json marker_command(const std::string& variant);
gpu_ra::Json scope_contract(const std::filesystem::path& catalog);
}
