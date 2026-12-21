#include "hbf_eventlab/runtime/device_driver.hpp"
#include <fstream>
#include <sstream>
#include <algorithm>

namespace hbf_eventlab {
void DeviceDriver::load_ecc_script() {
    if(config_.ecc_fault.mode!="scripted") return;
    std::ifstream in(config_.ecc_fault.script);
    if(!in) throw std::invalid_argument("execution.ecc_fault.script: cannot open "+config_.ecc_fault.script);
    const auto& g=description_.geometry();
    std::string line;
    unsigned row=0;
    while(std::getline(in,line)) {
        ++row;
        if(!line.empty() && line.back()=='\r') line.pop_back();
        if(line.empty() || line.front()=='#' ||
           (row==1 && line=="channel,die,bank,block,page,stage,outcome,info")) continue;
        auto invalid=[&] {throw std::invalid_argument("execution.ecc_fault.script: invalid or duplicate row "+std::to_string(row));};
        if(std::count(line.begin(),line.end(),',')!=7 || line.find('-')!=std::string::npos) invalid();
        std::replace(line.begin(),line.end(),',',' ');
        std::istringstream fields(line);
        unsigned ch,die,bank,page,stage,info;
        std::uint64_t block;
        std::string outcome,extra;
        if(!(fields>>ch>>die>>bank>>block>>page>>stage>>outcome>>info) || (fields>>extra) ||
           ch>=g.host_channels || die>=g.dies_per_channel || bank>=g.banks_per_die ||
           block>=g.physical_blocks_per_bank() || page>=g.pages_per_block || stage>7) invalid();
        EccDecision value;
        if(outcome=="clean" && !info) value.outcome=EccOutcome::Clean;
        else if(outcome=="retry" && info>=1 && info<=7) value.outcome=EccOutcome::RetryRequired;
        else if(outcome=="cecc" && (info==1 || info==2)) value.outcome=EccOutcome::CorrectedWarning;
        else if(outcome=="uecc" && (info==1 || info==2)) value.outcome=EccOutcome::RefreshRequired;
        else invalid();
        value.info=static_cast<std::uint8_t>(info);
        if(!fault_script_.emplace(std::make_pair(FaultPage{ch,die,bank,block,page},stage),value).second) invalid();
    }
    if(in.bad() || fault_script_.empty()) throw std::invalid_argument("empty or unreadable ECC script");
}

EccDecision DeviceDriver::ecc_decision(PhysicalNandAddress p,unsigned stage) {
    const auto& f=config_.ecc_fault;
    if(f.mode=="none") return {};
    const FaultPage page{p.channel,p.die,p.bank,p.block,p.page};
    if(f.mode=="scripted") {
        const auto it=fault_script_.find({page,stage});
        if(it!=fault_script_.end() && f.refresh_effect=="until_refresh" &&
           it->second.outcome!=EccOutcome::Clean)fault_seen_.insert(block_of(p));
        return it==fault_script_.end()?EccDecision{}:it->second;
    }
    // Local sequence, sampled in Sense order. Other pages and decoder scheduling
    // never consume this page's samples. Unsigned wrap is intentional.
    std::uint64_t x=f.seed;
    auto mix=[&](std::uint64_t v) {
        x+=v+0x9e3779b97f4a7c15ULL;
        x=(x^(x>>30))*0xbf58476d1ce4e5b9ULL;
        x=(x^(x>>27))*0x94d049bb133111ebULL;
        x^=x>>31;
    };
    mix(p.channel);mix(p.die);mix(p.bank);mix(p.block);mix(p.page);
    mix(stage);mix(fault_ordinals_[page]++);
    const auto sample=x%1000000;
    if(sample<f.cecc_ppm) return {EccOutcome::CorrectedWarning,2};
    if(sample<f.cecc_ppm+f.uecc_ppm) return {EccOutcome::RefreshRequired,2};
    if(sample<f.cecc_ppm+f.uecc_ppm+f.retry_ppm)
        return {EccOutcome::RetryRequired,static_cast<std::uint8_t>(stage%7+1)};
    return {};
}
} // namespace hbf_eventlab
