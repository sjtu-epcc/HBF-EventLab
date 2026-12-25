#include "hbf_eventlab/gpu/tokensim_latency.hpp"
#include <iostream>

int main(int argc, char **argv) {
    if (argc!=3) return 1;
    hbf_eventlab::TokenSimLatency model;
    model.read.fixed_ps=std::stoull(argv[1]);
    std::cout << model.service_time(hbf_eventlab::Op::Read,std::stoull(argv[2])).value << '\n';
}
