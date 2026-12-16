#include "scoped_graph.hpp"
#include "media_backend.hpp"
#include "cuda_weight_bindings.hpp"
#include "calibration.hpp"
#include <cuda.h>
#include <iostream>

using namespace gpu_ra;
using namespace gpu_ra::llama_adapter;
namespace {
namespace fs=std::filesystem;
struct Flags {
    std::map<std::string,std::string> values;
    Flags(int n,char** argv) {
        const std::set<std::string> keys={"--model","--case","--plan","--native-audit","--output","--compute-table","--mode",
            "--host-hold-ns","--verify-dir","--trace-scope","--trace-dir"};
        for(int i=2;i<n;i+=2) if(!keys.count(argv[i]) || i+1>=n || !values.emplace(argv[i],argv[i+1]).second) core::fail("NONCANONICAL_OR_INVALID_FIELD",2);
    }
    bool has(const std::string& key) const{return values.count(key)!=0;}
    fs::path path(const std::string& key) const {
        auto it=values.find(key);if(it==values.end()) core::fail("NONCANONICAL_OR_INVALID_FIELD",2);
        return fs::absolute(fs::u8path(it->second)).lexically_normal();
    }
    std::string get(const std::string& key,const std::string& fallback) const {
        auto it=values.find(key);return it==values.end()?fallback:it->second;
    }
};
J read(const fs::path& p){return core::parse(bytes(p));}
void check_hash(const fs::path& p,const J& expected){if(file_sha256(p)!=expected) core::fail("PROFILE_IDENTITY_MISMATCH",5);}
J sealed(const fs::path& p,const char* key){
    auto d=read(p);const auto v=d.at(key);d.erase(key);if(core::hash(d)!=v) core::fail("PLAN_IDENTITY_MISMATCH",5);return d;
}
fs::path as_path(const J& j){auto p=fs::u8path(j.get<std::string>());if(!p.is_absolute()) core::fail("NONCANONICAL_OR_INVALID_FIELD",2);return p;}
std::vector<core::CostRow> cost_rows(const J& rows) {
    std::vector<core::CostRow> costs;
    for(const auto& r:rows) costs.push_back({r.at("boundary"),core::number(r.at("duration_ps")),r.at("path")=="llama.getrows_f16_serial_tile.v1"});
    return costs;
}
J signature(const ScopedGraph& g) {
    J out=J::array();for(const auto& e:g.dispatches) out.push_back(e.at("signature"));return out;
}
J witnesses(const J& actual,const fs::path& out) {
    auto w=actual.at("witness");
    check_hash(out/"kv.bin",w.at("kv_sha256"));
    for(size_t i=0;i<w.at("logits_sha256").size();++i) check_hash(out/("logits-"+std::to_string(i)+".f32"),w.at("logits_sha256").at(i));
    return w;
}
std::vector<core::RegionBinding> bindings(const Weights& weights) {
    std::vector<core::RegionBinding> b;
    for(const auto& r:weights.layout) b.push_back({r.at("region_id"),r.at("global_base"),r.at("valid_bytes"),r.at("generation")});
    return b;
}
void validate_case(const J& d) {
    const bool tile=d.at("adapter")=="ptx";
    if(d.at("schema")!="gpu_ra.case.v1" || d.at("framework")!="llama" || d.at("execution_profile")!=(tile?"llama_f16_ptx_serial_embedding_v1":"llama_single_cuda0_v1") ||
       d.at("logical_layout")!="stable_weight_storage_32k_v1" || d.at("scope").at("phases")!=J::array({"prefill","decode"}) ||
       d.at("workload").at("epochs")!="2" || d.at("workload").at("kind")!="two_step_reference_v1") core::fail("NONCANONICAL_OR_INVALID_FIELD",2);
    core::clock_capability(d.at("access_semantics"),d.at("clock_mode"));
    if((tile && d.at("clock_mode")!="ptx_serial_tile_target_v1") || (!tile && d.at("adapter")!="region")) core::fail("UNSUPPORTED_CLOCK_COMBINATION",3);
    check_hash(as_path(d.at("workload").at("prompt_file")),d.at("workload").at("prompt_sha256"));
    check_hash(as_path(d.at("backend").at("config_file")),d.at("backend").at("sha256"));
    check_hash(as_path(d.at("collector").at("library")),d.at("collector").at("sha256"));
}
J execute(const std::string& action,const Flags& f) {
    const bool audit=action=="native-audit",planning=action=="plan",sampling=action=="calibrate",controlled=action=="run-plan";
    if(!audit && !planning && !sampling && !controlled) core::fail("NONCANONICAL_OR_INVALID_FIELD",2);
    auto needs=audit || planning?J(nullptr):sealed(f.path("--plan"),"plan_sha256");
    const J d=needs.is_null()?read(f.path("--case")):needs.at("case");
    validate_case(d);const bool tile=d.at("adapter")=="ptx";
    const auto model=as_path(d.at("model").at("path")),prompt=as_path(d.at("workload").at("prompt_file"));
    const auto media=as_path(d.at("backend").at("config_file")),cupti=as_path(d.at("collector").at("library"));
    const auto out=f.path("--output");
    if(f.has("--model") && !fs::equivalent(model,f.path("--model"))) core::fail("PLAN_IDENTITY_MISMATCH",5);
    const std::string variant=GPU_RA_VARIANT;
    if(audit || sampling || !tile) core::require_native_module(variant!="ptx-native",true);
    if(controlled && tile && variant!="result") core::fail("UNSUPPORTED_PTX_TARGET_EXECUTION",3);
    const auto info=J{{"model_sha256",d.at("model").at("sha256")},{"prompt_sha256",d.at("workload").at("prompt_sha256")},
        {"scope",d.at("scope")},{"execution_profile",d.at("execution_profile")},{"tile",tile},{"arithmetic","f32_tf32_zero"}};
    const auto pair=resolve_tile_products(cupti,info);
    if(planning) {
        new_directory(out);
        const auto audit_file=f.path("--native-audit");
        auto ref=sealed(audit_file,"audit_sha256");
        if(ref.at("scope")!=d.at("scope") || ref.at("data_identity")!=info || ref.at("module_pair")!=pair.identity ||
           ref.at("native_variant")!="ptx-native") core::fail("NATIVE_BASELINE_IDENTITY_MISMATCH",5);
        const auto refdir=audit_file.parent_path();witnesses(ref,refdir);
        J identity=pair.identity;
        identity["logical_inventory_hash"]=ref.at("inventory_hash");identity["adapter_inventory_hash"]=ref.at("adapter_inventory_hash");
        identity["native_dispatch_signatures"]=ref.at("dispatch_signatures");identity["tile_plan_sha256"]=core::hash(ref.at("tile_plan"));
        identity["input_schedule"]=ref.at("input_schedule");identity["native_witness"]=ref.at("witness");
        J plan={{"schema","gpu_ra.target_model_plan.v1"},{"case",d},{"status","NEEDS_CALIBRATION"},
            {"identity",identity},{"compatibility_sha256",core::hash(identity)},{"audit_sha256",file_sha256(audit_file)},
            {"audit",audit_file.u8string()},{"tile_plan",ref.at("tile_plan")},{"numerical_reference",ref.at("witness")}};
        if(f.has("--compute-table")) {
            const auto table=f.path("--compute-table");const auto profile=profiling::acquire_profile(identity,table,{},{});
            if(profile.at("warmup").at("witness").at("numerics")!=ref.at("witness")) core::fail("NATIVE_BASELINE_UNSTABLE",7);
            plan["table_sha256"]=file_sha256(table);plan["status"]="READY";
        }
        plan["plan_sha256"]=core::hash(plan);write_json(out/"plan.json",plan);
        return {{"status",plan.at("status")},{"plan_sha256",plan.at("plan_sha256")},{"compatibility",plan.at("compatibility_sha256")}};
    }
    if(!audit) {
        check_hash(as_path(needs.at("audit")),needs.at("audit_sha256"));
        if(core::hash(needs.at("identity"))!=needs.at("compatibility_sha256")) core::fail("PLAN_IDENTITY_MISMATCH",5);
        for(auto it=pair.identity.begin();it!=pair.identity.end();++it)
            if(needs.at("identity").at(it.key())!=it.value()) {
                std::cerr<<"Frozen execution identity differs at "<<it.key()<<": expected="<<needs.at("identity").at(it.key())
                         <<" actual="<<it.value()<<'\n';
                core::fail("PROFILE_IDENTITY_MISMATCH",5);
            }
        if(sampling && needs.at("status")!="NEEDS_CALIBRATION") core::fail("PROFILE_IDENTITY_MISMATCH",5);
        if(controlled) {
            if(needs.at("status")!="READY") core::fail("NEEDS_CALIBRATION",3);
            check_hash(f.path("--compute-table"),needs.at("table_sha256"));
        }
    }
    Arguments args;args.case_definition=d;args.model=model;args.prompt=bytes(prompt);args.maximum=2;args.media=media;args.native=!controlled;
    if(!audit) args.expected_numerics=needs.at("numerical_reference");
    args.mode=f.get("--mode","result");args.output=out;args.verify=f.has("--verify-dir")?f.path("--verify-dir"):out;
    if(args.mode!="result" && args.mode!="record") core::fail("NONCANONICAL_OR_INVALID_FIELD",2);
    Model m(args,tile?"ptx-serial-tile":"region");
    auto inv=m.weights->inventory->inventory.describe(true);
    if(!audit && (needs.at("identity").at("logical_inventory_hash")!=inv.at("logical_inventory_hash") ||
       needs.at("identity").at("adapter_inventory_hash")!=inv.at("adapter_inventory_hash"))) core::fail("PLAN_IDENTITY_MISMATCH",5);
    if(audit) {
        ScopedGraph graph(m,tile,true,false,nullptr,nullptr);
        const auto actual=graph.run(args,true);
        J schedule=J::array();
        for(auto id:m.ids) schedule.push_back(std::to_string(id));
        J result={{"schema","gpu_ra.model_native_audit.v1"},{"data_identity",info},{"scope",d.at("scope")},{"native_variant",variant},
            {"module_pair",pair.identity},{"inventory_hash",inv.at("logical_inventory_hash")},{"adapter_inventory_hash",inv.at("adapter_inventory_hash")},
            {"dispatch_signatures",signature(graph)},{"input_schedule",J::array({schedule,J::array({actual.at("witness").at("tokens").at(0)})})},
            {"tile_plan",graph.geometries},{"witness",witnesses(actual,args.verify)},{"required_storages",graph.readsets}};
        write_json(out/"dispatch.json",graph.dispatches);write_json(out/"inventory.json",inv);
        result["audit_sha256"]=core::hash(result);write_json(out/"audit.json",result);
        return {{"status","passed"},{"audit_sha256",result.at("audit_sha256")},{"witness",actual.at("witness")},{"epochs",actual.at("epochs")}};
    }
    CUcontext context=nullptr;require(cuCtxGetCurrent(&context)==CUDA_SUCCESS && context,"CUDA context unavailable");
    std::unique_ptr<profiling::Collector> collector;
    auto start_collector=[&]{if(!collector) collector=std::make_unique<profiling::Collector>(cupti,file_sha256(cupti),profiling::header_api(),0,context);};
    if(sampling) {
        const auto profile=profiling::acquire_profile(needs.at("identity"),{},out/"compute-profile.json",[&](bool collect,unsigned pass) {
            if(collect) start_collector();
            ScopedGraph graph(m,tile,false,false,collect?collector.get():nullptr,nullptr);
            J actual;
            try {actual=graph.run(args,!collect);}
            catch(...) {std::cerr<<"Native calibration pass "<<pass<<" collector="<<collect<<'\n';throw;}
            if(actual.at("witness")!=needs.at("numerical_reference")) core::fail("NATIVE_BASELINE_UNSTABLE",7);
            if(graph.geometries!=needs.at("tile_plan")) core::fail("TILE_PLAN_MISMATCH",8);
            return J{{"collector_enabled",collect},{"index",std::to_string(pass)},{"rows",graph.rows},
                {"witness",{{"numerics",actual.at("witness")},{"dispatch",signature(graph)}}}};
        });
        J report={{"status","passed"},{"rows",std::to_string(profile.at("rows").size())},{"samples","3"},
            {"table_sha256",file_sha256(out/"compute-profile.json")},{"compatibility",profile.at("identity_sha256")}};
        if(tile) {
            std::vector<U> wall;
            for(const auto& sample:profile.at("samples")) for(const auto& row:sample.at("rows"))
                if(row.at("path")=="llama.getrows_f16_serial_tile.v1") wall.push_back(core::number(row.at("window_wall_ns")));
            U planned=0;for(const auto& epoch:needs.at("tile_plan")) planned=core::add(planned,epoch.at("tiles").size());
            if(!planned || wall.size()!=3*planned) core::fail("PROFILE_BOUNDARY_MISMATCH",8);
            std::sort(wall.begin(),wall.end());
            report["tile_budget"]={{"warmup_tiles",std::to_string(planned)},{"formal_windows",std::to_string(wall.size())},
                {"total_launches",std::to_string(4*planned)},{"median_window_wall_ns",std::to_string(wall[wall.size()/2])},
                {"p95_window_wall_ns",std::to_string(wall[(wall.size()-1)*95/100])}};
        }
        write_json(out/"calibration.json",report);return report;
    }
    const auto profile=profiling::acquire_profile(needs.at("identity"),f.path("--compute-table"),{},{});
    auto costs=cost_rows(profile.at("rows"));const U hold=core::number(f.get("--host-hold-ns","0"));
    core::TraceOptions trace;
    trace.run=std::getenv("GPU_RA_RUN_ID")?std::getenv("GPU_RA_RUN_ID"):"local";
    trace.header={{"compute_compatibility_hash",needs.at("compatibility_sha256")},{"compute_table_sha256",needs.at("table_sha256")},
        {"native_witness",needs.at("numerical_reference")},{"logical_inventory_hash",inv.at("logical_inventory_hash")},
        {"model_sha256",d.at("model").at("sha256")},{"scope",d.at("scope")},{"tile_plan",needs.at("tile_plan")}};
    if(args.mode=="record") {
        if(f.get("--trace-scope","")!=(tile?"target":"media") || !f.has("--trace-dir")) core::fail("NONCANONICAL_OR_INVALID_FIELD",2);
        trace.directory=f.path("--trace-dir");
    }else if(f.has("--trace-dir") || f.has("--trace-scope")) core::fail("NONCANONICAL_OR_INVALID_FIELD",2);
    std::unique_ptr<core::RegionSession> region;
    TileOwner* target=nullptr;
#ifdef GPU_RA_TILES_GATED
    std::unique_ptr<TileOwner> gated;
    if(tile) {
        const auto cfg=read(media);
        page_service::PlatformConfig c{4,65536,2000000000};
        if(has_media_ini(cfg)) c.session_file=media.c_str();
        else c={cfg.at("pages_per_block"),cfg.at("blocks_per_bank"),cfg.at("max_events_per_batch")};
        const auto& s=m.weights->inventory->inventory.storages().at(*m.weights->selected.begin());
        gated=std::make_unique<TileOwner>(reinterpret_cast<const void*>(s.address),s.valid,s.logical,s.id,c,std::move(costs),pair.site,hold,false,out,trace);
        target=gated.get();
    }
#endif
    std::unique_ptr<CudaWeightBindings> external;
    if(!tile) {
        auto settings=platform_media(media);
        core::DeliverWeights deliver;
        if(settings && settings->data_mode!="timing_only") {
            std::vector<CudaWeightBindings::Binding> images;
            for(const auto& id:m.weights->selected) {
                const auto& s=m.weights->inventory->inventory.storages().at(id);
                images.push_back({s.id,s.address,s.valid});
            }
            external=std::make_unique<CudaWeightBindings>(*settings,images);
            deliver=[&](const std::string& id,U at,U bytes){external->deliver(id,at,bytes);};
        }
        region=std::make_unique<core::RegionSession>(media,bindings(*m.weights),std::move(costs),hold,trace,
                                                    settings?&*settings:nullptr,std::move(deliver));
    }
    start_collector();
    ScopedGraph graph(m,tile,false,true,collector.get(),&profile.at("rows"),region.get(),target);
    const auto actual=graph.run(args,true);
    const auto& reference=profile.at("warmup").at("witness");
    if(witnesses(actual,args.verify)!=reference.at("numerics") || actual.at("witness")!=needs.at("numerical_reference")) core::fail("LOGITS_OR_TOKEN_MISMATCH",7);
    if(signature(graph)!=reference.at("dispatch") || graph.geometries!=needs.at("tile_plan")) core::fail("DISPATCH_SIGNATURE_MISMATCH",6);
    auto result=J{{"status","passed"},{"epochs",actual.at("epochs")},{"witness",actual.at("witness")},{"dispatch_signatures",signature(graph)},
        {"scope_status","COMPLETE_FOR_EXECUTED_SCOPE"},{"required_exercised","ALL_REQUIRED"},{"table_sha256",needs.at("table_sha256")},
        {"profile_cursor",std::to_string(graph.cursor)},{"mode",args.mode},{"clock_mode",d.at("clock_mode")},{"target_valid",true}};
    if(region) result["execution"]=region->finish();
    if(external) result["data_delivery"]=external->statistics();
#ifdef GPU_RA_TILES_GATED
    if(target) {
        auto measured=target->finish();
        std::map<std::string,std::set<std::string>> expected_pages,actual_pages;
        U ntiles=0;
        for(const auto& phase:needs.at("tile_plan")) {
            const auto e=phase.at("epoch").get<std::string>(),s=phase.at("storage").get<std::string>();
            for(const auto& t:phase.at("tiles")) {
                auto key=s+"/"+t.at("generation").get<std::string>()+"/"+t.at("page").get<std::string>();
                if(measured.contains("media_statistics")) key+="/"+t.at("offset").get<std::string>()+"/"+std::to_string(2*core::number(t.at("n")));
                expected_pages[e].insert(key);
                ++ntiles;
            }
        }
        actual_pages=measured.at("served_pages_by_epoch").get<decltype(actual_pages)>();
        if(actual_pages!=expected_pages || core::number(measured.at("tiles"))!=ntiles) core::fail("MISSING_SERVICE_EVIDENCE",6);
        auto& t=measured["target"];t.update(J{{"valid",true},{"target_gpu_media_time_ps",t.at("elapsed_ps")},
            {"compute_activity_ps",t.at("compute_ps")},{"target_native_reference_ps",t.at("compute_ps")},{"target_media_effect_ps",t.at("exposed_media_wait_ps")},
            {"metric","gpu_activity_plus_ptx_page_service"},{"prediction_scope","controlled_partition_only"},
            {"compute_placement_policy","prefix_folded_to_tile_entry_v1"},{"execution_model","serial_getrows_tile_prefix_folded_v1"}});
        measured["verified_pages_by_epoch"]=actual_pages;result["execution"]=std::move(measured);
    }
#endif
    write_json(out/"dispatch.json",graph.dispatches);write_json(out/"result.json",result);
    auto compact=result;
    compact["execution"].erase("events");compact["execution"].erase("budget_prefix");compact["execution"].erase("consumers");
    return compact;
}
}
static int command_main(int argc,char** argv) try {
    require(argc>=2,"Scoped model action required");
    if(std::string(argv[1])=="capabilities"){
        J result={{"method","scoped-model"},{"variant",GPU_RA_VARIANT},{"clocks",{"serialized_target_v1","ptx_serial_tile_target_v1"}}};
#ifdef _WIN32
        result["loaded_modules"]=loaded_windows_modules();
#endif
        std::cout<<result.dump()<<'\n';return 0;
    }
    std::cout<<execute(argv[1],Flags(argc,argv)).dump()<<'\n';return 0;
}catch(const core::Error& err){std::cerr<<J({{"status","failed"},{"error_code",err.code},{"error_category",err.category},{"exit_code",std::to_string(err.exit_code)}}).dump()<<'\n';return err.exit_code;}
catch(const std::exception& ex){std::cerr<<J({{"status","failed"},{"error",ex.what()}}).dump()<<'\n';return 1;}

#ifdef _WIN32
int wmain(int argc,wchar_t** args) {return gpu_ra::windows_main(argc,args,command_main);}
#else
int main(int argc,char** argv) {return command_main(argc,argv);}
#endif
