#include "storage.hpp"
#include "sha256.hpp"
#include <algorithm>
#include <charconv>
#include <limits>
#include <tuple>

namespace gpu_ra::core {
Error::Error(std::string id,std::string group,int rc):std::runtime_error(id),code(std::move(id)),category(std::move(group)),exit_code(rc){}
void fail(const std::string& code,int rc) {
    static const std::map<int,std::string> groups={{2,"INVALID_CONFIGURATION"},{3,"UNSUPPORTED_SCOPE_OR_CLOCK"},
        {4,"ENVIRONMENT_BLOCKED"},{5,"ARTIFACT_MISMATCH"},{6,"RUNTIME_CONTRACT_FAILURE"},
        {7,"NUMERICAL_MISMATCH"},{8,"CLOCK_CONTRACT_FAILURE"},{9,"EVIDENCE_INCOMPLETE"}};
    throw Error(code,groups.at(rc),rc);
}
U64 number(const Json& j) {
    if(!j.is_string()) fail("NONCANONICAL_OR_INVALID_FIELD",2);
    const auto& s=j.get_ref<const std::string&>();
    U64 value=0;
    const auto conversion=std::from_chars(s.data(),s.data()+s.size(),value);
    if(s.empty() || (s.size()>1 && s[0]=='0') || conversion.ec!=std::errc{} || conversion.ptr!=s.data()+s.size())
        fail("NONCANONICAL_OR_INVALID_FIELD",2);
    return value;
}
U64 add(U64 a,U64 b) {
    if(b>std::numeric_limits<U64>::max()-a) fail("NONCANONICAL_OR_INVALID_FIELD",2);
    return a+b;
}
U64 multiply(U64 a,U64 b) {
    if(a && b>std::numeric_limits<U64>::max()/a) fail("NONCANONICAL_OR_INVALID_FIELD",2);
    return a*b;
}
U64 align(U64 n,U64 boundary) {
    if(!boundary) fail("NONCANONICAL_OR_INVALID_FIELD",2);
    const auto remainder=n%boundary;
    return remainder?add(n,boundary-remainder):n;
}
Json parse(const std::string& text) {
    std::vector<std::set<std::string>> levels;
    auto callback=[&](int,Json::parse_event_t event,Json& node) {
        if(event==Json::parse_event_t::object_start) levels.emplace_back();
        if(event==Json::parse_event_t::key && !levels.back().insert(node.get<std::string>()).second) fail("NONCANONICAL_OR_INVALID_FIELD",2);
        if(event==Json::parse_event_t::object_end) levels.pop_back();
        return true;
    };
    try { return Json::parse(text,callback); }
    catch(const Json::exception&) { fail("NONCANONICAL_OR_INVALID_FIELD",2); }
}
static std::string quote(const std::string& s) {
    // nlohmann validates UTF-8 with strict error handling.
    try { (void)Json(s).dump(); } catch(const Json::exception&) { fail("NONCANONICAL_OR_INVALID_FIELD",2); }
    static constexpr char hex[]="0123456789abcdef";
    std::string result="\"";
    for(unsigned char c:s) {
        if(c<0x20) { result+="\\u00"; result+=hex[c>>4]; result+=hex[c&15]; }
        else { if(c=='\\' || c=='"') result+='\\'; result+=static_cast<char>(c); }
    }
    return result+'"';
}
std::string canonical(const Json& value) {
    if(value.is_string()) return quote(value.get_ref<const std::string&>());
    if(value.is_boolean() || value.is_null()) return value.dump();
    if(!value.is_object() && !value.is_array()) fail("NONCANONICAL_OR_INVALID_FIELD",2);
    const bool object=value.is_object();
    std::string result=object?"{":"[";
    bool first=true;
    for(auto it=value.begin();it!=value.end();++it) {
        if(!first) result+=',';
        first=false;
        if(object) { result+=quote(it.key()); result+=':'; }
        result+=canonical(it.value());
    }
    return result+(object?"}":"]");
}
std::string hash(const Json& j) { return hbflab::sha256(canonical(j)); }
static Json strings(const std::vector<U64>& seq) {
    Json v=Json::array(); for(auto n:seq) v.push_back(std::to_string(n)); return v;
}
static size_t next_utf8(const std::string& s,size_t i) {
    ++i; while(i<s.size() && (static_cast<unsigned char>(s[i])&0xc0)==0x80) ++i;
    return i;
}
static bool matches(const std::string& pattern,const std::string& text) {
    size_t p=0,t=0,star=std::string::npos,back=0;
    while(t<text.size()) {
        if(p<pattern.size() && pattern[p]=='*') { star=p++; back=t; }
        else if(p<pattern.size() && pattern[p]=='?') { ++p; t=next_utf8(text,t); }
        else if(p<pattern.size() && pattern[p]==text[t]) { ++p; ++t; }
        else if(star!=std::string::npos && back<text.size()) { back=next_utf8(text,back); t=back; p=star+1; }
        else return false;
    }
    while(p<pattern.size() && pattern[p]=='*') ++p;
    return p==pattern.size();
}
Inventory::Inventory(std::string model,std::vector<View> views):model_(std::move(model)) {
    std::sort(views.begin(),views.end(),[](const View& a,const View& b){return a.name<b.name;});
    std::set<std::string> names;
    std::map<std::tuple<int,U64,U64,U64>,size_t> roots;
    for(auto& v:views) {
        if(v.name.empty() || !names.insert(v.name).second || !v.root_bytes || !v.extent || add(v.offset,v.extent)>v.root_bytes)
            fail("NONCANONICAL_OR_INVALID_FIELD",2);
        add(v.file_base,v.root_bytes); add(v.device_base,v.root_bytes);
        if(v.shape.size()!=v.strides.size()) fail("NONCANONICAL_OR_INVALID_FIELD",2);
        if(!v.shape.empty() && (v.dtype=="f16" || v.dtype=="f32")) {
            U64 span=v.dtype=="f16"?2:4;
            for(size_t d=0;d<v.shape.size();++d) {
                if(!v.shape[d] || !v.strides[d]) fail("NONCANONICAL_OR_INVALID_FIELD",2);
                span=add(span,multiply(v.shape[d]-1,v.strides[d]));
            }
            if(span>v.extent) fail("NONCANONICAL_OR_INVALID_FIELD",2);
        }
        auto root=std::make_tuple(v.device,v.device_base,v.root_bytes,v.file_base);
        auto [it,inserted]=roots.emplace(root,storages_.size());
        if(inserted) {
            Storage s; s.key=v.root_key.empty()?v.name:v.root_key; s.file_base=v.file_base;
            s.valid=v.root_bytes; s.address=v.device_base; s.generation=v.generation; storages_.push_back(std::move(s));
        }
        auto& s=storages_.at(it->second);
        if(!s.views.empty() && s.views.front().loaded_origin!=v.loaded_origin) fail("UNKNOWN_ALIAS_OVERLAP",3);
        if(!v.root_key.empty() && v.root_key!=s.key) fail("UNKNOWN_ALIAS_OVERLAP",3);
        s.views.push_back(std::move(v));
    }
    std::sort(storages_.begin(),storages_.end(),[](const Storage& a,const Storage& b){return a.key<b.key;});
    U64 base=0;
    std::set<std::string> keys;
    for(auto& s:storages_) {
        if(!keys.insert(s.key).second) fail("UNKNOWN_ALIAS_OVERLAP",3);
        s.logical=base; s.reserved=align(s.valid,32768); base=add(base,s.reserved);
        const auto& origin=s.views.front().loaded_origin;
        if(!origin.is_null()){
            if(origin.at("logical_key")!=s.key || origin.at("checkpoint_identity")!=model_ ||
               number(origin.at("valid_bytes"))!=s.valid) fail("INVALID_LOADED_ORIGIN",2);
            auto kind=origin.at("layout");
            if(kind=="loaded_weight_bytes_v1"){
                const auto sha=origin.at("runtime_content_sha256").get<std::string>();
                if(sha.size()!=64 || sha.find_first_not_of("0123456789abcdef")!=std::string::npos ||
                   origin.at("tensor_key").get<std::string>().empty() || origin.at("transform_id").get<std::string>().empty() ||
                   !origin.contains("runtime_dtype") || !origin.contains("checkpoint_dtype")) fail("INVALID_LOADED_ORIGIN",2);
            }else if(kind!="loaded_allocation_metadata_v1") fail("INVALID_LOADED_ORIGIN",2);
            s.id=hash(origin);
        }else s.id=hash({{"canonical_key",s.key},{"layout","source_weight_bytes_v1"},{"model_sha256",model_},
                   {"source_offset",std::to_string(s.file_base)},{"valid_bytes",std::to_string(s.valid)}});
    }
    for(size_t i=0;i<storages_.size();++i) for(size_t j=0;j<i;++j) {
        auto& a=storages_[i]; auto& b=storages_[j];
        if(a.views.front().device==b.views.front().device && a.address<add(b.address,b.valid) && b.address<add(a.address,a.valid))
            a.ambiguous=b.ambiguous=true;
    }
}
Json Inventory::describe(bool bindings) const {
    Json logical=Json::array(),views=Json::array(),bound=Json::array();
    for(const auto& s:storages_) {
        const auto& root=s.views.front();
        logical.push_back({{"storage_id",s.id},{"canonical_key",s.key},{"origin",{{"model_sha256",model_},{"tensor_key",s.key},
            {"file_offset",std::to_string(s.file_base)},{"layout","source_weight_bytes_v1"}}},{"valid_bytes",std::to_string(s.valid)},{"readonly",root.readonly},
            {"logical_base",std::to_string(s.logical)},{"reservation_bytes",std::to_string(s.reserved)}});
        for(const auto& v:s.views) views.push_back({{"tensor_id",v.name},{"name",v.name},{"storage_id",s.id},
            {"offset",std::to_string(v.offset)},{"extent",std::to_string(v.extent)},{"dtype",v.dtype},
            {"shape",strings(v.shape)},{"strides_bytes",strings(v.strides)},{"contiguous",v.contiguous}});
        if(!root.loaded_origin.is_null()) logical.back()["origin"]=root.loaded_origin;
        if(bindings) bound.push_back({{"storage_id",s.id},{"binding_id",s.id+"@"+std::to_string(s.address)},
            {"generation",std::to_string(s.generation)},{"device",std::to_string(root.device)},{"device_base",std::to_string(s.address)},
            {"valid_extent",std::to_string(s.valid)},{"provenance","loaded framework tensor and CUDA pointer attributes"}});
    }
    Json layout={{"layout","stable_weight_storage_32k_v1"},{"model_sha256",model_},{"storages",logical}};
    Json result={{"schema","gpu_ra.inventory.v1"},{"model_sha256",model_},{"logical_inventory_hash",hash(layout)},{"logical",layout},{"views",views},
                 {"adapter_inventory_hash",hash({{"logical_inventory_hash",hash(layout)},{"views",views}})}};
    if(std::any_of(storages_.begin(),storages_.end(),[](const auto& s){return !s.views.front().loaded_origin.is_null();}))
        result["schema"]="gpu_ra.inventory.v2";
    if(bindings) result["bindings"]=bound;
    return result;
}
std::set<size_t> Inventory::select(const std::vector<std::string>& include,const std::vector<std::string>& exclude) const {
    auto match=[](const std::string& p,const Storage& s) {
        return matches(p,s.id) || std::any_of(s.views.begin(),s.views.end(),[&](const View& v){return matches(p,v.name);});
    };
    std::set<size_t> selected;
    for(const auto& selector:include) {
        bool hit=false;
        for(size_t i=0;i<storages_.size();++i) if(match(selector,storages_[i])) { selected.insert(i); hit=true; }
        if(!hit) fail("SCOPE_EMPTY_MATCH",2);
    }
    if(selected.empty()) fail("SCOPE_EMPTY_MATCH",2);
    for(size_t i:selected) {
        const auto& s=storages_[i];
        if(s.ambiguous) fail("UNKNOWN_ALIAS_OVERLAP",3);
        for(const auto& e:exclude) if(match(e,s)) fail("ALIAS_SELECTION_CONFLICT",2);
        for(const auto& v:s.views) {
            if(v.device!=0 || !v.readonly || !v.contiguous) fail("UNSUPPORTED_STORAGE_BINDING",3);
            if(v.generation!=s.generation) fail("STALE_GENERATION",6);
        }
    }
    return selected;
}
void admit_raw(const std::string& dtype,const std::string& capability) {
    if(dtype=="f32" && capability=="opaque") fail("UNSUPPORTED_RAW_F32_CONSUMER",3);
    if(dtype=="f32" && capability=="llama.binbcast_weight.v1") return;
    if(dtype=="f16" && (capability=="llama.getrows_weight.v1" || capability=="llama.mmvf_f16.v1" ||
                        capability=="llama.convert_f16_f32.v1")) return;
    fail("UNKNOWN_SELECTED_DISPATCH",3);
}
void admit_derived(const Derived& d,U64 generation,U64 epoch,U64 stream) {
    if(!d.produced || d.source.empty()) fail("MISSING_CONVERSION_PRODUCER",3);
    if(d.generation!=generation) fail("STALE_GENERATION",6);
    if(d.epoch!=epoch) fail("INVALID_DERIVED_EPOCH",6);
    if(d.stream!=stream && !d.ordered) fail("UNKNOWN_STREAM_DEPENDENCY",3);
}
void Epoch::consume(const std::string& id,bool completed) {
    if(!active_) return;
    if(completed) { if(ready_.insert(id).second) ++completions_; }
    else if(!ready_.count(id)) fail("MISSING_SERVICE_EVIDENCE",6);
}
Json Epoch::status() const {
    if(!active_) return {{"scope_status","NOT_ACTIVE_THIS_EPOCH"},{"parent_reads_completed","0"},{"claim_this_phase_controlled",false}};
    if(ready_.empty()) return {{"scope_status","UNEXERCISED"},{"exercise_status","NONE"},{"parent_reads_completed","0"},{"required_model_case_may_pass",false}};
    return {{"scope_status","COMPLETE_FOR_EXECUTED_SCOPE"},{"parent_reads_completed",std::to_string(completions_)}};
}
std::set<U64> row_pages(U64 offset,U64 stride,U64 bytes,U64 valid,const std::vector<U64>& rows,U64 unit) {
    std::set<U64> pages;
    if(!unit || !bytes || bytes>stride) fail("NONCANONICAL_OR_INVALID_FIELD",2);
    for(U64 row:rows) {
        const U64 begin=add(offset,multiply(row,stride)), end=add(begin,bytes);
        if(end>valid) fail("INVALID_READ_FOOTPRINT",6);
        for(U64 p=begin/unit;p<=(end-1)/unit;++p) pages.insert(p);
    }
    return pages;
}
}
