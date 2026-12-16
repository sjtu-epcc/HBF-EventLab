#include "hbflab/backend.hpp"
#include "configured_reads.hpp"
#include <algorithm>
#include <map>
#include <set>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <chrono>
namespace hbflab {
using namespace hbf_eventlab;
namespace {
void require(bool okay, const char *why) {
  if (!okay)
    throw std::runtime_error(why);
}
} // namespace
ResolvedSimulationConfiguration resolve_backend_options(const BackendOptions &o) {
  if (o.media.configured()) return gpu_ra::resolved_media(o.media);
  if (o.resident_fragments < 64 ||
      !o.max_events_per_batch)
    throw std::invalid_argument("at least 64 resident fragments "
                                "and a positive event budget required");
  SimulationConfiguration c;
  c.device.geometry = o.geometry;
  if(o.geometry.host_channels>1) c.address.interleave_bytes=4096;
  c.device.capabilities = {256, 4, false, true};
  c.device.selected = {o.outstanding, Tick{10000000},
                       o.geometry.block_group_dlus()};
  c.execution = o.timing;
  c.host.writes = WriteCommandMode::Burst4096;
  c.host.hints = ReadHintMode::AllRegular;
  c.host.max_resident_fragments = o.resident_fragments;
  c.host.max_logical_fragments = 1000000000;
  c.run.max_tick = std::nullopt;
  c.run.events = {o.max_events_per_batch, 100000, 100000};
  return resolve_configuration(c);
}
// Producer parent aggregation and logical snapshot ordering. The single Session
// owns Host/Device, command splitting, admission, retries and physical replay.
struct TimingBackend::Impl {
  struct Range {
    std::uint64_t address, bytes, content;
  };
  struct Parent {
    std::uint64_t sequence = 0, arrival = 0, logical = 0;
    bool write = false, built = false, wait_counted = false, released = false,
         initialization = false;
    std::set<std::uint64_t> blocks;
    std::vector<Range> ranges;
    std::size_t next = 0, pending = 0;
    std::array<std::uint64_t, 64> tokens{};
    std::vector<PageWrite> updates;
    ReadResult result;
    bool done() const {
      return released && built && next == ranges.size() && !pending;
    }
  };
  BackendOptions options;
  // Opt-in wall-time diagnostics; never used for simulated time or scheduling.
  std::string profile_path;
  std::unique_ptr<RuntimeProfile> profile;
  std::unique_ptr<SimulationSession> session;
  ReferenceAddressLayout layout;
  std::uint64_t allocated = 0, next_global = 0, next_parent = 0,
                last_arrival = 0, programs = 0, executed = 0;
  std::size_t parent_limit = 0;
  bool streaming = false, poisoned = false, pumping = false,
       logical_failure = false;
  BackendStats stats;
  BudgetInterval interval;
  std::chrono::steady_clock::time_point interval_start;
  std::map<std::uint64_t, std::shared_ptr<Parent>> parents;
  std::map<GlobalRequestId, std::shared_ptr<Parent>> globals;
  std::map<std::uint64_t, std::uint64_t> versions;
  std::vector<std::array<std::uint64_t, 64>> contents;
  std::vector<bool> initialized;
  explicit Impl(BackendOptions o)
      : options(o),
        profile_path(std::getenv("HBFLAB_BACKEND_PROFILE") ? std::getenv("HBFLAB_BACKEND_PROFILE") : ""),
        profile(profile_path.empty() ? nullptr : std::make_unique<RuntimeProfile>()),
        session(std::make_unique<SimulationSession>(resolve_backend_options(o),nullptr,profile.get())),
        layout(o.geometry) {
    if (o.fail_program || o.fail_program_after != UINT64_MAX)
      session->set_program_outcome([this](const auto &) {
        return options.fail_program || programs++ >= options.fail_program_after
                   ? ProgramOutcome::FailedReusable
                   : ProgramOutcome::Success;
      });
    session->set_completion_handler([this](const GlobalCompletion &e) {
      const auto found = globals.find(e.result.id);
      require(found != globals.end(), "unknown or duplicate Global completion");
      auto p = found->second;
      globals.erase(found);
      --p->pending;
      ++stats.completed_globals;
      if (e.result.state != LogicalResult::Success) {
        logical_failure = true;
        // Stop the unregistered producer suffix. Accepted Globals keep running
        // until their final callbacks; a normal logical failure is not a
        // callback bug.
        for (auto &item : parents) {
          auto &abandoned = *item.second;
          abandoned.result.status = Status::BackendError;
          abandoned.next = abandoned.ranges.size();
          abandoned.built = abandoned.released = true;
        }
      }
      p->result.end_ps = std::max(p->result.end_ps, e.at.value);
      if (p->done() && p->write && p->result.status == Status::Ok) {
        if(p->updates.empty())contents.at(p->logical / 4096) = p->tokens;
        else for(const auto& u:p->updates)contents.at(u.logical/4096)=u.tokens;
        if (!p->initialization) {
          ++stats.writebacks;
          stats.replayed_pages += p->ranges.size();
        }
      }
      pump(true);
      session->request_yield();
    });
    session->set_input_capacity_handler([this](InputCapacity) {
      ++stats.capacity_feedback_calls;
      // A 4 KiB read releases 64 Host fragments. If every parent range has
      // already been registered, these notifications cannot admit any work.
      // Keep Global completion handoffs and the caller's exclusive watermark;
      // avoid 64 empty yield/resume/mailbox scans for a single page.
      if(options.coalesce_capacity_feedback && streaming && !globals.empty() &&
         std::none_of(parents.begin(),parents.end(),[](const auto& item) {
           return !item.second->built || item.second->next < item.second->ranges.size();
         })) { ++stats.capacity_feedback_elided; return; }
      pump(true);
      session->request_yield();
    });
  }
  ~Impl() { if(profile) {std::ofstream out(profile_path);profile->write_json(out);} }
  std::uint64_t now() const { return session->now().value; }
  std::uint64_t block_base(std::uint64_t address) const {
    const auto t = layout.logical_view({0, LocalByteAddress{address}});
    return layout.encode_logical({t.block, 0, 0}).value;
  }
  std::vector<std::uint64_t> block_pages(std::uint64_t address) const {
    const auto t = layout.logical_view({0, LocalByteAddress{address}});
    std::vector<std::uint64_t> pages;
    for (std::uint32_t page = 0; page < options.geometry.pages_per_block;
         ++page) {
      const auto at = layout.encode_logical({t.block, page, 0}).value;
      if (at < allocated && initialized.at(at/4096))
        pages.push_back(at);
    }
    return pages;
  }
  void validate_updates(const std::vector<PageWrite>& updates) const {
    if(updates.empty() || updates.size()>options.geometry.pages_per_block)throw std::invalid_argument("invalid batch size");
    std::set<std::uint64_t> seen;
    const auto block=block_base(updates.front().logical);
    for(const auto& u:updates)if(u.logical%4096 || u.logical>=allocated || !initialized.at(u.logical/4096) || block_base(u.logical)!=block || !seen.insert(u.logical).second)throw std::invalid_argument("invalid batch pages");
  }
  bool eligible(Parent &p) {
    if (p.arrival > now() || p.done())
      return false;
    p.released = true;
    for (const auto &item : parents) {
      const auto &older = *item.second;
      if (older.sequence >= p.sequence || older.done() ||
          (!older.write && !p.write))
        continue;
      for (auto block : p.blocks)
        if (older.blocks.count(block)) {
          if (!p.wait_counted) {
            p.wait_counted = true;
            ++stats.dependency_waits;
          }
          return false;
        }
    }
    if (!p.built) {
      if (p.write) {
        auto &content = versions[block_base(p.logical)];
        content = checked_add(content, 1);
        // Application block snapshot: unchanged real pages stay in
        // CapacityStore. This is normal Global input; Host still owns all
        // physical replay.
        for (auto at : block_pages(p.logical))
          p.ranges.push_back({at, 4096, content});
      } else
        for (auto &r : p.ranges)
          r.content = versions.at(block_base(r.address));
      p.built = true;
    }
    return p.next < p.ranges.size();
  }
  void pump(bool feedback) {
    if (logical_failure)
      return;
    if (pumping)
      return;
    pumping = true;
    try {
      for (const auto &item : parents) {
        auto p = item.second;
        if (!eligible(*p))
          continue;
        while (p->next < p->ranges.size()) {
          const auto &r = p->ranges[p->next];
          const auto capacity = session->input_capacity();
          if (capacity.limit &&
              r.bytes / 64 > capacity.limit - capacity.resident) {
            ++stats.backpressure;
            break;
          }
          const GlobalRequestId id{checked_add(next_global, 1)};
          GlobalRequest request{id, p->write ? Op::Write : Op::Read,
                                GlobalByteAddress{r.address}, r.bytes,
                                r.content};
          request.not_before = session->now();
          request.offered_at = Tick{p->arrival};
          if (!p->write)
            request.expected_content = r.content;
          const auto admitted = feedback ? session->try_submit_feedback(request)
                                         : session->try_submit(request);
          require(admitted.disposition != InputDisposition::TooLarge,
                  "Global exceeds resident budget");
          if (admitted.disposition == InputDisposition::Backpressured) {
            ++stats.backpressure;
            break;
          }
          next_global = id.value;
          globals.emplace(id, p);
          ++p->pending;
          ++p->next;
          ++stats.registered_globals;
          stats.registered_fragments += r.bytes / 64;
          stats.peak_registered_globals =
              std::max(stats.peak_registered_globals, globals.size());
          stats.peak_resident_fragments =
              std::max(stats.peak_resident_fragments,
                       session->input_capacity().resident);
        }
      }
      pumping = false;
    } catch (...) {
      pumping = false;
      throw;
    }
  }
  void continue_feedback() {
    pump(true);
    if (globals.empty() &&
        std::all_of(parents.begin(), parents.end(),
                    [](const auto &p) { return p.second->done(); }))
      session->request_yield();
  }
  void close_interval(const std::string& status) {
    if(!options.budget_observer || interval.reason.empty()) return;
    interval.end=session->executed_events();
    const auto peaks=session->observed_peaks();
    interval.peak_events=peaks.first; interval.peak_rounds=peaks.second;
    interval.globals=stats.registered_globals-interval.globals;
    interval.fragments=stats.registered_fragments-interval.fragments;
    interval.attempts=session->device().statistics().ingress_attempts-interval.attempts;
    interval.wall_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-interval_start).count();
    interval.status=status; options.budget_observer(interval); interval.reason.clear();
  }
  void limits(const char* reason, bool refresh_budget = true) {
    close_interval("completed");
    auto r = session->run_limits();
    if (refresh_budget) {
      r.events.total_events = checked_add(executed, options.max_events_per_batch);
      session->set_run_limits(r);
    }
    if(options.budget_observer) {
      const auto ordinal=interval.id+1;
      interval={};interval.id=ordinal;interval.reason=reason;interval.start=executed;interval.ceiling=r.events.total_events;
      interval.globals=stats.registered_globals; interval.fragments=stats.registered_fragments;
      interval.attempts=session->device().statistics().ingress_attempts;
      interval_start=std::chrono::steady_clock::now();
      session->reset_observed_peaks();
    }
  }
  void report(const SessionReport &r) {
    executed = r.run.events;
    if (r.run.status == RunStatus::LimitReached ||
        r.run.status == RunStatus::ModelError ||
        r.run.status == RunStatus::ImplementationError ||
        r.run.status == RunStatus::Stalled) {
      close_interval(to_string(r.run.status));
      throw std::runtime_error(std::string(to_string(r.run.status)) + ": " +
                               r.run.explanation);
    }
  }
  void drain_logical_failure() {
    if (!logical_failure)
      return;
    session->close_input();
    stats.input_closed = true;
    SessionReport final = session->run_to_completion();
    report(final);
    while (final.feedback_yield) {
      final = session->run_to_completion();
      report(final);
    }
    require(final.run.status == RunStatus::Completed && globals.empty() &&
                final.run.host.drained() && final.run.device.drained(),
            "logical failure left registered work undrained");
    throw std::runtime_error(
        "Host final logical failure; registered work drained");
  }
  bool advance(std::uint64_t bound) {
    require(!poisoned, "backend is poisoned");
    if (now() >= bound)
      return false;
    try {
      bool ready = false;
      std::optional<std::uint64_t> arrival;
      for (const auto &item : parents)
        if (!item.second->done()) {
          if (item.second->arrival <= now())
            ready = true;
          else if (!arrival || item.second->arrival < *arrival)
            arrival = item.second->arrival;
        }
      if (ready) {
        if (session->accepts_at_floor())
          pump(false);
        else if (session->can_resume_feedback())
          session->resume_feedback([this] { continue_feedback(); });
      }
      const auto before = executed;
      const auto next = session->next_event_time();
      if (arrival && *arrival < bound && (!next || *arrival <= next->value)) {
        if (*arrival > now())
          report(session->advance_before(Tick{*arrival}));
        drain_logical_failure();
        if (session->accepts_at_floor())
          pump(false);
        else if (session->can_resume_feedback())
          session->resume_feedback([this] { continue_feedback(); });
        return true;
      }
      if (!next || next->value >= bound)
        return false;
      if (bound == UINT64_MAX)
        report(session->advance_until_yield());
      else
        report(session->advance_before(Tick{bound}));
      drain_logical_failure();
      return executed != before;
    } catch (...) {
      poisoned = true;
      throw;
    }
  }
  std::shared_ptr<Parent> make_read(const TimedRead &input) {
    auto p = std::make_shared<Parent>();
    p->arrival = input.arrival_ps;
    p->sequence = next_parent = checked_add(next_parent, 1);
    p->result = {Status::Ok, input.arrival_ps, input.arrival_ps, 0};
    std::set<std::uint64_t> sectors;
    for (const auto &span : input.spans)
      for (auto sector = span.logical / 64;
           sector <= (span.logical + span.bytes - 1) / 64; ++sector)
        sectors.insert(sector);
    for (auto sector : sectors) {
      const auto address = sector * 64;
      p->blocks.insert(block_base(address));
      if (!p->ranges.empty() &&
          p->ranges.back().address + p->ranges.back().bytes == address &&
          address % 4096)
        p->ranges.back().bytes += 64;
      else
        p->ranges.push_back({address, 64, 0});
    }
    p->result.sectors = static_cast<std::uint32_t>(sectors.size());
    if (!input.spans.empty())
      ++stats.requests;
    stats.sectors += sectors.size();
    if (p->ranges.empty())
      p->built = true;
    return p;
  }
  bool valid(const TimedRead &input) const {
    if (input.spans.size() > max_spans)
      return false;
    std::uint64_t bytes = 0;
    for (const auto &span : input.spans) {
      bytes = checked_add(bytes, span.bytes);
      if (!span.bytes || span.bytes > max_read_bytes ||
          span.logical >= allocated || span.bytes > allocated - span.logical)
        return false;
      for(auto p=span.logical/4096;p<=(span.logical+span.bytes-1)/4096;++p)
        if(!initialized.at(p))return false;
    }
    return bytes <= max_read_bytes;
  }
  void wait() {
    while (advance(UINT64_MAX)) {
    }
    require(std::all_of(parents.begin(), parents.end(),
                        [](const auto &p) { return p.second->done(); }),
            "unfinished parent with no progress");
  }
  void wait_target(const std::shared_ptr<Parent>& parent) {
    require(options.target_parent_yield && !poisoned && parents.size()==1,"target parent state mismatch");
    require(parent->arrival==now(),"TARGET_ARRIVAL_MISMATCH");
    if(target_feedback_admission(session->accepts_at_floor(),session->can_resume_feedback()))
      session->resume_feedback([this]{pump(true);});
    else pump(false);
    while(!parent->done()) {
      const auto r=session->advance_until_yield();
      report(r);
      if(logical_failure || parent->result.status!=Status::Ok) throw std::runtime_error("target parent failed");
      if(!parent->done() && !r.feedback_yield && !r.next_event) throw std::runtime_error("target parent stalled");
    }
    require(parent->result.end_ps==now() && session->can_resume_feedback(),"TARGET_FRONTIER_OVERRUN");
  }
};
TimingBackend::TimingBackend(BackendOptions o)
    {
  if (!o.media.configured() && o.geometry.host_channels>1) {
    std::ostringstream ini;
    write_effective_configuration(ini,resolve_backend_options(o));
    o.media=gpu_ra::read_media_settings({{"effective_ini",ini.str()}});
  }
  if (o.media.configured()) {
    configured_=std::make_unique<gpu_ra::ConfiguredReads>(o.media);
    configured_observer_=std::move(o.budget_observer); configured_budget_=o.max_events_per_batch;
    if(configured_observer_) configured_->media().reset_peaks();
  }
  else impl_=std::make_unique<Impl>(o);
}
void TimingBackend::close_configured_interval(const char* reason,std::chrono::steady_clock::time_point start) {
    if(!configured_observer_) return;
    auto& media=configured_->media();
    BudgetInterval interval;
    interval.reason=reason;interval.id=++interval_id_;interval.start=interval_start_;interval.end=media.executed();
    interval.ceiling=checked_add(interval_start_,configured_budget_);
    const auto peaks=media.peaks();interval.peak_events=peaks.first;interval.peak_rounds=peaks.second;
    interval.wall_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count();
    const auto globals=media.registered(),fragments=media.fragments(),attempts=media.device().statistics().ingress_attempts;
    interval.globals=globals-prior_globals_;interval.fragments=fragments-prior_fragments_;interval.attempts=attempts-prior_attempts_;
    prior_globals_=globals;prior_fragments_=fragments;prior_attempts_=attempts;
    interval.status=interval.end<=interval.ceiling?"completed":"limit_reached";
    configured_observer_(interval);
    if(interval.end>interval.ceiling) throw std::runtime_error("configured interval event budget exceeded");
    interval_start_=interval.end;media.reset_peaks();
}
bool target_feedback_admission(bool open,bool continuation) {
  if(open) return false;
  if(continuation) return true;
  throw std::runtime_error("TARGET_ADMISSION_FLOOR_CLOSED");
}
TimingBackend::~TimingBackend() = default;
std::uint64_t TimingBackend::now_ps() const {
  if (configured_) return configured_->now();
 return impl_->now(); }
