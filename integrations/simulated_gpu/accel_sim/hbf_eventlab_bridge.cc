// EventLab backend for live Accel-Sim/GPGPU-Sim memory-system requests.
// The GPU remains responsible for functional instruction execution and bytes.
#include "hbf_eventlab_bridge.h"
#include "gpu-sim.h"
#include "mem_fetch.h"
#include "hbf_system.h"
#include "hbf_eventlab/gpu/page_controller.hpp"
#include "hbf_eventlab/gpu/hbm_cache.hpp"
#include <unordered_map>
#include <unordered_set>
#include "hbf_eventlab/gpu/page_interleaver.hpp"
#include "hbf_eventlab/runtime/device_driver.hpp"
#include "hbf_eventlab/gpu/configured_backend.hpp"
#include "hbf_eventlab/gpu/tokensim_latency.hpp"
#include <filesystem>
#include <cmath>
#include <chrono>
#include "hbf_eventlab/diagnostics/runtime_profile.hpp"
#include <cstdlib>
#include <deque>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <set>
#include <sstream>
#include <tuple>

using namespace hbf_eventlab;
namespace {
std::uint64_t setting(const char *name, std::uint64_t fallback) {
  const char *value=std::getenv(name);
  if(!value)return fallback;
  std::string text(value);std::size_t end=0;
  if(text.empty()||text[0]=='-'||text[0]=='+')throw std::invalid_argument(name);
  auto result=std::stoull(text,&end,10);
  if(end!=text.size())throw std::invalid_argument(name);
  return result;
}
Tick clock_ticks(std::uint64_t cycles,double frequency) {
  const long double ticks=std::ceil(static_cast<long double>(cycles)*1.0e12L/frequency);
  if(!std::isfinite(ticks)||ticks<0||ticks>std::numeric_limits<std::uint64_t>::max())
    throw std::invalid_argument("GPU clock conversion overflow");
  return Tick{static_cast<std::uint64_t>(ticks)};
}
}

// One registry entry per simulated GPU. Scheduler probes run in the simulation thread.
namespace {
struct ReadObservations final : IStatisticsSink {
  std::ofstream out;
  unsigned long long outstanding_reads=0;
  std::set<std::uint64_t> active_read_attempts;
  std::set<GlobalRequestId> read_globals;
  std::map<LogicalWorkId,GlobalRequestId> read_work;
  void observe(const StatisticsEvent& event) override {
    if(auto e=std::get_if<StatGlobalDefined>(&event)) {
      if(e->op==Op::Read)read_globals.insert(e->id);
    } else if(auto e=std::get_if<StatWorkDefined>(&event)) {
      if(read_globals.count(e->parent))read_work.emplace(e->id,e->parent);
    } else if(auto e=std::get_if<StatAttemptLinked>(&event)) {
      for(auto work:e->work) {
        auto match=read_work.find(work);
        if(match!=read_work.end())out<<"link "<<e->id.value<<" "<<match->second.value<<"\n";
      }
    } else if(auto e=std::get_if<StatWorkFinished>(&event))read_work.erase(e->id);
    else if(auto e=std::get_if<StatGlobalFinished>(&event))read_globals.erase(e->id);
    if(auto e=std::get_if<StatAttemptStarted>(&event)) {
      if(e->command.op==Op::Read)
        out<<"command "<<e->at.value<<" "<<e->id.value<<" "<<e->command.address.channel<<" "
           <<e->command.id.value<<" "<<(e->command.read_hint==ReadHint::Batch?"batch":"regular")<<"\n";
    } else if(auto e=std::get_if<StatReadWindowEntered>(&event))
      out<<"enter "<<e->at.value<<" "<<e->id.value<<"\n";
    else if(auto e=std::get_if<StatReadWindowReleased>(&event)) {
      out<<"release "<<e->at.value<<" "<<e->channel<<" "<<to_string(e->reason)<<" "<<e->members.size();
      for(auto member:e->members)out<<" "<<member.value;
      out<<"\n";
    } else if(auto e=std::get_if<StatReadServed>(&event))
      out<<"service "<<e->at.value<<" "<<e->id.value<<" "<<(e->kind==ReadServiceKind::Sense?"sense":"cache")<<"\n";
  }
};
std::map<const gpgpu_sim*,ReadObservations*> read_observers;
}
bool eventlab_reads_observed(const gpgpu_sim* gpu) {
  return !read_observers.empty() && read_observers.count(gpu);
}
void eventlab_observe_sm(const gpgpu_sim* gpu,unsigned uid,unsigned sm,unsigned long long cycle,
                        bool ready,bool issued) {
  auto& obs=*read_observers.at(gpu);
  obs.out<<"sm "<<cycle<<" "<<uid<<" "<<sm<<" "<<ready<<" "<<issued<<" "<<obs.outstanding_reads<<"\n";
}
struct hbf_eventlab_bridge_t::implementation {
  ReadObservations observations;
  ~implementation(){read_observers.erase(gpu);}
  struct Mapping {std::uint64_t address,content=0;GlobalRequestId image{};};
  const memory_config *config;
  gpgpu_sim *gpu;
  unsigned stacks,channels,total_channels;
  std::uint64_t pages_per_channel,limit,next_id=0,next_content=0;
  std::uint64_t admitted=0,returned=0,completed=0,failed=0,image_pages=0,seeded_pages=0;
  std::uint64_t max_owned=0,max_return_queue=0,sector_requests=0;
  Tick sampled{};
  std::unique_ptr<hbm::Cache> cache;
  hbm::Config cache_config;
  hbm::Layout cache_layout{};
  std::vector<std::deque<mem_fetch*>> hbm_requests;
  std::unordered_map<mem_fetch*,hbm::Done> hbm_pending;
  std::map<GlobalRequestId,hbm::Done> hbf_pending;
  std::unordered_set<std::uint64_t> ordinary_pages;
  std::uint64_t ordinary_reads=0,ordinary_writes=0,hbm_completed=0;
  std::ofstream cache_trace;
  std::map<GlobalRequestId,Tick> cache_start;

