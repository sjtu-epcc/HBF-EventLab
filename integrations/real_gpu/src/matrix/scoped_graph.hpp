#pragma once
#include "dispatch.hpp"
#include "model.hpp"
#include "region_session.hpp"
#include "tile_consumer.hpp"
#include <chrono>
#include <iostream>

namespace gpu_ra::llama_adapter {
using J=core::Json;
using U=core::U64;
struct ScopedGraph {
    Model& model;
    bool tiled,audit_only,controlled;
    profiling::Collector* collector;
    const J* frozen;
    core::RegionSession* region;
    TileOwner* target;
    TileConsumer tile;
    std::unique_ptr<TileBinding> binding;
    Dispatch dispatch;
    int step=-1;
    U ordinal=0,cursor=0,region_ticket=0;
    bool selected_getrows=false,entered=false,window=false;
    std::string node_name;
    J rows=J::array(),dispatches=J::array(),geometries=J::array(),readsets=J::array();
    std::set<std::string> selected,seen;
    std::vector<std::int32_t> input;
    std::exception_ptr failure;
    ScopedGraph(Model& m,bool tile_mode,bool audit,bool control,profiling::Collector* prof,const J* table,
                core::RegionSession* reg=nullptr,TileOwner* tgt=nullptr):
        model(m),tiled(tile_mode),audit_only(audit),controlled(control),collector(prof),frozen(table),region(reg),target(tgt),
        dispatch(m.weights->inventory->inventory,m.weights->selected,!control,tile_mode,
                 reg?std::function<bool(const std::string&)>([reg](const auto& id){return reg->permitted(id);}):std::function<bool(const std::string&)>{}) {
        for(const auto& l:m.weights->layout) selected.insert(l.at("region_id").get<std::string>());
        if(tiled && !audit_only) {
            const auto& inv=m.weights->inventory->inventory;
            if(m.weights->selected.size()!=1) core::fail("CLOCK_SCOPE_UNSUPPORTED",3);
            const auto& s=inv.storages().at(*m.weights->selected.begin());
            tile.source=reinterpret_cast<const void*>(s.address);tile.valid=s.valid;tile.storage=s.id;tile.generation=s.generation;
            tile.collector=controlled?nullptr:collector;tile.owner=target;
            tile.enter=[this] {if(!selected_getrows || entered) core::fail("UNSUPPORTED_PTX_TARGET_EXECUTION",3);
                close("getrows-prefix",node_name);entered=true;};
            tile.leave=[this] {
                if(!entered) core::fail("TILE_LIFECYCLE_MISMATCH",8);
                if(controlled) {
                    for(const auto& t:tile.plan) {
                        if(cursor>=frozen->size() || frozen->at(cursor).at("boundary")!=t.id ||
                           frozen->at(cursor).at("path")!="llama.getrows_f16_serial_tile.v1") core::fail("PROFILE_BOUNDARY_MISMATCH",8);
                        ++cursor;
                    }
                }else for(const auto& r:tile.measured) rows.push_back(r);
                open();
            };
            binding=std::make_unique<TileBinding>(tile);
        }
    }
    void open() {
        if(window) core::fail("PROFILE_WINDOW_OVERLAP",6);
        if(collector) collector->begin();
        window=true;
    }
    void close(const std::string& type,const std::string& path) {
        if(!window) core::fail("PROFILE_BOUNDARY_MISMATCH",8);
        cuda_check(cudaDeviceSynchronize());
        const auto activity=collector?collector->end_after_framework_sync():profiling::ActivityWindow{};
        window=false;
        const auto id=std::to_string(step+1)+"/"+type+"/"+std::to_string(ordinal);
        if(controlled) {
            if(!frozen || cursor>=frozen->size()) core::fail("PROFILE_BOUNDARY_MISMATCH",8);
            const auto& r=frozen->at(cursor++);
            if(r.at("boundary")!=id || r.at("path")!=path || r.at("activity_present")!=(activity.count!=0) ||
               r.at("gpu_path_sha256")!=activity.path_sha256) {
                std::cerr<<"Frozen graph boundary mismatch at "<<id<<" ("<<path<<"), native="<<r.dump()
                         <<" observed_records="<<activity.count<<" observed_gpu_path_sha256="<<activity.path_sha256<<'\n';
                core::fail("PROFILE_BOUNDARY_MISMATCH",8);
            }
            if(region) region->compute(id);
#ifdef GPU_RA_TILES_GATED
            if(target) target->compute(id);
#endif
        }else {
            rows.push_back({{"boundary",id},{"path",path},{"records",std::to_string(activity.count)},{"duration_ps",std::to_string(activity.union_ps)}});
            if(collector) rows.back()["gpu_path_sha256"]=activity.path_sha256;
        }
    }
    void phase(int i,bool begin) {
        if(begin) {
            step=i;ordinal=0;seen.clear();dispatch.begin(i);
            if(region) region->begin(U(i+1));
#ifdef GPU_RA_TILES_GATED
            if(target) target->begin(U(i+1));
#endif
            cuda_check(cudaDeviceSynchronize());open();
        }else {
            if(failure) std::rethrow_exception(failure);
            tile.rethrow();
            close("tail","");if(region_ticket) core::fail("PENDING_REQUESTS_REMAIN",6);
            auto d=dispatch.complete();
            if(!d.at("error").is_null()) core::fail(d.at("error").at("error_code"),int(core::number(d.at("error").at("exit_code"))));
            if(seen!=selected || d.at("synchronized_storages").get<std::set<std::string>>()!=selected) core::fail("UNEXERCISED_REQUIRED_STORAGE",6);
            dispatches.push_back(d);readsets.push_back(seen);
            if(region) region->end();
#ifdef GPU_RA_TILES_GATED
            if(target) target->end();
#endif
            step=-1;
        }
    }
    bool node(ggml_tensor* t,bool ask) {
        if(ask && t->op==GGML_OP_MUL_MAT) ggml_mul_mat_set_prec(t,GGML_PREC_F32);
        if(step<0) return false;
        if(ask) {
            ++ordinal;node_name=std::string(ggml_op_name(t->op))+"/"+ggml_get_name(t);
            close("gap",node_name);selected_getrows=false;entered=false;
            std::vector<std::string> ids;
            for(int n=0;n<GGML_MAX_SRC;++n) {
                const auto it=model.weights->index.find(t->src[n]);if(it==model.weights->index.end()) continue;
                const auto& r=model.weights->layout.at(it->second);const std::string id=r.at("region_id");
                if(t->op==GGML_OP_RESHAPE || t->op==GGML_OP_VIEW || t->op==GGML_OP_PERMUTE || t->op==GGML_OP_TRANSPOSE || t->op==GGML_OP_NONE) continue;
                if(tiled) {
                    auto* w=t->src[n];
                    core::require_serial_execution(n==0 && t->op==GGML_OP_GET_ROWS && w->type==GGML_TYPE_F16 && t->type==GGML_TYPE_F32 &&
                        t->src[1] && t->src[1]->type==GGML_TYPE_I32 && t->src[1]->nb[0]==4 && ggml_is_contiguous(w) &&
                        ggml_is_contiguous(t) && ggml_is_contiguous(t->src[1]) && ggml_nelements(t->src[1])==int64_t(input.size()),true,true,true);
                    const auto cols=U(w->ne[0]),stride=U(w->nb[1]);
                    auto tiles=core::embedding_tiles(id,cols,stride,r.at("valid_bytes").get<U>(),r.at("generation").get<U>(),std::vector<U>(input.begin(),input.end()));
                    J geometry={{"epoch",std::to_string(step+1)},{"node",node_name},{"storage",id},{"columns",std::to_string(cols)},
                        {"row_stride",std::to_string(stride)},{"valid_bytes",std::to_string(ggml_nbytes(w))},{"tiles",J::array()}};
                    for(const auto& k:tiles) geometry["tiles"].push_back({{"id",std::to_string(step+1)+"/"+k.id},{"t",std::to_string(k.token)},
                        {"c",std::to_string(k.first)},{"n",std::to_string(k.lanes)},{"offset",std::to_string(k.offset)},
                        {"page",std::to_string(k.page)},{"generation",std::to_string(k.generation)}});
                    geometries.push_back(std::move(geometry));
                    if(!audit_only) tile.schedule(std::to_string(step+1),cols,stride,input);
                    selected_getrows=true;
                }
                if(std::find(ids.begin(),ids.end(),id)==ids.end()) ids.push_back(id);
                seen.insert(id);
            }
            if(region && !ids.empty()) region_ticket=region->admit(std::to_string(step+1)+"/"+std::to_string(ordinal)+"/"+node_name,ids);
#ifdef GPU_RA_TILES_GATED
            if(target && selected_getrows) target->consumer(std::to_string(step+1)+"/"+std::to_string(ordinal)+"/"+node_name,true);
#endif
            open();
        }else {
            if(selected_getrows && !audit_only && !entered) core::fail("MISSING_SERVICE_EVIDENCE",6);
            close(selected_getrows && !audit_only?"getrows-suffix":"node",node_name);
            if(region_ticket) {region->complete(region_ticket);region_ticket=0;}
#ifdef GPU_RA_TILES_GATED
            if(target && selected_getrows) target->consumer("",false);
#endif
            open();
        }
        return true;
    }
    static bool callback(ggml_tensor* t,bool ask,void* ptr) noexcept {
        auto& g=*static_cast<ScopedGraph*>(ptr);
        if(g.failure) return false;
        try {return g.node(t,ask);} catch(...) {g.failure=std::current_exception();return false;}
    }
    J run(Arguments& args,bool write_witness) {
        args.schedule=[this](int,const std::vector<llama_token>& ids){input.assign(ids.begin(),ids.end());};
        J actual;
        try {actual=model.generate(callback,this,[this](int i,bool begin){phase(i,begin);},write_witness);}
        catch(...) {
            if(failure) std::rethrow_exception(failure);
            tile.rethrow();
            if(!dispatch.error().is_null()) core::fail(dispatch.error().at("error_code"),int(core::number(dispatch.error().at("exit_code"))));
            throw;
        }
        args.schedule={};
        if(controlled && cursor!=frozen->size()) core::fail("PROFILE_BOUNDARY_MISMATCH",8);
        return actual;
    }
};
}