bool TimingBackend::drained() const {
  if (configured_) return configured_->drained();

  const auto &s = *impl_;
  return !s.poisoned && s.parents.empty() && s.globals.empty() &&
         s.session->host().activity().drained() &&
         s.session->device().activity().drained() &&
         !s.session->next_event_time();
}
BackendStats TimingBackend::statistics() const {
  if (configured_) return configured_->stats();

  auto out = impl_->stats;
  out.device = impl_->session->device().statistics();
  out.host = impl_->session->host().statistics();
  return out;
}
void TimingBackend::reserve_gap(std::uint64_t bytes) {
  if (configured_) return configured_->gap(bytes);

  auto& s=*impl_;
  require(!s.streaming && !s.poisoned && !s.stats.input_closed,"gap reservation unavailable");
  const auto group=std::uint64_t(s.options.geometry.block_group_dlus())*4096;
  if(!bytes || bytes%group || s.allocated%group || bytes>s.options.geometry.channel_bytes()-s.allocated)
    throw std::invalid_argument("gap must preserve whole block groups and fit capacity");
  s.contents.resize((s.allocated+bytes)/4096);
  s.initialized.resize((s.allocated+bytes)/4096,false);
  s.allocated+=bytes;
}
std::uint64_t TimingBackend::reserve(std::uint64_t bytes) {
  if (configured_) {
    if(!configured_observer_) return configured_->reserve(bytes);
    if(!bytes || bytes%4096) throw std::invalid_argument("invalid image reservation");
    std::uint64_t base=0;
    for(std::uint64_t at=0;at<bytes;at+=4096) {
      const auto start=std::chrono::steady_clock::now();
      const auto page=configured_->reserve(4096);if(!at) base=page;
      close_configured_interval("initialization_write",start);
    }
    return base;
  }

  auto &s = *impl_;
  require(!s.streaming && !s.poisoned && !s.stats.input_closed,
          "backend unavailable for reservation");
  if (!bytes || bytes % 4096 ||
      bytes > s.options.geometry.channel_bytes() - s.allocated)
    throw std::invalid_argument("reservation must fit whole DLUs");
  const auto base = s.allocated;
  try {
    for (std::uint64_t offset = 0; offset < bytes; offset += 4096) {
      s.limits("initialization_write");
      auto p = std::make_shared<Impl::Parent>();
      p->sequence = ++s.next_parent;
      p->arrival = now_ps();
      p->write = true;
      p->initialization = true;
      p->built = true;
      p->logical = base + offset;
      auto &content = s.versions[s.block_base(base + offset)];
      if (!content)
        content = 1;
      p->ranges.push_back({base + offset, 4096, content});
      p->result = {Status::Ok, now_ps(), now_ps(), 0};
      for (unsigned i = 0; i < 64; ++i)
        p->tokens[i] = (base + offset) / 64 + i + 1;
      s.contents.push_back({});
      s.initialized.push_back(true);
      s.parents.emplace(1, p);
      if(s.options.target_parent_yield) s.wait_target(p); else s.wait();
      s.parents.clear();
    }
    s.allocated += bytes;
  } catch (...) {
    s.poisoned = true;
    throw;
  }
  return base;
}
std::uint64_t TimingBackend::reserve_selected_pages(std::uint64_t bytes) {
  if(configured_) return reserve(bytes);
  const auto base = reserve(bytes);
  // Observe the transition to inference under the same absolute event ceiling.
  impl_->limits("post_initialization", false);
  return base;
}
TargetFrontier TimingBackend::target_frontier() const {
  if (configured_) {
    auto& m=configured_->media(); m.begin_reads();
    auto next=m.next_time();
    return {m.now(),m.executed(),next?std::optional<std::uint64_t>(next->value):std::nullopt,
            true,true,m.host().activity().drained(),m.device().activity().drained()};
  }

  auto& s=*impl_;
  require(s.options.target_parent_yield && !s.poisoned,"target frontier unavailable");
  const auto next=s.session->next_event_time();
  return {s.now(),s.session->executed_events(),next?std::optional<std::uint64_t>(next->value):std::nullopt,
          s.session->accepts_at_floor(),s.session->can_resume_feedback(),
          s.session->host().activity().drained(),s.session->device().activity().drained()};
}
ReadResult TimingBackend::target_read(std::uint64_t id,std::uint64_t offered,std::uint64_t logical,std::uint32_t bytes) {
  if (configured_) {const auto start=std::chrono::steady_clock::now();auto r=configured_->target(id,offered,logical,bytes);close_configured_interval("target_read",start);return r;}

  auto& s=*impl_;
  require(s.options.target_parent_yield && !s.stats.input_closed && !s.poisoned && !s.streaming &&
          s.parents.empty() && s.globals.empty() && id,"target read state mismatch");
  require(offered==s.now() && offered!=UINT64_MAX,"TARGET_ARRIVAL_MISMATCH");
  const TimedRead input{offered,{{logical,bytes}}};
  require(s.valid(input) && bytes==4096 && logical%4096==0,"invalid target page");
  s.limits("target_read");
  auto p=s.make_read(input);s.parents.emplace(id,p);
  try {s.wait_target(p);} catch(...) {s.poisoned=true;throw;}
  const auto result=p->result;s.parents.clear();return result;
}
void TimingBackend::advance_target_compute_to(std::uint64_t frontier) {
  if (configured_) return configured_->media().advance_compute(frontier);

  auto& s=*impl_;
  require(s.options.target_parent_yield && !s.poisoned && !s.streaming && !s.stats.input_closed &&
          s.parents.empty() && s.globals.empty(),"target compute state mismatch");
  require(frontier!=UINT64_MAX && frontier>=s.now(),"TARGET_TICK_REGRESSION");
  while(s.now()<frontier) {
    const auto r=s.session->advance_before(Tick{frontier});s.report(r);
    require(s.now()<=frontier && (s.now()==frontier || r.feedback_yield),"TARGET_FRONTIER_OVERRUN");
  }
}
void TimingBackend::finish_target() {
  if (configured_) {const auto start=std::chrono::steady_clock::now();configured_->finish();close_configured_interval("finish_tail",start);return;}

  auto& s=*impl_;
  require(s.options.target_parent_yield && !s.poisoned && !s.streaming && !s.stats.input_closed &&
          s.parents.empty() && s.globals.empty(),"target finish has pending work");
  s.limits("finish_tail");s.session->close_input();
  auto r=s.session->run_to_completion();s.report(r);
  while(r.feedback_yield) { r=s.session->run_to_completion();s.report(r); }
  require(r.run.status==RunStatus::Completed && r.run.workload_success && r.run.host.drained() && r.run.device.drained(),
          "target terminal drain failed");
  s.stats.input_closed=true;s.close_interval("completed");
}
std::vector<ReadResult>
TimingBackend::read_batch(const std::vector<TimedRead> &inputs) {
  if (configured_) {const auto start=std::chrono::steady_clock::now();auto r=configured_->batch(inputs);close_configured_interval("read_batch",start);return r;}

  auto &s = *impl_;
  require(!s.streaming && !s.poisoned && !s.stats.input_closed,
          "backend unavailable for synchronous reads");
  if (inputs.empty() || inputs.size() > max_threads)
    throw std::invalid_argument("invalid parent count");
  auto previous = now_ps();
  bool invalid = false;
  for (const auto &input : inputs) {
    if (input.arrival_ps < previous || input.arrival_ps == UINT64_MAX)
      throw std::invalid_argument("unsorted or late arrival");
    previous = input.arrival_ps;
    invalid |= !s.valid(input);
  }
  if (invalid)
    return std::vector<ReadResult>(
        inputs.size(), {Status::InvalidRange, now_ps(), now_ps(), 0});
  s.limits("read_batch");
  std::vector<std::shared_ptr<Impl::Parent>> work;
  for (const auto &input : inputs) {
    auto p = s.make_read(input);
    work.push_back(p);
    s.parents.emplace(work.size(), p);
  }
  try {
    s.wait();
  } catch (...) {
    s.poisoned = true;
    throw;
  }
  std::vector<ReadResult> results;
  for (auto p : work)
    results.push_back(p->result);
  s.parents.clear();
  return results;
}
ReadResult TimingBackend::read(std::uint64_t logical, std::uint32_t bytes,
                               std::uint64_t gap) {
  return read_batch({{checked_add(now_ps(), gap), {{logical, bytes}}}}).front();
}
WriteResult
TimingBackend::write_page(std::uint64_t logical,
                          const std::array<std::uint64_t, 64> &tokens) {
  return write_pages({{logical,tokens}});
}
WriteResult TimingBackend::write_pages(const std::vector<PageWrite>& updates) {
  if (configured_) throw std::logic_error("configured weight images are read-only");

  auto &s = *impl_;s.validate_updates(updates);
  const auto logical=updates.front().logical;const auto& tokens=updates.front().tokens;
  require(!s.streaming && !s.poisoned && !s.stats.input_closed,
          "backend unavailable for synchronous writes");
  if (logical % 4096 || logical >= s.allocated || !s.initialized.at(logical/4096))
    throw std::invalid_argument("write requires a reserved page");
  s.limits("write_pages");
  auto p = std::make_shared<Impl::Parent>();
  p->write = true;
  p->logical = logical;
  p->tokens = tokens;
  p->updates=updates;
  p->arrival = now_ps();
  p->sequence = ++s.next_parent;
  p->blocks.insert(s.block_base(logical));
  p->result = {Status::Ok, now_ps(), now_ps(), 0};
  s.parents.emplace(1, p);
  try {
    s.wait();
  } catch (...) {
    s.poisoned = true;
    throw;
  }
  WriteResult result{p->result.status, p->result.begin_ps, p->result.end_ps,
                     static_cast<std::uint32_t>(p->ranges.size())};
  s.parents.clear();
  return result;
}
void TimingBackend::begin_stream(std::size_t limit) {
  if (configured_) return configured_->begin(limit);

  auto &s = *impl_;
  require(!s.streaming && drained() && !s.stats.input_closed,
          "stream requires drained backend");
  if (!limit || limit > 8192)
    throw std::invalid_argument("invalid parent bound");
  s.limits("begin_stream");
  s.streaming = true;
  s.parent_limit = limit;
  s.last_arrival = now_ps();
}
void TimingBackend::submit_read(std::uint64_t id, const TimedRead &input) {
  if (configured_) return configured_->submit_stream(id,input);

  auto &s = *impl_;
  require(s.streaming && !s.poisoned, "no valid stream");
  if (!id || s.parents.count(id) || s.parents.size() >= s.parent_limit ||
      input.arrival_ps == UINT64_MAX || input.arrival_ps < s.last_arrival ||
      input.arrival_ps <= now_ps() || input.spans.empty() || !s.valid(input))
    throw std::invalid_argument("invalid stream read");
  auto p = s.make_read(input);
  s.parents.emplace(id, p);
  s.last_arrival = input.arrival_ps;
}
void TimingBackend::submit_write(std::uint64_t id, std::uint64_t arrival,
                                 std::uint64_t logical,
                                 const std::array<std::uint64_t, 64> &tokens) {
  submit_write_batch(id,arrival,{{logical,tokens}});
}
void TimingBackend::submit_write_batch(std::uint64_t id,std::uint64_t arrival,const std::vector<PageWrite>& updates) {
  if (configured_) throw std::logic_error("configured weight images are read-only");

  if(updates.empty())throw std::invalid_argument("empty batch");
  const auto logical=updates.front().logical;const auto& tokens=updates.front().tokens;
  auto &s = *impl_;
  s.validate_updates(updates);
  require(s.streaming && !s.poisoned, "no valid stream");
  if (!id || s.parents.count(id) || s.parents.size() >= s.parent_limit ||
      arrival == UINT64_MAX || arrival < s.last_arrival ||
      arrival <= now_ps() || logical % 4096 || logical >= s.allocated || !s.initialized.at(logical/4096))
    throw std::invalid_argument("invalid stream write");
  auto p = std::make_shared<Impl::Parent>();
  p->write = true;
  p->logical = logical;
  p->tokens = tokens;
  p->updates=updates;
  p->arrival = arrival;
  p->sequence = ++s.next_parent;
  p->blocks.insert(s.block_base(logical));
  p->result = {Status::Ok, arrival, arrival, 0};
  s.parents.emplace(id, p);
  s.last_arrival = arrival;
}
bool TimingBackend::advance_before(std::uint64_t bound) {
  if (configured_) {const auto start=std::chrono::steady_clock::now();auto advanced=configured_->advance(bound);close_configured_interval("advance",start);return advanced;}

  require(impl_->streaming, "no stream");
  return impl_->advance(bound);
}
std::vector<StreamReadResult> TimingBackend::take_completed() {
  if (configured_) return configured_->completed();

  auto &s = *impl_;
  require(s.streaming && !s.poisoned, "no valid stream");
  std::vector<StreamReadResult> out;
  for (auto i = s.parents.begin(); i != s.parents.end();)
    if (!i->second->write && i->second->done()) {
      out.push_back({i->first, i->second->result});
      i = s.parents.erase(i);
    } else
      ++i;
  return out;
}
std::vector<StreamWriteResult> TimingBackend::take_completed_writes() {
  if (configured_) return {};

  auto &s = *impl_;
  require(s.streaming && !s.poisoned, "no valid stream");
  std::vector<StreamWriteResult> out;
  for (auto i = s.parents.begin(); i != s.parents.end();) {
    auto p = i->second;
    if (p->write && p->done()) {
      out.push_back({i->first,
                     {p->result.status, p->result.begin_ps, p->result.end_ps,
                      static_cast<std::uint32_t>(p->ranges.size())}});
      i = s.parents.erase(i);
    } else
      ++i;
  }
  return out;
}
void TimingBackend::end_stream() {
  if (configured_) return configured_->end();

  auto &s = *impl_;
  require(s.streaming && drained(), "stream has unfinished work/results");
  s.streaming = false;
}
void TimingBackend::finish() {
  if (configured_) {const auto start=std::chrono::steady_clock::now();configured_->finish();close_configured_interval("finish_tail",start);return;}

  auto &s = *impl_;
  require(!s.streaming && drained(),
          "finish requires drained producers and media");
  if (s.stats.input_closed)
    return;
  if(s.options.budget_observer) s.limits("finish_tail");
  s.session->close_input();
  const auto r = s.session->run_to_completion();
  s.report(r);
  require(r.run.status == RunStatus::Completed && r.run.workload_success &&
              r.run.host.drained() && r.run.device.drained(),
          "closed session failed to drain");
  s.stats.input_closed = true;
  s.close_interval("completed");
}
} // namespace hbflab