  bool cache_transfer(hbm::Transfer t,hbm::Done done) {
    if(t.op==hbm::Operation::hbf_read) {
      if(hbf_pending.size()>=limit)return false;
      if(t.address>=config->hbf_size || t.bytes>config->hbf_size-t.address)
        throw std::invalid_argument("cache fill exceeds HBF aperture");
      auto& slot=map_page(t.address/4096);
      const GlobalRequestId id{++next_id};
      GpuTraceRequest read;
      read.source=(t.address/64)%config->m_n_mem_sub_partition;
      read.request={id,Op::Read,GlobalByteAddress{slot.address+t.address%4096},
                    t.bytes,slot.content,{}, {},events.now()};
      if(slot.image.value)read.request.after.push_back(slot.image);
      if(slot.content)read.request.expected_content=slot.content;
      hbf_pending.emplace(id,std::move(done));
      controller->enqueue(std::move(read));
      return true;
    }
    if(hbm_pending.size()>=limit)return false;
    if(t.address<cache_layout.ordinary || t.address>cache_config.total_bytes-32 || t.bytes!=32)
      throw std::logic_error("invalid HBM cache address");
    mem_access_t access(t.write()?GLOBAL_ACC_W:GLOBAL_ACC_R,t.address,32,t.write(),config->gpgpu_ctx);
    auto* mf=new mem_fetch(access,nullptr,0,t.write()?WRITE_PACKET_SIZE:READ_PACKET_SIZE,
                           -1,-1,-1,config,gpu->gpu_tot_sim_cycle+gpu->gpu_sim_cycle);
    hbm_requests.at(mf->get_tlx_addr().chip).push_back(mf);
    hbm_pending.emplace(mf,std::move(done));
    return true;
  }
  void setup_cache() {
    const char* path=std::getenv("HBF_HBM_CACHE_CONFIG");
    if(!path)return;
    std::ifstream input(path);
    cache_config=hbm::read_config(input);
    const auto required=setting("HBF_HBM_ORDINARY_BYTES",0);
    cache_layout=hbm::layout(cache_config,required);
    if(!cache_config.ratio)return;
    if(config->simple_dram_model || std::getenv("HBF_EVENTLAB_MODEL"))
      throw std::invalid_argument("HBM cache requires detailed DRAM and EventLab");
    hbm_requests.resize(config->m_n_mem);
    if(auto file=std::getenv("HBF_HBM_CACHE_TRACE")) {
      cache_trace.open(file);
      if(!cache_trace)throw std::runtime_error("cannot open cache latency log");
      cache_trace<<"id,address,bytes,hit,arrival_ps,ready_ps\n";
    }
    cache=std::make_unique<hbm::Cache>(cache_config,required,hbm::Ports{
      [this](hbm::Transfer t,hbm::Done done){return cache_transfer(t,std::move(done));},
      [this](std::uint64_t request,bool hit){
        GlobalRequestId id{request};
        auto* mf=owned.at(id);
        if(cache_trace.is_open()) {
          cache_trace<<request<<','<<logical(mf)<<','<<mf->get_data_size()<<','<<hit<<','
                     <<cache_start.at(id).value<<','<<sampled.value<<'\n';
          cache_start.erase(id);
        }
        complete(id,mf,sampled);
      }});
    std::cerr<<"HBM_LAYOUT ordinary="<<cache_layout.ordinary<<" data="<<cache_layout.data
             <<" metadata="<<cache_layout.metadata<<" padding="<<cache_layout.padding
             <<" sets="<<cache_layout.sets<<" required="<<required<<"\n";
  }
  void print_cache(FILE* fp) {
    if(!cache)return;
    if(cache_trace.is_open())cache_trace.flush();
    const auto& s=cache->stats();
    std::ostringstream row;
    row<<"HBM_CACHE";
#define HBM_METRIC(field) row<<" " #field "="<<s.field
    HBM_METRIC(accesses); HBM_METRIC(hits); HBM_METRIC(misses); HBM_METRIC(merged);
    HBM_METRIC(fills); HBM_METRIC(evictions); HBM_METRIC(replies); HBM_METRIC(ticks);
    HBM_METRIC(tag_lookups); HBM_METRIC(tag_read_bytes); HBM_METRIC(tag_write_bytes);
    HBM_METRIC(hbf_bytes); HBM_METRIC(hit_bytes); HBM_METRIC(reread_bytes);
    HBM_METRIC(fill_bytes); HBM_METRIC(demand_bytes); HBM_METRIC(mshr_stalls);
    HBM_METRIC(way_stalls); HBM_METRIC(fill_stalls); HBM_METRIC(port_stalls);
    HBM_METRIC(bandwidth_stalls); HBM_METRIC(mshr_sum); HBM_METRIC(fill_queue_sum);
    HBM_METRIC(max_mshr); HBM_METRIC(max_fill_queue); HBM_METRIC(max_active_fills);
    HBM_METRIC(last_reply); HBM_METRIC(last_fill); HBM_METRIC(clears);
#undef HBM_METRIC
    row<<" ordinary_reads="<<ordinary_reads<<" ordinary_writes="<<ordinary_writes
       <<" ordinary_pages="<<ordinary_pages.size()<<" hbm_completed="<<hbm_completed
       <<" hbm_pending="<<hbm_pending.size()<<" hbf_pending="<<hbf_pending.size()
       <<" drained="<<!busy();
    std::fprintf(fp,"%s\n",row.str().c_str());
  }
  long double epoch=0,last_seconds=-1;
  EventQueue events;
  std::unique_ptr<ConfiguredGpuBackend> backend;
  std::optional<TokenSimLatency> tokensim;
  std::optional<Tick> tokensim_max_tick;
  std::set<std::uint64_t> tokensim_image;
  DeviceDriver* device=nullptr;
  HostDriver* host=nullptr;
  std::unique_ptr<GpuPageController> controller;
  std::map<std::uint64_t,Mapping> mapping;
  std::vector<std::uint64_t> next_slot;
  std::map<std::uint64_t,std::uint64_t> write_content;
  std::map<GlobalRequestId,mem_fetch *> owned;
  std::map<unsigned,std::deque<std::pair<GlobalRequestId,mem_fetch *>>> returns;
  std::ofstream trace, gpu_returns;
  bool diag_enabled=std::getenv("HBF_DIAG_OUTPUT")!=nullptr;
  RuntimeProfile diagnostic_profile;
  using DiagClock=std::chrono::steady_clock;
  DiagClock::time_point diag_start=DiagClock::now(),diag_last=diag_start;
  std::uint64_t diag_advance_ns=0,diag_push_ns=0,diag_pop_ns=0,diag_busy_ns=0,diag_calls=0;
  bool image_dependencies_retired=false;
  void diagnostic_dump(const char* phase) {
    const auto now=DiagClock::now();
    const char* path=std::getenv("HBF_DIAG_OUTPUT");
    if(!path)return;
    std::ofstream out(path,std::ios::app);
    out<<"[DEBUG-hbf-perf] "<<phase<<" wall_ns="<<std::chrono::duration_cast<std::chrono::nanoseconds>(now-diag_start).count()
       <<" advance_ns="<<diag_advance_ns<<" push_ns="<<diag_push_ns<<" pop_ns="<<diag_pop_ns<<" busy_ns="<<diag_busy_ns
       <<" advance_calls="<<diag_calls<<" events="<<events.executed()<<" admitted="<<admitted<<" completed="<<completed
       <<" returned="<<returned<<" owned="<<owned.size()<<" tick="<<events.now().value<<"\n";
    diagnostic_profile.write_json(out);out<<"\n";diag_last=now;
  }
  void diagnostic_periodic() {
    if((++diag_calls%4096)==0 && DiagClock::now()-diag_last>std::chrono::seconds(2))diagnostic_dump("sample");
  }

