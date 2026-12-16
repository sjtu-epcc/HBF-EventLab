#include "session.hpp"
#include "read_audit.hpp"
#include <iostream>
using namespace gpu_ra;
using J=nlohmann::json;
using N=std::uint64_t;
void require(bool v){if(!v)throw std::runtime_error("CPU replay dependency violation");}
int main(int argc,char** argv)try{
    require(argc==4);
    std::ifstream h(argv[1]);auto c=J::parse(h);
    if(std::string(argv[2])=="--map"){
        auto m=read_media_settings(c);
        auto resolved=resolved_media(m);
        auto& v=resolved.values();
        hbf_eventlab::GpuRemappedInterleaver a(v.device.geometry.host_channels,v.device.geometry.channel_bytes(),
                                               v.address.interleave_bytes,hbf_eventlab::parse_gpu_remap(m.remap));
        auto y=a.map(hbf_eventlab::GlobalByteAddress{std::stoull(argv[3])});
        std::cout<<J::array({y.channel,y.local.value,a.inverse(y).value}).dump()<<"\n";return 0;
    }
    auto n=c.at("workload").at("bytes").get<N>();
    const N w=c.at("warps"),span=w*c.at("depth").get<N>(),tickets=c.at("parents");
    require(n==6291456&&w==8&&span==32&&tickets==32&&c.at("fragment_limit")==2048&&c.at("workload").at("global_base")==0);
    RuntimeSession::Bytes image(n);std::ifstream bin(argv[2],std::ios::binary);
    require(bool(bin.read((char*)image.data(),n)));
    c["data_mode"]="timing_only";c.erase("store_path");
    RuntimeSession s(read_media_settings(c),0,std::move(image),tickets,2048,false,true);
    J result=J::array();
    for(unsigned phase=0;phase<2;phase++){
        ReadAudit a;active_read_audit=&a;s.observe_reads(&a);
        N start=s.now(),finished=0;
        std::map<N,N> index;
        auto post=[&](N k){
            if(k>=n/1024)return;
            N at=s.now()+1;
            auto t=s.try_submit(k*1024,1024,at);
            require(bool(t)&&index.emplace(*t,k).second);
            a.parents.at(k)={k,k%w,k*1024,1024,*t,at,at,0,0,k<span?0:k-span+1};
        };
        for(N k=0;k<span;k++)post(k);
        while(!index.empty()){
            require(s.advance_until(UINT64_MAX));
            const auto done=s.poll_completed();
            require(!done.empty());
            std::vector<N> next;
            for(N t:done){
                auto k=index.at(t);auto r=s.resolve(t);
                require(r.success&&!r.cancelled&&r.completed==s.now()&&r.payload.empty());
                auto &p=a.parents.at(k);p[7]=s.now();p[8]=++finished;
                require(r.issued==p[6]);index.erase(t);next.push_back(k+span);
            }
            for(auto k:next)post(k);
        }
        s.drain();
        require(!s.next_event_time()&&finished==6144);
        auto j=s.snapshot();
        require(j["pending_parents"]==0&&j["pending_dlus"]==0&&j["data"]["external_read_bytes"]==0);
        a.output(std::filesystem::path(argv[3])/std::to_string(phase));
        result.push_back({{"start",start},{"last",a.last},{"end",s.now()},{"counts",j.at("per_channel_reads")}});
        active_read_audit=nullptr;s.observe_reads(nullptr);
    }
    std::cout<<result.dump()<<"\n";return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<"\n";return 2;}
