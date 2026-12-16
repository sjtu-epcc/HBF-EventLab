#include "weight_image.hpp"
#include <fstream>
#include <iostream>

int main(int argc,char** argv) try {
    if(argc!=4) throw std::invalid_argument("usage: byte-store-check MODE INPUT STORE");
    std::ifstream input(argv[2],std::ios::binary|std::ios::ate);
    if(!input) throw std::runtime_error("cannot open weight image");
    const auto size=static_cast<std::size_t>(input.tellg());
    if(!size || size%4096) throw std::runtime_error("expected complete weight pages");
    input.seekg(0);
    gpu_ra::WeightImage image(argv[1],argv[3],size/4096);
    std::array<std::uint8_t,4096> page{},expected{};
    for(std::size_t i=0;i<size/4096;++i) {
        input.read(reinterpret_cast<char*>(page.data()),4096);
        if(!input) throw std::runtime_error("truncated weight image");
        image.put(i,page.data());
    }
    for(std::size_t i=size/4096;i--;) {
        image.get(i,page.data());input.seekg(i*4096);
        input.read(reinterpret_cast<char*>(expected.data()),4096);
        if(!input || expected!=page) throw std::runtime_error("weight byte mismatch");
    }
    auto result=image.statistics();result["verified_bytes"]=size;std::cout<<result.dump()<<'\n';
    return 0;
} catch(const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