  implementation(const memory_config *c,gpgpu_sim *g):config(c),gpu(g),
      stacks(c->hbf_num_stacks),channels(c->hbf_num_channels),
      total_channels(stacks*channels),
      pages_per_channel(0),
      limit(c->hbf_max_outstanding) {
    if(!stacks||!channels||total_channels>16||c->hbf_page_size!=4096||!limit)
      throw std::invalid_argument("EventLab bridge requires 4KiB pages, 1..16 total channels, 1..65536 resident pages/channel");
    if(c->hbf_placement_mode==2)throw std::invalid_argument("explicit upstream placement table is not supported by EventLab bridge");
    const char* path=std::getenv("HBF_EVENTLAB_DEVICE_CONFIG");
    if(!path)throw std::invalid_argument("HBF_EVENTLAB_DEVICE_CONFIG must name a complete backend INI");
    // Backend settings have exactly one authority. Legacy overrides must be
    // migrated to the INI; GPU-only MSHR/routing settings remain external.
    for(const char* name:{"HBF_EVENTLAB_PAGES_PER_CHANNEL","HBF_EVENTLAB_UCIE_GRADE",
                         "HBF_EVENTLAB_BURST_WRITES","HBF_EVENTLAB_RESIDENT_FRAGMENTS","HBF_EVENTLAB_FAIL_ONCE"})
      if(std::getenv(name))throw std::invalid_argument(std::string("move legacy backend override into INI: ")+name);
    setup_cache();
    auto resolved=read_gpu_backend(path);
    const auto geometry=resolved.values().device.geometry;
    pages_per_channel=geometry.channel_bytes()/4096;
    if(geometry.host_channels!=total_channels || !pages_per_channel || pages_per_channel>65536)
      throw std::invalid_argument("backend geometry must match GPU channel routing and 1..65536 pages/channel");
    if(c->hbf_channel_bw_gbps!=resolved.values().execution.ucie.effective_gbytes_per_second())
      throw std::invalid_argument("GPU channel bandwidth must match backend INI speed grade");
    const auto output=resolved.values().output.effective_config.empty()
        ?std::string(path)+".effective.ini":resolved.values().output.effective_config;
    if(std::filesystem::weakly_canonical(output)==std::filesystem::weakly_canonical(path))
      throw std::invalid_argument("effective config must not overwrite input INI");
    std::ofstream effective(output);
    if(!effective)throw std::runtime_error("cannot write effective configuration: "+output);
    write_effective_configuration(effective,resolved);effective.close();
    if(!effective)throw std::runtime_error("failed writing effective configuration");
    write_configuration_summary(std::cerr,resolved);
    std::fprintf(stderr,"EVENTLAB_CONFIG source=%s effective=%s GPU legacy media timing fields ignored\n",path,output.c_str());
    if(const char *path=std::getenv("HBF_EVENTLAB_TRACE")) {
      trace.open(path);if(!trace)throw std::invalid_argument("cannot open EventLab lifecycle trace");
      trace<<"event,id,source,tick_ps,address,bytes,write\n";
    }
    if(const char* path=std::getenv("HBF_EVENTLAB_GPU_RETURNS")) {
      gpu_returns.open(path);
      if(!gpu_returns)throw std::runtime_error("cannot open EventLab GPU return trace");
      gpu_returns<<"id,cycle,address\n";
    }
    const auto initial=setting("HBF_EVENTLAB_IMAGE_PAGES",0);
    const auto image_capacity=checked_mul(pages_per_channel,total_channels);
    if(initial>image_capacity||initial>c->hbf_size/4096)
      throw std::invalid_argument("invalid initial image page count");
    std::set<std::uint64_t> initial_pages;
    for(std::uint64_t page=0;page<initial;++page)initial_pages.insert(page);
    if(const char *path=std::getenv("HBF_EVENTLAB_IMAGE_PAGE_FILE")) {
      std::ifstream input(path);
      if(!input)throw std::invalid_argument("cannot open EventLab image page file");
      std::string line;
      while(std::getline(input,line)) {
        const auto first=line.find_first_not_of(" \t\r");
        if(first==std::string::npos||line[first]=='#')continue;
        const auto last=line.find_last_not_of(" \t\r");
        const auto text=line.substr(first,last-first+1);std::size_t end=0;
        if(text[0]=='-'||text[0]=='+')throw std::invalid_argument("invalid EventLab image page");
        const auto base=text.rfind("0x",0)==0||text.rfind("0X",0)==0?16:10;
        const auto page=std::stoull(text,&end,base);
        if(end!=text.size())throw std::invalid_argument("invalid EventLab image page");
        initial_pages.insert(page);
      }
    }
    if(initial_pages.size()>image_capacity||(!initial_pages.empty()&&c->hbf_route_all))
      throw std::invalid_argument("invalid initial image page count/routing");
    const auto preload=setting("HBF_EVENTLAB_PRELOAD_IMAGE",1);
    if(preload>1)throw std::invalid_argument("HBF_EVENTLAB_PRELOAD_IMAGE must be 0 or 1");
    const auto seed_image=setting("HBF_EVENTLAB_SEED_IMAGE",0);
    if(seed_image)
      throw std::invalid_argument("incremental backend requires ordinary Host writes; SEED_IMAGE is unsupported");
    if (const char* model = std::getenv("HBF_EVENTLAB_MODEL")) {
      if (std::string_view(model) != "tokensim")
        throw std::invalid_argument("unknown HBF_EVENTLAB_MODEL");
      if (!preload || initial_pages.empty() || diag_enabled ||
          std::getenv("HBF_EVENTLAB_READ_OBSERVATIONS") || std::getenv("HBF_EVENTLAB_ORDER_OBSERVATIONS"))
        throw std::invalid_argument("TokenSim replay requires an image and supports only GPU lifecycle observations");
      tokensim.emplace();
      tokensim->read.fixed_ps = setting("HBF_TOKENSIM_READ_PS", tokensim->read.fixed_ps);
      const auto sequential = setting("HBF_TOKENSIM_SEQ_READ_BPS", TokenSimLatency::default_seq_bw);
      const auto random = setting("HBF_TOKENSIM_RANDOM_READ_BPS", 0);
      if (!sequential) throw std::invalid_argument("TokenSim sequential bandwidth must be positive");
      tokensim->read.sequential_bytes_per_s = sequential;
      tokensim->read.random_bytes_per_s = random ? random : 0.8L * sequential;
      for (const auto page : initial_pages)
        if (page >= c->hbf_size / 4096)
          throw std::invalid_argument("TokenSim image page outside HBF aperture");
      tokensim_image = std::move(initial_pages);
      image_pages = tokensim_image.size();
      tokensim_max_tick = resolved.values().run.max_tick;
      events.set_limits(resolved.values().run.events);
      std::fprintf(stderr, "EVENTLAB_TOKENSIM read_ps=%llu seq_bps=%.3Lf random_bps=%.3Lf image_pages=%llu\n",
                   static_cast<unsigned long long>(tokensim->read.fixed_ps),
                   tokensim->read.sequential_bytes_per_s, tokensim->read.random_bytes_per_s,
                   static_cast<unsigned long long>(image_pages));
      return;
    }
    const char* layout=std::getenv("HBF_EVENTLAB_GPU_REMAP");
    const auto mode=parse_gpu_remap(layout ? layout : "identity");
    std::fprintf(stderr,"EVENTLAB_GPU_REMAP %s\n",layout ? layout : "identity");
    backend=std::make_unique<ConfiguredGpuBackend>(std::move(resolved),events,mode);
    device=&backend->device;host=&backend->host;
    const auto& hc=backend->configuration.values().host;
    const bool burst=hc.writes==WriteCommandMode::Burst4096;
    const auto frequency=gpu->get_config().get_dram_freq();
    if(diag_enabled){host->set_runtime_profile(diagnostic_profile);device->set_runtime_profile(diagnostic_profile);}
    GpuControllerConfiguration gc;
    gc.cycle=clock_ticks(1,gpu->get_config().get_core_freq());
    gc.issue_width=total_channels*2;gc.issue_limit=checked_add(limit,256);
    gc.mshrs=setting("HBF_EVENTLAB_GPU_MSHRS",32);
    if(!gc.mshrs||gc.mshrs>limit)
      throw std::invalid_argument("HBF_EVENTLAB_GPU_MSHRS must be in 1..gpgpu_hbf_max_outstanding");
    gc.write_buffers=c->hbf_write_buffer_entries;
    gc.write_deadline=clock_ticks(c->hbf_write_agg_timeout,frequency);
    gc.merge_reads=c->hbf_mshr_enabled;gc.sector_requests=true;
    std::fprintf(stderr,"EVENTLAB_GPU_CONFIG mshr_units64=%zu issue_limit=%zu host_resident_fragments=%zu\n",
      gc.mshrs,gc.issue_limit,hc.max_resident_fragments);
    if(c->hbf_read_mode==1)gc.read_window=clock_ticks(c->hbf_read_agg_window,frequency);
    controller=std::make_unique<GpuPageController>(*host,events,std::vector<GpuTraceRequest>{},gc);
    controller->set_result_observer([this](GlobalRequestId id,const GpuRequestResult& result){finish(id,result);});
    if(const char* path=std::getenv("HBF_EVENTLAB_READ_OBSERVATIONS")) {
      observations.out.open(path);
      if(!observations.out)throw std::runtime_error("cannot open read observations");
      observations.out.exceptions(std::ios::badbit|std::ios::failbit);
      if(std::getenv("HBF_EVENTLAB_ORDER_OBSERVATIONS")) {
        device->set_read_order_observations(observations.out);
        host->set_read_order_observations(observations.out);
      }
      device->set_statistics_sink(observations);
      host->set_statistics_sink(observations);
      device->set_trace([this](const DeviceTrace& e) {
        const std::string_view action=e.action;
        if(action=="read-accepted")observations.active_read_attempts.insert(e.identity);
        if(action=="response-read-candidate" ||
           (action=="egress-ready" && observations.active_read_attempts.count(e.identity)) ||
           (action=="response-issue" && observations.active_read_attempts.count(e.identity)) ||
           (action=="delivered" && observations.active_read_attempts.erase(e.identity))) {
          observations.out<<action<<" "<<e.at.value<<" "<<e.channel<<" "<<e.identity<<"\n";
        } else if(action=="response-issue" && !observations.active_read_attempts.empty()) {
          observations.out<<"write-response-issue "<<e.at.value<<" "<<e.channel<<" "<<e.identity<<"\n";
        }
        if(action=="read-accepted")
          observations.out<<"accepted "<<e.at.value<<" "<<e.identity<<"\n";
        if(e.target && (std::string_view(e.action)=="sense-candidate" ||
                        std::string_view(e.action)=="sense-selected" || std::string_view(e.action)=="prior-sense")) {
          const auto& p=*e.target;
          observations.out<<e.action<<" "<<e.at.value<<" "<<e.identity<<" "<<p.channel<<" "<<p.die<<" "
                          <<p.bank<<" "<<p.block<<" "<<p.page<<"\n";
        }
      });
      controller->set_read_mapping_observer([this](GlobalRequestId sector,GlobalRequestId global,std::uint64_t address,bool merged) {
        observations.out<<"mapping "<<sector.value<<" "<<global.value<<" "<<address<<" "<<merged<<"\n";
      });
      read_observers.emplace(gpu,&observations);
    }
    host->start_incremental();
    controller->start();next_slot.resize(total_channels);
    // Keep the streaming controller's ready queue bounded while constructing a
    // pre-existing model image. Enqueuing thousands of pages before the first
    // event jump makes the controller repeatedly scan a large blocked queue.
    constexpr std::size_t preload_batch_pages=16;
    std::fprintf(stderr,"EVENTLAB_PRELOAD begin pages=%llu write_mode=%s\n",
      static_cast<unsigned long long>(initial_pages.size()),burst?"burst4096":"fragment64");
    std::size_t preload_pending=0;
    std::map<std::tuple<std::uint64_t,std::uint64_t,std::uint64_t>,std::uint64_t> image_block_content;
    const auto drain_preload=[this]{
      backend->drain_events();
      const auto ha=host->activity();const auto da=device->activity();
      if(!controller->drained()||!ha.drained()||!da.drained()) {
        std::fprintf(stderr,"EVENTLAB_PRELOAD stalled after=%llu controller=%d host_unfinished=%zu host_queued=%zu device_pending=%zu device_bank_ops=%zu reason=%s\n",
          static_cast<unsigned long long>(image_pages),controller->drained(),ha.unfinished_global,ha.queued_units,
          da.pending_dlus,da.bank_operations,controller->waiting_reason().c_str());
        throw std::logic_error("EventLab image preload did not drain");
      }
    };
    for(const auto page:initial_pages) {
      if(page>=c->hbf_size/4096)throw std::invalid_argument("initial image page outside HBF capacity");
      auto& slot=map_page(page);
      if (backend->configuration.values().address.interleave_bytes < 4096) {
        // Several GPU image pages contribute fragments to a local page.
        if (!next_content) ++next_content;
        slot.content=next_content;
      } else {
        const auto target=device->layout().logical_view(backend->interleaver.map(GlobalByteAddress{slot.address}));
        const auto lane=target.block.die*geometry.banks_per_die+target.block.bank;
        auto [content,created]=image_block_content.try_emplace(
            {target.block.channel,target.block.block,lane},0);
        if(created)content->second=++next_content;
        slot.content=content->second;
      }
      slot.image=GlobalRequestId{++next_id};
      GpuTraceRequest r;r.source=UINT32_MAX;
      r.request={slot.image,Op::Write,GlobalByteAddress{slot.address},4096,slot.content};
      r.request.not_before=events.now();controller->enqueue(r);++image_pages;
      if(preload&&++preload_pending==preload_batch_pages) {
        drain_preload();preload_pending=0;
        if(image_pages%4096==0)std::fprintf(stderr,"EVENTLAB_PRELOAD completed_pages=%llu total_pages=%llu\n",
          static_cast<unsigned long long>(image_pages),static_cast<unsigned long long>(initial_pages.size()));
      }
    }
    if(preload) {
      // Model images exist before timed GPU execution. Still use the complete
      // Host/Device/NAND path, but settle it with EventLab's event jumps rather
      // than burning GPU cycles and tripping the core deadlock detector.
      if(preload_pending)drain_preload();
      sampled=events.now();epoch=static_cast<long double>(sampled.value)/1.0e12L;
    }
    std::fprintf(stderr,"HBF backend=EventLab | live GPU requests | image_pages=%llu seeded_pages=%llu | symbolic data | configured geometry\n",
                 static_cast<unsigned long long>(image_pages),static_cast<unsigned long long>(seeded_pages));
    diagnostic_dump("preload_done");
  }
  Mapping& map_page(std::uint64_t page) {
    const auto found=mapping.find(page);if(found!=mapping.end())return found->second;
    const auto location=hbf_system_t::map_relative_address(page*4096,config->hbf_size,4096,stacks,config->hbf_stack_map);
    const auto per_stack_pages=config->hbf_size/4096/stacks;
    const unsigned channel=location.stack*channels+
      hbf_sim_import::hbf_page_to_channel(channels,config->hbf_placement_mode,location.local_page,per_stack_pages);
    auto& next=next_slot.at(channel);
    if(next>=pages_per_channel)throw std::runtime_error("EventLab sparse residency capacity exceeded; no address wrapping");
    const auto address=checked_mul(checked_add(checked_mul(next++,total_channels),channel),4096);
    return mapping.emplace(page,Mapping{address}).first->second;
  }
  std::uint64_t logical(mem_fetch *mf) const {
    if(mf->isatomic())throw std::invalid_argument("EventLab bridge does not support GPU atomics");
    return hbf_system_t::logical_address_for_mapping(mf->get_addr(),config->hbf_base_addr,config->hbf_route_all);
  }
  void log(const char *event,GlobalRequestId id,mem_fetch *mf,Tick at) {
    if(trace)trace<<event<<','<<id.value<<','<<mf->get_sub_partition_id()<<','<<at.value<<','
      <<mf->get_addr()<<','<<mf->get_data_size()<<','<<mf->is_write()<<'\n';
  }
  void push(mem_fetch *mf) {
    if(owned.size()>=limit)throw std::logic_error("GPU admission exceeded bridge ownership limit");
    const auto relative=logical(mf),page=relative/4096;
    if(!config->hbf_route_all&&relative>=config->hbf_size)throw std::invalid_argument("GPU HBF address outside capacity");
    if(cache) {
      if(mf->is_write())throw std::invalid_argument("write to read-only HBF cache");
      const auto id=admit(mf);
      if(cache_trace.is_open())cache_start.emplace(id,events.now());
      cache->read(id.value,relative,mf->get_data_size());
      return;
    }
    if (tokensim) {
      if (mf->is_write() || !tokensim_image.count(page) ||
          !mf->get_data_size() || mf->get_data_size() > 4096 - relative % 4096)
        throw std::invalid_argument("TokenSim replay requires a read within one initialized HBF page");
      const auto service = tokensim->service_time(Op::Read, mf->get_data_size());
      const Tick completion{checked_add(events.now().value, service.value)};
      const auto id = admit(mf);
      events.schedule_at(completion, EventPhase::Completion, [this, id, mf, completion] {
        complete(id, mf, completion);
      });
      return;
    }
    if (mf->is_write() && backend->configuration.values().address.interleave_bytes < 4096)
      throw std::invalid_argument("sub-page GPU stripes support read-only model images");
    auto& slot=map_page(page);
    GpuTraceRequest r;r.source=mf->get_sub_partition_id();
    const GlobalRequestId id=admit(mf);
    r.request={id,mf->is_write()?Op::Write:Op::Read,GlobalByteAddress{slot.address+relative%4096},
      mf->get_data_size(),slot.content,{}, {},events.now()};
    r.byte_mask=mf->get_access_byte_mask();
    if(slot.image.value)r.request.after.push_back(slot.image);
    if(mf->is_write()) {
      auto batch=write_content.find(page);
      if(batch==write_content.end())batch=write_content.emplace(page,++next_content).first;
      slot.content=batch->second;r.request.content=slot.content;
    }else if(slot.content)r.request.expected_content=slot.content;
    controller->enqueue(std::move(r));
  }
  GlobalRequestId admit(mem_fetch *mf) {
    const GlobalRequestId id{++next_id};
    if(observations.out.is_open() && !mf->is_write())++observations.outstanding_reads;
    owned.emplace(id,mf);++admitted;if(mf->get_data_size()==32)++sector_requests;
    max_owned=std::max<std::uint64_t>(max_owned,owned.size());log("INGRESS",id,mf,events.now());
    return id;
  }
  void finish(GlobalRequestId id,const GpuRequestResult& result) {
    auto item=owned.find(id);
    if(!result.success) {
      ++failed;std::ostringstream reason;
      reason<<"EventLab final failure id="<<id.value<<" reason="<<result.reason;
      if(item!=owned.end())log("FAILED",id,item->second,result.completed);
      // mem_fetch has no error response protocol. Never fake a successful reply.
      throw std::runtime_error(reason.str());
    }
    if(cache) {
      auto node=hbf_pending.extract(id);
      if(!node.empty()) {node.mapped()();return;}
    }
    if(item==owned.end())return; // explicit image transaction, not a GPU mf
    complete(id,item->second,result.completed);
  }
  void complete(GlobalRequestId id,mem_fetch *mf,Tick at) {
    ++completed;
    if(mf->is_write())write_content.erase(logical(mf)/4096);
    if(mf->get_access_type()!=L1_WRBK_ACC&&mf->get_access_type()!=L2_WRBK_ACC)mf->set_reply();
    returns[mf->get_sub_partition_id()].push_back({id,mf});
    std::size_t queued=0;for(const auto& source:returns)queued+=source.second.size();
    max_return_queue=std::max<std::uint64_t>(max_return_queue,queued);
    log("COMPLETED",id,mf,at);
  }
  void retire_history() {
    if(tokensim || busy())return;
    if(!image_dependencies_retired) {
      for(auto& item:mapping)item.second.image={};
      image_dependencies_retired=true;
    }
    const auto removed=controller->retire_completed_history();
    if(removed)std::fprintf(stderr,"EVENTLAB_HISTORY_RETIRED requests=%zu cumulative_completed=%llu\n",
      removed,static_cast<unsigned long long>(controller->statistics().completed));
  }
  void advance(double seconds) {
    if(!std::isfinite(seconds)||seconds<0)throw std::invalid_argument("invalid GPU time");
    // GPGPU-Sim resets domain clocks between kernels. Preserve a monotonic
    // EventLab epoch; its prior kernel must have drained before this reset.
    if(last_seconds>=0&&seconds<last_seconds) {
      if(busy())
        throw std::logic_error("GPU clock reset with in-flight HBF work");
      retire_history();
      epoch+=last_seconds+1.0L/gpu->get_config().get_dram_freq();
    }
    last_seconds=seconds;
    const long double ps=(epoch+seconds)*1.0e12L;
    if(ps>std::numeric_limits<std::uint64_t>::max())throw std::overflow_error("GPU timestamp overflow");
    sampled=Tick{static_cast<std::uint64_t>(std::floor(ps))};
    // Leave the sampled endpoint open for this GPU cycle's arrivals. This
    // preserves the latest EventQueue's normal/deadline settlement semantics.
    if (tokensim) {
      if (tokensim_max_tick && *tokensim_max_tick < sampled)
        throw EventLimitReached("TokenSim replay run.max_tick_ps reached");
      while (auto next = events.next_time()) {
        if (!(*next < sampled)) break;
        events.run_next();
      }
      events.advance_idle_to(sampled);
    } else {
      backend->advance_open(sampled);
      if(cache)cache->tick();
    }
  }
  mem_fetch *pop(unsigned source) {
    auto found=returns.find(source);if(found==returns.end()||found->second.empty())return nullptr;
    auto result=found->second.front();found->second.pop_front();
    log("RETURNED",result.first,result.second,sampled);
    if(gpu_returns.is_open())
      gpu_returns<<result.first.value<<','<<gpu->gpu_tot_sim_cycle+gpu->gpu_sim_cycle
                 <<','<<result.second->get_addr()<<'\n';
    if(observations.out.is_open() && !result.second->is_write())--observations.outstanding_reads;
    owned.erase(result.first);++returned;
    if(found->second.empty())returns.erase(found);
    return result.second;
  }
  bool busy() const {
    if(cache && (cache->busy() || !hbf_pending.empty() || !hbm_pending.empty()))return true;
    if (tokensim) return !owned.empty() || events.pending();
    return !owned.empty()||!controller->drained()||!host->activity().drained()||!device->activity().drained();
  }
  void print(FILE *fp) {
    print_cache(fp);
    if(observations.out.is_open())observations.out.flush();
    if(gpu_returns.is_open())gpu_returns.flush();
    // Accel-Sim normally reports at each kernel boundary while its clock is
    // cumulative. Retire there as well as on a clock reset.
    retire_history();
    std::fprintf(fp,"\n========= EventLab Live GPU Backend =========\n");
    std::fprintf(fp,"EVENTLAB_GPU admitted=%llu completed=%llu returned=%llu failed=%llu owned=%zu sector32=%llu max_owned=%llu max_return_queue=%llu\n",
      (unsigned long long)admitted,(unsigned long long)completed,(unsigned long long)returned,(unsigned long long)failed,
      owned.size(),(unsigned long long)sector_requests,(unsigned long long)max_owned,(unsigned long long)max_return_queue);
    if (tokensim) {
      std::fprintf(fp, "EVENTLAB_TOKENSIM_RESULT reads=%llu drained=%d\n",
                   static_cast<unsigned long long>(completed), !busy());
      if (trace) trace.flush();
      return;
    }
    const auto& c=controller->statistics();const auto& d=device->statistics();const auto& h=host->statistics();
    std::fprintf(fp,"EVENTLAB_PAGE image_pages=%llu seeded_pages=%llu reads=%llu writes=%llu mshr_hits=%llu mapped=%zu incomplete=%llu\n",
      (unsigned long long)image_pages,(unsigned long long)seeded_pages,(unsigned long long)c.page_reads,(unsigned long long)c.page_writes,
      (unsigned long long)c.mshr_hits,mapping.size(),(unsigned long long)c.incomplete_writes);
    std::fprintf(fp,"EVENTLAB_DEVICE senses=%llu programs=%llu erases=%llu replay_passes=%llu attempt_errors=%llu tick_ps=%llu drained=%d\n",
      (unsigned long long)d.senses,(unsigned long long)d.programs,(unsigned long long)d.erases,(unsigned long long)h.replay_passes,
      (unsigned long long)h.attempt_errors,(unsigned long long)sampled.value,!busy());
    if(trace)trace.flush();
  }
};

