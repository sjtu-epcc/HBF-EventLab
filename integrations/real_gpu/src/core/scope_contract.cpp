#include "scope_commands.hpp"
#include <limits>

namespace gpu_ra::llama_adapter {
namespace {
using core::U64;
using J=core::Json;
core::View view(const std::string& name,U64 address,U64 bytes,U64 source) {
    core::View v;
    v.name=name; v.dtype="f16"; v.device_base=address; v.root_bytes=v.extent=bytes;
    v.file_base=source; v.shape={bytes/2}; v.strides={2}; v.generation=1; return v;
}
J fixture(const std::string& id,const J& f) {
    auto a=view("a",0x10000,4096,0),b=view("b",0x12000,4096,8192);
    auto alias=a; alias.name="a_alias"; alias.root_key=a.name;
    core::Inventory inventory("fixture",{a,b});
    const auto select_one=[](const core::Inventory& inv,const std::vector<std::string>& s) {
        return inv.storages().at(*inv.select(s).begin());
    };
    if(id=="S01") {
        std::vector<core::View> views;
        for(const auto& row:f.at("views")) {
            const auto off=core::number(row.at("allocation_offset_bytes"));
            views.push_back(view(row.at("name"),core::add(0x10000,off),core::number(row.at("valid_bytes")),off));
        }
        core::Inventory inv("fixture",views);
        return {{"logical_storage_count",std::to_string(inv.storages().size())},
                {"selected_storage_count",std::to_string(inv.select(f.at("include").get<std::vector<std::string>>()).size())}};
    }
    if(id=="S02") {
        core::Inventory inv("fixture",{a,alias});
        const auto ids=inv.select({"a","a_alias"}); U64 bytes=0;
        for(auto i:ids) bytes=core::add(bytes,inv.storages().at(i).valid);
        return {{"selected_storage_count",std::to_string(ids.size())},{"selected_valid_bytes",std::to_string(bytes)}};
    }
    if(id=="S03" || id=="S04") {
        alias.offset=id=="S03"?core::number(f.at("view_offset_bytes")):128;
        alias.extent=id=="S03"?core::number(f.at("view_extent_bytes")):64; alias.shape={alias.extent/2};
        const core::Inventory inv("fixture",{alias,a});
        if(id=="S04") { inv.select({alias.name},{a.name}); return nullptr; }
        const auto s=select_one(inv,{alias.name});
        return {{"effective_selected_valid_bytes",std::to_string(s.valid)},{"reason",s.views.size()==2?"ALIAS_STORAGE_CLOSURE":"NONE"}};
    }
    if(id=="S05") { b.device_base=a.device_base+2048; core::Inventory("fixture",{a,b}).select({"a"});return nullptr; }
    if(id=="S06") {
        b.root_bytes=b.extent=core::number(f.at("storage_valid_bytes").at(1)); b.shape={b.extent/2};
        core::Inventory inv("fixture",{b,a}); J bases=J::object(); bool changed=false;
        for(const auto& sel:f.at("selectors")) for(auto index:inv.select(sel.get<std::vector<std::string>>())) {
            const auto& s=inv.storages().at(index); const auto base=std::to_string(s.logical);
            if(bases.contains(s.key) && bases.at(s.key)!=base) changed=true;
            bases[s.key]=base;
        }
        return {{"bases_by_key",bases},{"selector_changes_addresses",changed}};
    }
    if(id=="S07") { inventory.select({"absent*"});return nullptr; }
    if(id=="S08" || id=="S09") return core::Epoch(id=="S08").status();
    if(id=="S10") {
        J by_epoch=J::array();U64 total=0;
        for(const auto& count:f.at("consumer_counts_by_epoch")) {
            core::Epoch e(true);
            for(U64 i=0;i<core::number(count);++i) e.consume("a",i==0);
            total=core::add(total,e.parents());by_epoch.push_back(std::to_string(e.parents()));
        }
        return {{"parent_reads_completed_by_epoch",by_epoch},{"total_parent_reads_completed",std::to_string(total)}};
    }
    if(id=="S11") {core::Epoch(true).consume("a",false);return nullptr;}
    core::Derived d{"a",1,1,1,true,false};
    if(id=="S12") {core::admit_derived(d,2,1,1);return nullptr;}
    if(id=="S13") {d.produced=false;core::admit_derived(d,1,1,1);return nullptr;}
    if(id=="S14") {core::admit_derived(d,1,2,1);return nullptr;}
    if(id=="S15") {core::admit_derived(d,1,1,2);return nullptr;}
    if(id=="S16") {core::admit_raw("f32","opaque");return nullptr;}
    if(id=="S17") {
        core::Epoch e(true);e.consume("a",true); const auto before=e.parents();
        core::admit_derived(d,1,1,1);e.consume("a",false);
        d.ordered=true;core::admit_derived(d,1,1,2);
        return {{"derived_ready_allowed",true},{"duplicate_source_service_for_derived_consumer",e.parents()!=before}};
    }
    if(id=="S18") {
        const auto invalid=[](auto action) {
            try { action(); }
            catch(const core::Error& err) { if(err.code=="NONCANONICAL_OR_INVALID_FIELD" && err.exit_code==2) return; throw; }
            core::fail("INVALID_FIXTURE_ACCEPTED",6);
        };
        invalid([]{core::number("-1");});invalid([]{core::number("01");});
        invalid([]{core::number("18446744073709551616");});invalid([]{core::parse(R"({"x":"1","x":"2"})");});
        invalid([]{core::parse(R"("\ud800")");});invalid([]{core::align(std::numeric_limits<U64>::max(),32768);});
        a.strides={std::numeric_limits<U64>::max()};
        // The final subcase returns the actual exception from shape/stride validation.
        core::Inventory invalid_shape("fixture",{a});return nullptr;
    }
    core::fail("UNKNOWN_SCOPE_FIXTURE",2);
}
}
Json scope_contract(const fs::path& catalog) {
    const auto suite=read_json(catalog).at("fixtures").at("SCOPE_V1");
    Json rows=Json::array(); std::set<std::string> ids;
    for(const auto& f:suite.at("fixtures")) {
        const auto id=f.at("id").get<std::string>();
        if(!ids.insert(id.substr(0,3)).second) core::fail("DUPLICATE_SCOPE_FIXTURE",2);
        J actual;
        try {actual=fixture(id.substr(0,3),f);}
        catch(const core::Error& err) {actual={{"error_code",err.code},{"error_category",err.category},{"exit_code",std::to_string(err.exit_code)}};}
        J expected=f.at("expected");
        if(actual!=expected) throw std::runtime_error(id+" observed "+actual.dump()+" expected "+expected.dump());
        rows.push_back({{"id",id},{"observed",actual}});
    }
    if(rows.size()!=18) core::fail("INCOMPLETE_SCOPE_FIXTURES",9);
    return {{"status","passed"},{"executed",rows.size()},{"fixtures",rows}};
}
}
