#pragma once
#include "configured_media.hpp"
#include <array>
#include <fstream>
#include <filesystem>
#include <stdexcept>
#include <cstdlib>
namespace gpu_ra {
struct ReadAudit final : ReadTelemetry {
    using J=nlohmann::json;
    using Link=std::array<U,10>;
    using Selection=std::array<U,20>;
    using D=std::array<U,7>;
    using Parent=std::array<U,10>;
    std::vector<Link> sectors;
    std::vector<Selection> sources;
    std::vector<D> device_rows;
    std::vector<Parent> parents;
    std::vector<std::array<U,10>> publication;
    bool lost=false;
    U last=0;
    ReadAudit(){
        sectors.resize(210000);sources.reserve(100000);
        device_rows.reserve(500000);parents.resize(6144);
    }
    void mapped(U p,U c,U b,U a,U bytes,bool merged) noexcept override {
        if(c>=sectors.size()||sectors[c][1]){lost=true;return;}
        sectors[c]={p,c,b,a,bytes,U(merged),0,0,0,0};
    }
    void route(U c,U ch,U local) noexcept{
        if(c>=sectors.size()||!sectors[c][1]){lost=true;return;}
        sectors[c][8]=ch;sectors[c][9]=local;
    }
    void completed(U c,U issue,U end,bool ok) noexcept override {
        if(c>=sectors.size()||!ok||!sectors[c][1]||sectors[c][7]){lost=true;return;}
        sectors[c][6]=issue;sectors[c][7]=end;last=std::max(last,end);
    }
    void device(const hbf_eventlab::DeviceTrace& e,U mocs) noexcept override {
        std::string_view a=e.action;
        U k=a=="read-accepted"?1:a=="response-issue"?2:a=="delivered"?3:a=="cache-hit"?4:a=="sense-issue"?5:a=="sense-finish"?6:0;
        if(!k)return;
        if(device_rows.size()==device_rows.capacity()){lost=true;return;}
        device_rows.push_back({k,e.at.value,e.channel,e.identity,mocs,e.target?U(e.target->die):0,e.target?U(e.target->bank):0});
    }
    template<class T> static void write(const std::filesystem::path& dir,const char* file,const std::vector<T>& v) {
        std::ofstream o(dir/file,std::ios::binary);
        o.exceptions(std::ios::badbit|std::ios::failbit);
        o.write(reinterpret_cast<const char*>(v.data()),v.size()*sizeof(T));
    }
    void output(std::filesystem::path dir){
        std::vector<Link> compact;compact.reserve(98304);
        for(auto& x:sectors)if(x[1])compact.push_back(x);
        if(lost||compact.size()!=98304||sources.size()!=98304||!last)throw std::runtime_error("incomplete event stream");
        if(!std::filesystem::create_directory(dir))throw std::runtime_error("trace directory reused");
        write(dir,"parents.u64",parents);write(dir,"sectors.u64",compact);
        write(dir,"sources.u64",sources);write(dir,"device.u64",device_rows);
        if(!publication.empty())write(dir,"publication.u64",publication);
    }
};
extern thread_local ReadAudit* active_read_audit;
}