hbf_eventlab_bridge_t::hbf_eventlab_bridge_t(const memory_config *c,gpgpu_sim *g):state(new implementation(c,g)){}
hbf_eventlab_bridge_t::~hbf_eventlab_bridge_t(){delete state;}
bool hbf_eventlab_bridge_t::full()const{
  return state->owned.size()>=state->limit || (state->cache && state->cache->full());
}
bool hbf_eventlab_bridge_t::cached()const{return bool(state->cache);}
void hbf_eventlab_bridge_t::kernel_boundary(){state->cache->kernel_boundary();}
mem_fetch* hbf_eventlab_bridge_t::peek_hbm(unsigned partition){
  auto& q=state->hbm_requests.at(partition);
  return q.empty()?nullptr:q.front();
}
void hbf_eventlab_bridge_t::take_hbm(unsigned partition){
  state->hbm_requests.at(partition).pop_front();
}
bool hbf_eventlab_bridge_t::finish_hbm(mem_fetch* mf){
  auto node=state->hbm_pending.extract(mf);
  if(node.empty())return false;
  ++state->hbm_completed;
  node.mapped()();
  return true;
}
void hbf_eventlab_bridge_t::ordinary_hbm(mem_fetch* mf){
  auto& bytes=mf->is_write()?state->ordinary_writes:state->ordinary_reads;
  bytes+=mf->get_data_size();
  if(state->ordinary_pages.insert(mf->get_addr()/4096).second &&
     state->ordinary_pages.size()>state->cache_layout.ordinary/4096)
    hbm::layout(state->cache_config,state->ordinary_pages.size()*4096ULL);
}
void hbf_eventlab_bridge_t::push(mem_fetch *mf){if(!state->diag_enabled){state->push(mf);return;}const auto t=implementation::DiagClock::now();state->push(mf);state->diag_push_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(implementation::DiagClock::now()-t).count();}
void hbf_eventlab_bridge_t::advance(double seconds){if(!state->diag_enabled){state->advance(seconds);return;}const auto t=implementation::DiagClock::now();state->advance(seconds);state->diag_advance_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(implementation::DiagClock::now()-t).count();state->diagnostic_periodic();}
mem_fetch *hbf_eventlab_bridge_t::pop_return_for(unsigned source){if(!state->diag_enabled)return state->pop(source);const auto t=implementation::DiagClock::now();auto* r=state->pop(source);state->diag_pop_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(implementation::DiagClock::now()-t).count();return r;}
bool hbf_eventlab_bridge_t::busy()const{if(!state->diag_enabled)return state->busy();const auto t=implementation::DiagClock::now();const bool r=state->busy();state->diag_busy_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(implementation::DiagClock::now()-t).count();return r;}
unsigned hbf_eventlab_bridge_t::channels_per_stack()const{return state->channels;}
void hbf_eventlab_bridge_t::print_stat(FILE *fp){state->print(fp);}
