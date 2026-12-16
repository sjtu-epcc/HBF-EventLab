#include "scope_commands.hpp"
#include "ggml-backend.h"
#include <memory>

namespace gpu_ra::llama_adapter {
Arguments arguments(int argc,char** argv,const std::set<std::string>& keys) {
    Arguments result;
    for(int i=2;i<argc;i+=2) {
        const std::string k=argv[i];
        if(!keys.count(k) || i+1>=argc || !result.emplace(k,fs::u8path(argv[i+1])).second)
            core::fail("NONCANONICAL_OR_INVALID_FIELD",2);
    }
    if(result.size()!=keys.size()) core::fail("NONCANONICAL_OR_INVALID_FIELD",2);
    return result;
}
core::Json scope(const fs::path& catalog,const std::string& id) {
    const auto all=read_json(catalog);
    if(!all.at("scopes").contains(id)) core::fail("SCOPE_EMPTY_MATCH",2);
    return all.at("scopes").at(id);
}
std::set<size_t> select(const core::Inventory& inv,const core::Json& sel) {
    return inv.select(sel.at("include_names").get<std::vector<std::string>>(),
                      sel.at("exclude_names").get<std::vector<std::string>>());
}
Json inventory_command(int argc,char** argv) {
    const auto a=arguments(argc,argv,{"--model","--output"});
    const auto& model_path=a.at("--model");
    new_directory(a.at("--output"));
    llama_backend_init();
    auto params=llama_model_default_params();
    params.n_gpu_layers=999; params.split_mode=LLAMA_SPLIT_MODE_NONE; params.main_gpu=0;
    auto* gpu=ggml_backend_dev_by_type(GGML_BACKEND_DEVICE_TYPE_GPU);
    require(gpu,"CUDA device unavailable");
    llama_model_tensor_buft_override overrides[]={{"^token_embd\\.weight$",ggml_backend_dev_buffer_type(gpu)},{nullptr,nullptr}};
    params.tensor_buft_overrides=overrides;
    std::unique_ptr<llama_model,decltype(&llama_model_free)> model(
        llama_model_load_from_file(model_path.u8string().c_str(),params),llama_model_free);
    require(bool(model),"model load failed");
    const auto inv=enumerate(model.get(),model_path,file_sha256(model_path));
    auto result=inv.inventory.describe(true);
    write_json(a.at("--output")/"inventory.json",result);
    return {{"model_sha256",inv.inventory.model()},{"logical_inventory_hash",result.at("logical_inventory_hash")},
        {"adapter_inventory_hash",result.at("adapter_inventory_hash")},{"storages",inv.inventory.storages().size()},
        {"runtime_weights",inv.tensors.size()},{"inventory_sha256",file_sha256(a.at("--output")/"inventory.json")}};
}
Json plan_command(int argc,char** argv) {
    const auto a=arguments(argc,argv,{"--inventory","--native","--catalog","--scope-id","--output"});
    const auto inv=read_json(a.at("--inventory"));
    const auto native=read_json(a.at("--native")/"result.json");
    const auto selection=scope(a.at("--catalog"),a.at("--scope-id").u8string());
    const auto& effective=native.at("effective");
    if(native.at("status")!="passed" || native.at("epochs").size()!=2 ||
       effective.at("variant")!="ptx-native" || effective.at("tf32_before_cuda")!="0" || effective.at("eventlab_enabled")!=false ||
       inv.at("adapter_inventory_hash")!=effective.at("adapter_inventory_hash") || inv.at("logical_inventory_hash")!=effective.at("logical_inventory_hash") ||
       effective.at("scope_hash")!=core::hash(selection)) core::fail("NATIVE_BASELINE_IDENTITY_MISMATCH",5);
    core::Json signatures=core::Json::array(),witness=core::Json::object();
    for(const auto& epoch:native.at("epochs")) {
        const auto& audit=epoch.at("dispatch");
        if(!audit.at("error").is_null() || audit.at("hook_mode")!="native_passthrough") core::fail("UNKNOWN_SELECTED_DISPATCH",3);
        std::set<std::string> actual;
        for(const auto& e:audit.at("events")) {
            const auto kind=e.at("kind").get<std::string>(),path=e.at("path").get<std::string>();
            if(kind=="launch" && (path!="llama.convert_f16_f32.v1" && path!="llama.mmvf_f16.v1" &&
               path!="llama.binbcast_weight.v1" && path!="llama.getrows_weight.v1")) core::fail("UNKNOWN_SELECTED_DISPATCH",3);
            if(kind=="copy" || (kind=="route" && path!="CUDA0")) core::fail("UNKNOWN_SELECTED_DISPATCH",3);
            if(kind=="launch") actual.insert(e.at("storage").get<std::string>());
        }
        if(actual!=effective.at("selected_storage_ids").get<std::set<std::string>>()) core::fail("UNEXERCISED_REQUIRED_STORAGE",6);
        signatures.push_back(audit.at("signature").get<std::string>());
    }
    for(const char* name:{"logits-0.f32","logits-1.f32","kv.bin"}) witness[name]=file_sha256(a.at("--native")/name);
    core::Json tokens=core::Json::array();
    for(const auto& t:native.at("tokens")) tokens.push_back(std::to_string(t.get<int>()));
    core::Json plan={{"schema","gpu_ra.scope_plan.v1"},{"status","READY"},{"clock","live_ptx_wall"},
      {"access_semantics","page_first_touch_per_epoch_v1"},{"scope",selection},{"scope_hash",core::hash(selection)},
      {"scope_id",a.at("--scope-id").u8string()},{"scope_reason","ALIAS_STORAGE_CLOSURE"},
      {"model_sha256",effective.at("model_sha256")},{"prompt_sha256",effective.at("prompt_sha256")},
      {"logical_inventory_hash",inv.at("logical_inventory_hash")},{"adapter_inventory_hash",inv.at("adapter_inventory_hash")},
      {"selected_storage_ids",effective.at("selected_storage_ids")},{"dispatch_signatures",signatures},{"reference",witness},
      {"reference_tokens",tokens},{"native_cuda_sha256",effective.at("ggml_cuda_sha256")},
      {"native_result_sha256",file_sha256(a.at("--native")/"result.json")}};
    plan["plan_sha256"]=core::hash(plan);
    new_directory(a.at("--output")); write_json(a.at("--output")/"plan.json",plan);
    return plan;
}
}
