#pragma once
#include <nlohmann/json.hpp>
#include <cstdint>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace gpu_ra::core {
using Json = nlohmann::json;
using U64 = std::uint64_t;

struct Error : std::runtime_error {
    std::string code, category;
    int exit_code;
    Error(std::string id, std::string category, int rc);
};
[[noreturn]] void fail(const std::string& code, int rc);
U64 number(const Json&);
U64 add(U64 a, U64 b);
U64 multiply(U64 a, U64 b);
U64 align(U64 n, U64 boundary);
std::string canonical(const Json&);
std::string hash(const Json&);
Json parse(const std::string&);

struct View {
    std::string name, root_key, dtype;
    U64 file_base=0, root_bytes=0, offset=0, extent=0, device_base=0, generation=0;
    std::vector<U64> shape, strides;
    bool contiguous=true, readonly=true;
    int device=0;
    Json loaded_origin=nullptr;
};
struct Storage {
    std::string key, id;
    U64 file_base=0, valid=0, logical=0, reserved=0, address=0, generation=0;
    std::vector<View> views;
    bool ambiguous=false;
};
class Inventory {
public:
    Inventory(std::string model_sha, std::vector<View> views);
    const std::vector<Storage>& storages() const { return storages_; }
    const std::string& model() const { return model_; }
    Json describe(bool bindings) const;
    std::set<size_t> select(const std::vector<std::string>& include, const std::vector<std::string>& exclude={}) const;
private:
    std::string model_;
    std::vector<Storage> storages_;
};

struct Derived {
    std::string source;
    U64 generation=0, epoch=0, stream=0;
    bool produced=false, ordered=false;
};
void admit_derived(const Derived&, U64 generation, U64 epoch, U64 consuming_stream);
void admit_raw(const std::string& dtype,const std::string& capability);

class Epoch {
public:
    explicit Epoch(bool active) : active_(active) {}
    void consume(const std::string& id, bool new_completion);
    Json status() const;
    U64 parents() const { return completions_; }
private:
    bool active_;
    U64 completions_=0;
    std::set<std::string> ready_;
};

std::set<U64> row_pages(U64 offset, U64 stride, U64 row_bytes, U64 valid, const std::vector<U64>& rows, U64 unit=4096);
}
