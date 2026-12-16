#pragma once
#include "target_clock.hpp"

namespace gpu_ra::core {
inline constexpr const char* olmoe_capability = "vllm.olmoe_w2_f16_rowblock_serial.v1";
inline void check_olmoe_range(const Json& range,const Json& storage,const Json& logical,const Json& valid) {
    const auto e=number(range.at("expert")), off=number(range.at("root_byte_offset"));
    if (range.at("schema")!="storage_subrange_v1" || range.at("root_key")!="model.layers.0.mlp.experts.w2_weight" ||
        range.at("root_storage_id").get<std::string>().size()!=64 || range.at("content_sha256").get<std::string>().size()!=64 ||
        e>=64 || off!=e*4194304 || number(range.at("root_valid_bytes"))!=268435456 || number(range.at("root_logical_base"))!=0 ||
        number(range.at("range_bytes"))!=16384 || number(valid)!=16384 || number(logical)!=off ||
        !number(range.at("generation")) || hash(range)!=storage) fail("SUBRANGE_IDENTITY_MISMATCH",5);
}

inline std::vector<Tile> olmoe_tiles(const std::string& epoch,const std::string& storage,U64 gen,U64 expert,const Json& slots) {
    std::vector<Tile> output;
    U64 previous=0;
    for (const auto& value:slots) {
        auto q=number(value);
        if ((!output.empty() && q<=previous) || q>=64*8 || expert>=64 || !gen) fail("ROUTE_PLAN_MISMATCH",8);
        previous=q;
        for(U64 row=0;row<8;++row) for(U64 chunk=0;chunk<32;++chunk) {
            const auto first=row*1024+chunk*32, offset=first*2;
            const auto id=epoch+"/"+std::to_string(expert)+"/"+std::to_string(q/8)+"/"+std::to_string(q%8)+"/"+
                          std::to_string(row)+"/"+std::to_string(chunk);
            output.push_back({id,storage,q,first,32,offset,offset/4096,gen});
        }
    }
    return output;
}
}
