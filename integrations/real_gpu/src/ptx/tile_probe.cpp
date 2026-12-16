#include "tile_consumer.hpp"
#include "media_backend.hpp"
#include "calibration.hpp"
#include "platform_support.hpp"
#include "sha256.hpp"
#include <cuda.h>
#include <cuda_fp16.h>
#include <cuda_runtime.h>
#include <algorithm>
#include <cstring>

namespace gpu_ra {
namespace {
using J=core::Json;
using U=core::U64;
namespace fs=std::filesystem;
void check(cudaError_t e){if(e!=cudaSuccess) throw std::runtime_error(cudaGetErrorString(e));}
void assert_same(const J& a,const J& b){if(a!=b) core::fail("TILE_PLAN_MISMATCH",8);}
struct Inputs {
    const U columns,valid;
    std::vector<std::int32_t> tokens;
    std::vector<float> expected;
    std::uint16_t* data=nullptr;
    std::int32_t* indices=nullptr;
    float* output=nullptr;
    cudaStream_t stream=nullptr;
    explicit Inputs(const J& f):columns(core::number(f.at("source_shape_rows_columns").at(1))),valid(core::number(f.at("source_valid_bytes"))) {
        require(valid==2*columns*core::number(f.at("source_shape_rows_columns").at(0)),"Inconsistent short fixture bytes");
        for(const auto& i:f.at("token_row_ids")) tokens.push_back(static_cast<std::int32_t>(core::number(i)));
    }
    void allocate() {
        check(cudaSetDevice(0));check(cudaStreamCreateWithFlags(&stream,cudaStreamNonBlocking));
        // The extra allocated row is a safe sentinel for the pre-load refusal test.
        std::vector<__half> source(valid/2+columns);
        for(size_t j=0;j<source.size();++j) source[j]=__float2half(float(int(j%17)-8)/8.0f);
        for(auto t:tokens) for(U col=0;col<columns;++col) expected.push_back(__half2float(source.at(U(t)*columns+col)));
        check(cudaMalloc(&data,source.size()*sizeof(__half)));check(cudaMalloc(&indices,tokens.size()*sizeof(*indices)));
        check(cudaMalloc(&output,expected.size()*sizeof(*output)));check(cudaMemcpy(data,source.data(),source.size()*sizeof(__half),cudaMemcpyHostToDevice));
        check(cudaMemcpy(indices,tokens.data(),tokens.size()*sizeof(*indices),cudaMemcpyHostToDevice));
    }
    ~Inputs(){if(stream) cudaStreamSynchronize(stream);cudaFree(output);cudaFree(indices);cudaFree(data);if(stream) cudaStreamDestroy(stream);}
    std::string run(TileConsumer* c,const fs::path& save={}) {
        check(cudaMemsetAsync(output,0xa5,expected.size()*4,stream));check(cudaStreamSynchronize(stream));
        const auto rc=static_cast<cudaError_t>(gpu_ra_probe_getrows(data,indices,output,columns,tokens.size(),stream));
        if(c) c->rethrow();
        check(rc);check(cudaStreamSynchronize(stream));
        std::vector<float> result(expected.size());check(cudaMemcpy(result.data(),output,result.size()*4,cudaMemcpyDeviceToHost));
        if(std::memcmp(result.data(),expected.data(),result.size()*4)!=0) core::fail("NATIVE_BASELINE_UNSTABLE",7);
        if(!save.empty()) {
            std::ofstream out;out.exceptions(std::ios::badbit|std::ios::failbit);out.open(save,std::ios::binary);
            out.write(reinterpret_cast<const char*>(result.data()),result.size()*4);out.close();
        }
        return hbflab::sha256(std::string_view(reinterpret_cast<const char*>(result.data()),result.size()*4));
    }
};
}
TileProducts resolve_tile_products(const fs::path& cupti,const J& fixture) {
    const auto exe=loaded_module(),root=exe.parent_path().parent_path().parent_path();
#ifdef _WIN32
    const std::string cuda="ggml-cuda.dll",collector="gpu-ra-activity.dll";
#else
    const std::string cuda="libggml-cuda.so",collector="libgpu-ra-activity.so";
#endif
    const auto native=root/"ptx-native"/"bin"/cuda,gated=root/"result"/"bin"/cuda;
    const auto bin=exe.parent_path();const auto local=file_sha256(loaded_module(Module::cuda));
    const auto variant=std::string(GPU_RA_VARIANT);require(variant=="ptx-native" || variant=="result","Invalid short GPU variant");
    if(local!=file_sha256(variant=="ptx-native"?native:gated)) core::fail("PROFILE_IDENTITY_MISMATCH",5);
    fs::path manifest;
    for(const auto& p:fs::recursive_directory_iterator(root/"result")) {
        if(p.path().filename()=="manifest.json" && p.path().parent_path().filename()=="getrows" &&
           p.path().parent_path().parent_path().filename()=="platform-ptx") {if(!manifest.empty()) core::fail("GATE_MAP_MISMATCH",5);manifest=p.path();}
    }
    const J m=read_json(manifest);J gate;
    for(const auto& site:m.at("sites")) if(site.contains("tile_gate")) {
        if(!gate.is_null() || site.at("width")!=2) core::fail("GATE_MAP_MISMATCH",5);
        auto roles=site.at("tile_gate");
        for(const auto& arg:std::array<std::pair<const char*,U>,3>{{{"source_parameter",0},{"index_parameter",1},{"output_parameter",2}}}) {
            if(!roles.at(arg.first).is_number_unsigned() || roles.at(arg.first)!=arg.second) core::fail("GATE_MAP_MISMATCH",5);
            roles[arg.first]=std::to_string(arg.second);
        }
        gate={{"entry",site.at("entry")},{"site",std::to_string(site.at("site").get<U>())},{"width","2"},{"binding",roles}};
    }
    if(gate.is_null()) core::fail("GATE_MAP_MISMATCH",5);
    core::require_ready_only(gate.at("binding").at("policy"));
    J artifacts=J::object();
    for(const auto& tag:{"native_ptx","rewritten_ptx","cubin","object"}) {
        const auto& product=m.at("artifacts").at(tag);
        const auto h=file_sha256(fs::u8path(product.at("path").get<std::string>()));
        if(h!=product.at("sha256")) core::fail("GATE_MAP_MISMATCH",5);
        artifacts[tag]=h;
    }
    int driver=0,runtime=0;cudaDeviceProp dp{};check(cudaSetDevice(0));check(cudaGetDeviceProperties(&dp,0));
    check(cudaDriverGetVersion(&driver));check(cudaRuntimeGetVersion(&runtime));
    const char hex[]="0123456789abcdef";std::string uuid;for(unsigned char x:dp.uuid.bytes){uuid+=hex[x/16];uuid+=hex[x%16];}
    const auto* tf=std::getenv("NVIDIA_TF32_OVERRIDE");if(!tf || std::string(tf)!="0") core::fail("PROFILE_IDENTITY_MISMATCH",5);
    const auto profile=std::string("serial_getrows_tile_prefix_folded_v1");
    J id={{"schema","gpu_ra.tile_fixture_compatibility.v1"},{"fixture_sha256",core::hash(fixture)},
        {"native_cuda_sha256",file_sha256(native)},{"gated_cuda_sha256",file_sha256(gated)},{"ptx_artifacts",artifacts},{"gate_map",gate},
        {"native_probe_sha256",file_sha256(root/"ptx-native"/"bin"/exe.filename())},
        {"gated_probe_sha256",file_sha256(root/"result"/"bin"/exe.filename())},{"collector_sha256",file_sha256(bin/collector)},
        {"cupti_sha256",file_sha256(cupti)},{"cupti_api",std::to_string(profiling::header_api())},{"device_uuid",uuid},
        {"device",dp.name},{"sm",std::to_string(dp.major*10+dp.minor)},{"driver",std::to_string(driver)},
        {"runtime",std::to_string(runtime)},{"tf32","0"},{"pdl",false},{"segmentation",profile},{"arithmetic","scalar_f16_f32"}};
#ifdef _WIN32
    const char* workspace=std::getenv("CUBLAS_WORKSPACE_CONFIG");
    id["cublas_workspace_config"]=workspace ? workspace : "unset";
#endif
    return {id,gate,core::number(gate.at("site"))};
}
core::Json tile_probe(int argc,char** argv) {
    require(argc>=7 && argc<=10,"tile-plan/calibrate/run/fault CATALOG MEDIA CUPTI NEW_DIR [PLAN or TABLE] [TABLE] [HOLD]");
    const std::string cmd=argv[2];const fs::path catalog=fs::u8path(argv[3]),media=fs::u8path(argv[4]),cupti=fs::canonical(fs::u8path(argv[5])),out=fs::u8path(argv[6]);
    new_directory(out);
    const J f=read_json(catalog).at("fixtures").at("PTX_TILE_PROFILE_V1");
    const auto pair=resolve_tile_products(cupti,f);const auto compatible=core::hash(pair.identity);
    Inputs input(f);
    TileConsumer c;c.storage="fixture-embedding";c.valid=input.valid;c.schedule("1",input.columns,2*input.columns,input.tokens);
    const auto count=std::to_string(c.plan.size());assert_same(count,f.at("expected_derived").at("tiles"));
    J plan={{"schema","gpu_ra.tile_fixture_plan.v1"},{"compatibility",compatible},{"gate_map",pair.map},
            {"tiles",count},{"media_sha256",file_sha256(media)},{"status","NEEDS_CALIBRATION"}};
    if(cmd=="tile-plan") {
        require(argc==7 || argc==8,"tile-plan requires zero or one input table");
        if(argc==8) {
            const auto profile=profiling::acquire_profile(pair.identity,fs::u8path(argv[7]),{},{});
            std::vector<core::CostRow> costs;std::vector<std::string> ids;
            for(const auto& t:c.plan) ids.push_back(t.id);
            for(const auto& r:profile.at("rows")) costs.push_back({r.at("boundary"),core::number(r.at("duration_ps")),true});
            core::check_profile(compatible,profile.at("identity_sha256"),costs,ids);
            plan["status"]="READY";plan["table_sha256"]=file_sha256(fs::u8path(argv[7]));
        }
        plan["plan_sha256"]=core::hash(plan);write_json(out/"plan.json",plan);return plan;
    }
    require(argc>=8,"frozen plan required");
    auto saved=core::Json(read_json(fs::u8path(argv[7])));const auto hash=saved.at("plan_sha256");saved.erase("plan_sha256");
    if(hash!=core::hash(saved) || saved.at("compatibility")!=compatible || saved.at("gate_map")!=pair.map ||
        saved.at("media_sha256")!=plan.at("media_sha256") || saved.at("tiles")!=count) core::fail("PROFILE_IDENTITY_MISMATCH",5);
    input.allocate();c.source=input.data;
    if(cmd=="tile-calibrate") {
        require(argc==8 && saved.at("status")=="NEEDS_CALIBRATION","Expected a calibration plan");
        core::require_native_module(std::string(GPU_RA_VARIANT)!="ptx-native",true);
        const auto unsliced=input.run(nullptr,out/"unsliced.f32");
        CUcontext ctx=nullptr;require(cuCtxGetCurrent(&ctx)==CUDA_SUCCESS && ctx,"No GPU context");
        std::unique_ptr<profiling::Collector> collector;
        TileBinding binding(c);
        const auto profile=profiling::acquire_profile(pair.identity,{},out/"compute-profile.json",[&](bool sample,unsigned i) {
            c.schedule("1",input.columns,2*input.columns,input.tokens);
            if(sample && !collector) collector=std::make_unique<profiling::Collector>(cupti,file_sha256(cupti),profiling::header_api(),0,ctx);
            c.collector=sample?collector.get():nullptr;
            const auto witness=input.run(&c,(!sample?out/"sliced.f32":fs::path{}));
            assert_same(witness,unsliced);
            return J{{"collector_enabled",sample},{"index",std::to_string(i)},{"rows",c.measured},{"witness",witness}};
        });
        std::vector<U> wall;
        for(const auto& sample:profile.at("samples")) for(const auto& r:sample.at("rows")) wall.push_back(core::number(r.at("window_wall_ns")));
        std::sort(wall.begin(),wall.end());
        J result={{"status","passed"},{"rows",count},{"union_witness_sha256",unsliced},{"warmup_launches",count},
            {"formal_windows",std::to_string(wall.size())},{"total_launches",std::to_string(wall.size()+c.plan.size())},
            {"window_wall_ns",{{"min",std::to_string(wall.front())},{"median",std::to_string(wall[wall.size()/2])},
                {"p95",std::to_string(wall[(wall.size()-1)*95/100])},{"max",std::to_string(wall.back())}}},{"compatibility",compatible}};
        write_json(out/"result.json",result);return result;
    }
#ifdef GPU_RA_TILES_GATED
    require((cmd=="tile-run" || cmd=="tile-fault") && argc==10 && saved.at("status")=="READY","READY plan and matching table required");
    const auto table=fs::u8path(argv[8]);if(file_sha256(table)!=saved.at("table_sha256")) core::fail("PROFILE_IDENTITY_MISMATCH",5);
    const auto profile=profiling::acquire_profile(pair.identity,table,{},{});
    std::vector<core::CostRow> rows;for(const auto& r:profile.at("rows")) rows.push_back({r.at("boundary"),core::number(r.at("duration_ps")),true});
    const J cfg=read_json(media);
    page_service::PlatformConfig config{4,65536,2000000000};
    if(has_media_ini(cfg)) config.session_file=media.c_str();
    else config={cfg.at("pages_per_block"),cfg.at("blocks_per_bank"),cfg.at("max_events_per_batch")};
    const std::string mutation=cmd=="tile-fault"?argv[9]:"";
    const U hold=mutation.empty()?core::number(std::string(argv[9])):0;
    TileOwner owner(input.data,input.valid,0,c.storage,config,std::move(rows),pair.site,hold,true,out);
    if(cfg.contains("time") && cfg.value("data_mode",std::string("timing_only"))!="timing_only") {
        check(cudaMemsetAsync(input.data,0xa5,input.valid,input.stream));
        check(cudaStreamSynchronize(input.stream));
    }
    c.owner=&owner;TileBinding binding(c);owner.begin(1);
    const std::int32_t sentinel=static_cast<std::int32_t>(input.valid/2/input.columns);
    if(mutation=="changed_index_escapes_selected_range") c.after_arm=[&](GpuRaGetRows& call) {
        check(cudaMemcpyAsync(input.indices,&sentinel,sizeof(sentinel),cudaMemcpyHostToDevice,static_cast<cudaStream_t>(call.stream)));
    };
    else if(!mutation.empty()) owner.fixture_fault(mutation);
    const auto start=std::chrono::steady_clock::now();
    std::string witness;
    try {witness=input.run(&c,out/"controlled.f32");}
    catch(const core::Error& e) {
        auto fault=owner.fault_state();fault["error_code"]=e.code;fault["exit_code"]=std::to_string(e.exit_code);
        write_json(out/"fault.json",fault);throw;
    }
    const auto wall=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count();
    owner.end();auto result=owner.finish();
    assert_same(witness,profile.at("warmup").at("witness"));
    assert_same(result.at("tiles"),f.at("expected_derived").at("tiles"));
    if(has_media_ini(cfg)) {
        std::set<std::string> demands;
        for(const auto& t:c.plan) demands.insert(core::tile_read(t,true).key);
        assert_same(result.at("target").at("parent_reads_completed"),std::to_string(demands.size()));
        assert_same(result.at("target").at("ready_reuses"),std::to_string(c.plan.size()-demands.size()));
    }else{
        assert_same(result.at("target").at("parent_reads_completed"),f.at("expected_derived").at("first_touch_parent_reads"));
        assert_same(result.at("target").at("ready_reuses"),f.at("expected_derived").at("same_epoch_page_reuses"));
    }
    result.update(J{{"status","passed"},{"witness_sha256",witness},{"model_phase_wall_ns",std::to_string(wall)},
        {"target_valid",true},{"execution_model","serial_getrows_tile_prefix_folded_v1"},{"target_metric","gpu_activity_plus_ptx_page_service"}});
    write_json(out/"result.json",result);
    result.erase("events");result.erase("budget_prefix");return result;
#else
    core::fail("NATIVE_PROFILE_INSTRUMENTED",5);
#endif
}
}
