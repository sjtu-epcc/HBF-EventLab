#include "hbf_eventlab/runtime/simulation_session.hpp"
#include <algorithm>
#include <deque>
#include <limits>

namespace hbf_eventlab {
namespace {
// Guarded read timing over runs of fragments. All values are picoseconds.
constexpr auto missing=std::numeric_limits<std::uint64_t>::max();
struct IdleReadPage {
    PhysicalNandAddress address;
    std::uint32_t fragments;
    bool hit;
};
struct IdleCacheAction {
    PhysicalNandAddress address;
    bool fill;
    std::optional<std::uint32_t> slot = {};
};
struct WavePage {
    std::size_t parent;
    IdleReadPage page;
    std::uint64_t release = missing;
    std::uint64_t last_release = 0;
};
struct WaveRun {
    std::size_t page;
    std::uint64_t count, ready, step;
    bool tail;
};
using WaveTimes = std::vector<std::uint64_t>;

void wave_ingress(const std::vector<WavePage>& pages, std::vector<WaveRun>& runs,
                  std::uint64_t serialization, std::uint64_t propagation) {
    // FCFS sends the regular prefix. TailBatch waits for the preceding
    // command's acceptance, which can leave one slot for another parent.
    struct Pending {
        std::size_t page;
        std::uint64_t remaining;
    };
    std::vector<std::vector<Pending>> queues;
    for (std::size_t i = 0; i < pages.size(); ++i) {
        auto parent = pages[i].parent;
        if (queues.size() <= parent) queues.resize(parent + 1);
        queues[parent].push_back({i, pages[i].page.fragments});
    }
    std::vector<std::size_t> position(queues.size());
    std::vector<std::uint64_t> accepted(queues.size());
    std::uint64_t now = 0;
    while (true) {
        auto wake = missing;
        bool issued = false;
        for (std::size_t parent = 0; parent < queues.size(); ++parent) {
            auto& cursor = position[parent];
            auto& queue = queues[parent];
            if (cursor == queue.size()) continue;
            auto& pending = queue[cursor];
            const bool last_page = cursor + 1 == queue.size();
            const bool tail = last_page && pending.remaining == 1;
            if (tail && accepted[parent] > now) {
                wake = std::min(wake, accepted[parent]);
                continue;
            }
            auto count = pending.remaining - (last_page && !tail ? 1 : 0);
            if (wake != missing) count = std::min(count, (wake - now + serialization - 1) / serialization);
            runs.push_back({pending.page, count, now + serialization + propagation, serialization, tail});
            now += count * serialization;
            accepted[parent] = now + propagation;
            pending.remaining -= count;
            if (!pending.remaining) ++cursor;
            issued = true;
            break;
        }
        if (issued) continue;
        if (wake == missing) return;
        now = wake;
    }
}

void wave_releases(std::vector<WavePage>& pages, const std::vector<WaveRun>& runs,
                   std::uint64_t threshold, std::uint64_t window) {
    std::vector<std::size_t> waiting;
    std::uint64_t count = 0, deadline = missing;
    auto flush = [&](std::uint64_t at) {
        for (auto index : waiting) {
            pages[index].release = std::min(pages[index].release, at);
            pages[index].last_release = at;
        }
        waiting.clear();
        count = 0;
        deadline = missing;
    };
    for (const auto& run : runs) {
        auto at = run.ready;
        auto remaining = run.count;
        if (deadline < at) flush(deadline);
        if (pages[run.page].page.hit) {
            if (run.tail && count) flush(at);
            continue;
        }
        while (remaining) {
            if (!count) deadline = at + window;
            if (deadline < at) {
                flush(deadline);
                continue;
            }
            const auto count_before_deadline = 1 + (deadline - at) / run.step;
            const auto take = std::min({remaining, threshold - count, count_before_deadline});
            waiting.push_back(run.page);
            count += take;
            remaining -= take;
            const auto last = at + (take - 1) * run.step;
            if (count == threshold || (run.tail && !remaining)) flush(last);
            else if (remaining) flush(deadline);
            at += take * run.step;
        }
    }
    if (count) flush(deadline);
}

struct WaveCredits {
    std::uint64_t at, count, step;
};
void wave_egress(std::vector<WaveRun> streams, const std::vector<WavePage>& pages,
                 std::uint64_t service, std::uint64_t propagation, std::size_t capacity,
                 WaveTimes& results, std::uint64_t& batches,
                 std::vector<std::vector<WaveCredits>>& admissions,
                 std::vector<WaveCredits>& returned) {
    // Streams are in acceptance order. With earlier streams consumed, a
    // ready prefix can occupy the link continuously. Near an out-of-order
    // readiness boundary, model the actual bounded Egress credits.
    struct Cursor { std::uint64_t sent = 0, admitted = 0; };
    std::vector<Cursor> cursors(streams.size());
    std::deque<std::uint64_t> deliveries;
    std::size_t occupied = 0, first = 0;
    auto ready_at = [](const WaveRun& run, std::uint64_t offset) {
        return run.ready + offset * run.step;
    };
    auto now = std::uint64_t{0}, busy_until = std::uint64_t{0};
    auto wake = missing;
    while (first < streams.size()) {
        while (!deliveries.empty() && deliveries.front() <= now) {
            deliveries.pop_front();
            --occupied;
        }
        wake = missing;
        for (std::size_t i = first; i < streams.size() && occupied < capacity; ++i) {
            const auto& run = streams[i];
            auto& c = cursors[i];
            if (c.admitted == run.count) continue;
            const auto next = ready_at(run, c.admitted);
            if (next > now) {
                wake = std::min(wake, next);
                continue;
            }
            const auto ready = run.step ? std::min(run.count, 1 + (now - run.ready) / run.step) : run.count;
            const auto take = std::min<std::uint64_t>(ready - c.admitted, capacity - occupied);
            c.admitted += take;
            occupied += take;
            if (take) admissions[run.page].push_back({now, take, 0});
            if (c.admitted < run.count) wake = std::min(wake, ready_at(run, c.admitted));
        }
        bool advanced = false;
        if (now >= busy_until) {
            for (std::size_t i = first; i < streams.size(); ++i) {
                const auto& run = streams[i];
                auto& c = cursors[i];
                if (c.sent == c.admitted) continue;
                auto take = std::uint64_t{1};
                std::uint64_t refills = 0;
                // With a full Egress and the oldest sequence ready at every
                // credit release, all freed slots go to this stream. Leave
                // its last few sends to normal arbitration near the boundary.
                const auto first_release = deliveries.empty() ? now + service + propagation : deliveries.front();
                if (occupied == capacity && c.admitted - c.sent >= 2 &&
                    c.admitted < run.count && run.step <= service &&
                    ready_at(run, c.admitted) <= first_release) {
                    take = run.count - c.admitted;
                    // A younger run can also use a gap while an older page
                    // is sensing. Stop before that page could claim credit.
                    for (auto older = first; older < i; ++older) {
                        const auto& previous = cursors[older];
                        if (previous.admitted == streams[older].count) continue;
                        const auto eligible = ready_at(streams[older], previous.admitted);
                        const auto until = eligible > now ? (eligible - now) / service : 0;
                        take = std::min(take, until);
                    }
                    if (take > 1) refills = take + deliveries.size() - 1;
                }
                if (take < 2) {
                    take = 1;
                    refills = 0;
                }
                returned.push_back({now + service + propagation, take, service});
                busy_until = now + take * service;
                auto& done = results[pages[run.page].parent];
                done = std::max(done, busy_until + propagation);
                if (take > 1) {
                    deliveries.clear();
                    c.admitted += refills;
                    if (refills) admissions[run.page].push_back({first_release, refills, service});
                    now = busy_until;
                    advanced = true;
                }
                deliveries.push_back(busy_until + propagation);
                c.sent += take;
                ++batches;
                while (first < streams.size() && cursors[first].sent == streams[first].count) ++first;
                if (first == streams.size()) return;
                break;
            }
        }
        if (advanced) continue;
        auto next = busy_until > now ? busy_until : missing;
        if (!deliveries.empty()) next = std::min(next, deliveries.front());
        if (occupied < capacity && wake > now) next = std::min(next, wake);
        if (next == missing || next <= now) throw std::logic_error("read wave lost a FIFO wakeup");
        now = next;
    }
}
using WavePageKey = std::pair<PhysicalBlockKey,std::uint32_t>;

WavePageKey wave_page_key(PhysicalNandAddress address) {
    return {block_of(address), address.page};
}

struct WaveResidence {
    PhysicalNandAddress address;
    bool hit;
    std::uint64_t release, last_accept = 0, last_admit = 0, fragments = 0;
    std::vector<WaveCredits> accepts, admits;
};

std::uint64_t credits_at(const std::vector<WaveCredits>& credits, std::uint64_t at, bool inclusive) {
    std::uint64_t result = 0;
    for (const auto& credit : credits) {
        if (credit.at > at || (!inclusive && credit.at == at)) continue;
        const auto elapsed = at - credit.at - (inclusive ? 0 : 1);
        result += credit.step ? std::min(credit.count, 1 + elapsed / credit.step) : credit.count;
    }
    return result;
}

std::uint64_t next_credit(const std::vector<WaveCredits>& credits, std::uint64_t at) {
    auto next = missing;
    for (const auto& credit : credits) {
        if (credit.at > at) next = std::min(next, credit.at);
        else if (credit.step) {
            const auto offset = (at - credit.at) / credit.step + 1;
            if (offset < credit.count) next = std::min(next, credit.at + offset * credit.step);
        }
    }
    return next;
}

using WaveResidences = std::map<WavePageKey,WaveResidence>;

struct WaveSense {
    std::uint64_t start;
    std::uint32_t slot;
    bool operator==(const WaveSense& other) const {
        return start == other.start && slot == other.slot;
    }
};

std::optional<std::map<WavePageKey,WaveSense>> place_wave_senses(
        const WaveResidences& states, const std::map<BankKey,std::vector<WavePageKey>>& banks,
        const BankCache& cache, std::uint64_t duration, bool& evicted_future_hit) {
    std::map<WavePageKey,WaveSense> result;
    evicted_future_hit = false;
    for (const auto& [bank, keys] : banks) {
        auto slots = cache.idle_slots(bank);
        std::array<std::uint64_t,2> filled_at{};
        auto bank_available = std::uint64_t{0};
        for (const auto& key : keys) {
            const auto& state = states.at(key);
            if (state.hit) continue;
            if (state.release == missing) return {};
            auto at = std::max(bank_available, state.release);
            auto release_after = [&](std::uint32_t i) {
                if (!slots[i].tag) return at;
                const auto previous = states.find(wave_page_key(*slots[i].tag));
                if (previous == states.end() || previous->second.admits.empty()) return at;
                const auto& page = previous->second;
                if (!page.hit) return filled_at[i] ? std::max(at, page.last_admit) : at;
                return credits_at(page.accepts, at, true) <= credits_at(page.admits, at, true) ?
                    at : next_credit(page.admits, at);
            };
            auto age = [&](std::uint32_t i) {
                auto last = filled_at[i];
                if (slots[i].tag) {
                    const auto previous = states.find(wave_page_key(*slots[i].tag));
                    if (previous != states.end() && previous->second.hit) {
                        for (const auto& span : previous->second.accepts) {
                            if (span.at > at) continue;
                            const auto offset = std::min(span.count - 1, (at - span.at) / span.step);
                            last = std::max(last, span.at + offset * span.step);
                        }
                    }
                }
                return std::pair{last, slots[i].age};
            };
            auto select = [&](bool after_egress) -> std::optional<std::uint32_t> {
                std::optional<std::uint32_t> victim;
                for (std::uint32_t i = 0; i < slots.size(); ++i) {
                    if (slots[i].tag) {
                        const auto previous = states.find(wave_page_key(*slots[i].tag));
                        if (previous != states.end() && !previous->second.admits.empty()) {
                            const auto& page = previous->second;
                            if (page.hit && credits_at(page.accepts, at, true) >
                                credits_at(page.admits, at, after_egress)) continue;
                            if (!page.hit && filled_at[i] && (page.last_admit > at ||
                                (page.last_admit == at && !after_egress))) continue;
                        }
                    }
                    if (!victim || std::tuple{slots[i].tag.has_value(), age(i), i} <
                                   std::tuple{slots[*victim].tag.has_value(), age(*victim), *victim})
                        victim = i;
                }
                return victim;
            };
            auto victim = select(false);
            while (!victim) {
                victim = select(true);
                if (victim) break;
                const auto next = std::min(release_after(0), release_after(1));
                if (next == missing || next <= at) return {};
                at = next;
                victim = select(false);
            }
            if (slots[*victim].tag) {
                const auto previous = states.find(wave_page_key(*slots[*victim].tag));
                if (previous != states.end() && previous->second.hit && previous->second.last_accept > at)
                    evicted_future_hit = true;
            }
            result.emplace(key, WaveSense{at, *victim});
            bank_available = at + duration;
            slots[*victim] = {state.address, 0};
            filled_at[*victim] = state.fragments > 1 ? bank_available : at;
        }
    }
    return result;
}

bool fits_wave_command_credits(const std::vector<WaveRun>& ingress,
                               const std::vector<WaveCredits>& returned, std::uint64_t credit) {
    // Acceptance n needs completion n-credit to have returned its command
    // credit. Both timings are linear between run boundaries.
    std::size_t departure = 0;
    std::uint64_t accepted = 0, departed = 0;
    for (const auto& run : ingress) {
        auto offset = std::min(run.count, credit > accepted ? credit - accepted : 0);
        accepted += run.count;
        while (offset < run.count) {
            const auto& span = returned.at(departure);
            const auto take = std::min(run.count - offset, span.count - departed);
            if (span.at + departed * span.step >= run.ready + offset * run.step ||
                span.at + (departed + take - 1) * span.step >= run.ready + (offset + take - 1) * run.step)
                return false;
            offset += take;
            departed += take;
            if (departed == span.count) {
                ++departure;
                departed = 0;
            }
        }
    }
    return true;
}

bool estimate_read_wave(std::vector<WavePage>& pages, const BankCache& cache,
                        const ExecutionConfiguration& config, WaveTimes& timing,
                        std::vector<IdleCacheAction>& actions, std::uint64_t& segments,
                        std::uint64_t command_credit) {
    const auto& link = config.ucie;
    const auto request = link.serialization(link.overhead.request_control_bytes).value;
    const auto response = link.serialization(link.overhead.response_control_bytes + host_unit_bytes).value;
    const auto sense_ticks = config.media_timing.sense.value;
    const auto cache_ticks = config.media_timing.cache_access.value;
    std::vector<WaveRun> ingress;
    wave_ingress(pages, ingress, request, link.overhead.request_fixed_latency.value);
    wave_releases(pages, ingress, config.read_dispatch.threshold, config.read_dispatch.wait.value);
    WaveResidences states;
    std::map<BankKey,std::vector<WavePageKey>> banks;
    for (const auto& run : ingress) {
        const auto& page = pages[run.page];
        const auto key = wave_page_key(page.page.address);
        auto [it, inserted] = states.try_emplace(key,
            WaveResidence{page.page.address,page.page.hit,page.release,0,0,0,{},{}});
        if (inserted) banks[bank_of(page.page.address)].push_back(key);
        auto& state = it->second;
        if (state.hit != page.page.hit) return false;
        state.release = std::min(state.release, page.release);
        state.fragments += run.count;
        state.last_accept = std::max(state.last_accept, run.ready + (run.count - 1) * run.step);
        if (state.hit) state.accepts.push_back({run.ready, run.count, run.step});
    }
    // With more pages than slots, a regular revisit can require re-sensing a
    // page whose first group already completed. This plan has one Sense per
    // distinct page. TailBatch's last fragment of a larger run may arrive
    // just after the first fragment of the next parent without such a revisit.
    std::map<BankKey,WavePageKey> prior;
    std::set<WavePageKey> visited;
    for (const auto& run : ingress) {
        const auto& page = pages[run.page].page;
        const auto bank = bank_of(page.address);
        if (banks.at(bank).size() <= cache.idle_slots(bank).size() ||
            (run.tail && page.fragments > 1)) continue;
        const auto key = wave_page_key(page.address);
        const auto previous_page = prior.find(bank);
        if (previous_page != prior.end() && previous_page->second == key) continue;
        if (!visited.insert(key).second) return false;
        prior.insert_or_assign(bank, key);
    }

    // Each pass feeds the actual Cache-to-Egress copy time back into the
    // Bank slot schedule. Nothing touches the native cache until agreement.
    std::optional<std::map<WavePageKey,WaveSense>> previous;
    for (std::size_t pass = 0; pass <= 2 * states.size() + 1; ++pass) {
        bool evicted_future_hit = false;
        const auto senses = place_wave_senses(states, banks, cache, sense_ticks, evicted_future_hit);
        if (!senses) return false;
        const bool settled = previous && *previous == *senses;
        WaveTimes estimate(timing.size());
        std::vector<std::pair<std::uint64_t,IdleCacheAction>> updates;
        std::vector<WaveRun> ready;
        std::set<WavePageKey> consumed;
        bool changed_dispatch = false;
        for (auto run : ingress) {
            const auto& page = pages[run.page];
            const auto key = wave_page_key(page.page.address);
            const auto& state = states.at(key);
            if (state.hit) {
                updates.push_back({run.ready + (run.count - 1) * run.step, {page.page.address, false}});
                run.ready += cache_ticks;
            } else {
                const auto& sense = senses->at(key);
                const auto done = sense.start + sense_ticks;
                if (std::max(page.last_release, run.ready + (run.count - 1) * run.step) >= done)
                    changed_dispatch = true;
                if (consumed.insert(key).second) {
                    updates.push_back({sense.start, {page.page.address, true, sense.slot}});
                    ready.push_back({run.page, 1, done, 0, false});
                    --run.count;
                }
                if (run.count) updates.push_back({done, {page.page.address, false}});
                run.ready = done + cache_ticks;
                run.step = 0;
            }
            if (run.count) ready.push_back(run);
        }
        if (settled && (evicted_future_hit || changed_dispatch)) return false;
        std::vector<std::vector<WaveCredits>> admissions(pages.size());
        std::vector<WaveCredits> returned;
        auto group_segments = std::uint64_t{0};
        wave_egress(std::move(ready), pages, response, link.overhead.response_fixed_latency.value,
                    config.buffers.egress.entries, estimate, group_segments, admissions, returned);
        if (settled) {
            if (!fits_wave_command_credits(ingress, returned, command_credit)) return false;
            // Same tick: cache pins/touches precede a virtual Sense issue.
            std::stable_sort(updates.begin(), updates.end(), [](const auto& a, const auto& b) {
                return std::tie(a.first, a.second.fill) < std::tie(b.first, b.second.fill);
            });
            for (const auto& update : updates) actions.push_back(update.second);
            for (std::size_t i = 0; i < estimate.size(); ++i)
                timing[i] = std::max(timing[i], estimate[i]);
            segments += group_segments;
            return true;
        }
        for (auto& [key, state] : states) {
            state.admits.clear();
            state.last_admit = 0;
        }
        for (std::size_t i = 0; i < pages.size(); ++i) {
            auto& state = states.at(wave_page_key(pages[i].page.address));
            for (const auto& span : admissions[i])
                state.last_admit = std::max(state.last_admit, span.at + (span.count - 1) * span.step);
            state.admits.insert(state.admits.end(), admissions[i].begin(), admissions[i].end());
        }
        previous = std::move(senses);
    }
    return false;
}

bool valid_cache_actions(const BankCache& cache,const std::vector<IdleCacheAction>& actions) {
    std::map<BankKey,std::array<IdleBankCacheSlot,2>> banks;
    for(const auto& action:actions) {
        const auto bank=bank_of(action.address);
        auto it=banks.find(bank);
        if(it==banks.end()) it=banks.emplace(bank,cache.idle_slots(bank)).first;
        auto& slots=it->second;
        if(action.fill) {
            if(!action.slot || *action.slot>=slots.size()) return false;
            slots[*action.slot].tag=action.address;
        } else if(std::none_of(slots.begin(),slots.end(),[&](const auto& slot) {
            return slot.tag && wave_page_key(*slot.tag)==wave_page_key(action.address);
        })) {
            return false;
        }
    }
    return true;
}
} // namespace

std::optional<ReadWaveReport> SimulationSession::try_run_read_wave(const std::vector<GlobalRequest>& input) {
    outside_execution();
    healthy();
    if (input.size()<2 || input.size()>32 || !started_ || input_closed_ || feedback_available_ ||
        host_.statistics_sink_ || device_.statistics_sink_ || host_.completion_ ||
        host_.input_capacity_handler_ || host_.trace_ || device_.trace_ ||
        !accepts_at_floor() || next_event_time() || !host_.activity().drained() || !device_.activity().drained())
        return {};

    const auto& values=config_.values();
    const auto& e=values.execution;
    const auto& geometry=config_.description().geometry();
    const auto& link=e.ucie;
    // The initial supported domain is the one validated against the detailed
    // dispatcher. Other profiles use the existing incremental submit API.
    if (geometry.host_channels!=16 || values.address.interleave_bytes!=host_unit_bytes ||
        e.sense_order!=SenseOrder::Accepted || e.nand_scheduler!="fcfs" || e.ucie_scheduler!="fifo" ||
        e.read_dispatch.policy!="window" || e.read_dispatch.threshold!=32 || e.read_dispatch.wait.value!=10000 ||
        link.effective_gbytes_per_second()!=94 || link.overhead.request_control_bytes!=16 ||
        link.overhead.response_control_bytes!=16 || link.overhead.request_fixed_latency.value!=100 ||
        link.overhead.response_fixed_latency.value!=100 || e.media_timing.cache_access.value!=100 ||
        e.media_timing.sense.value!=100000 || e.buffers.ingress.entries!=16 ||
        e.buffers.ingress.payload_bytes!=16384 || e.buffers.egress.entries!=8 || e.buffers.egress.payload_bytes!=512 ||
        values.host.send_policy!="fcfs" || values.host.hints!=ReadHintMode::TailBatch)
        return {};

    ReadWaveReport report;
    const auto start=now();
    const std::uint64_t stripe=geometry.host_channels*host_unit_bytes;
    const auto base=values.address.global_base.value;
    const auto span=checked_mul(geometry.host_channels,geometry.channel_bytes());
    const auto capacity=host_.input_capacity();
    std::vector<std::vector<WavePage>> channels(geometry.host_channels);
    std::set<GlobalRequestId> ids;
    for (std::size_t i=0;i<input.size();++i) {
        const auto& read=input[i];
        if (read.op!=Op::Read || !read.expected_content || read.group || !read.after.empty() ||
            read.not_before!=start || read.offered_at || host_.results_.count(read.id) || !ids.insert(read.id).second ||
            read.address.value<base || (read.address.value-base)%host_unit_bytes ||
            !read.bytes || read.bytes%host_unit_bytes || read.bytes>geometry.host_channels*dlu_bytes ||
            read.address.value-base>=span || read.bytes>span-(read.address.value-base))
            return {};
        report.fragments+=read.bytes/host_unit_bytes;
        if (capacity.limit && report.fragments>capacity.limit-capacity.resident) return {};
        for (std::uint64_t offset=0;offset<std::min(read.bytes,stripe);offset+=host_unit_bytes) {
            auto remaining=1+(read.bytes-offset-1)/stripe;
            auto first=GlobalByteAddress{read.address.value+offset};
            while (remaining) {
                const auto local=interleaver_.map(first);
                const auto logical=device_.layout_.logical_view(local);
                if (device_.capacity_.retired(logical.block) || device_.capacity_.quiesced(local)) return {};
                const auto view=device_.writes_.read_view(logical.block);
                if (!view.current_contents || view.replay!=ReplayPhase::Idle ||
                    view.preparation==BlockPreparation::ErasePending) return {};
                const auto physical=device_.capacity_.inspect(local);
                if (device_.media_.unusable(block_of(physical))) return {};
                const auto* data=device_.media_.read(physical);
                if (!data) return {};
                const auto slot=physical.byte_offset/host_unit_bytes;
                const auto fragments=std::min<std::uint64_t>(remaining,fragments_per_dlu-slot);
                for (std::uint64_t j=0;j<fragments;++j)
                    if (data->at(slot+j)!=token_for(*read.expected_content,GlobalByteAddress{first.value+j*stripe}))
                        return {};
                channels[local.channel].push_back({i,{physical,static_cast<std::uint32_t>(fragments),
                                                       device_.cache_.contains(physical)}});
                remaining-=fragments;
                if (remaining) first.value+=fragments*stripe;
            }
        }
    }
    const auto work_end=checked_add(host_.next_work_,report.fragments);
    const auto logical_limit=values.host.max_logical_fragments;
    if (logical_limit && work_end>logical_limit) return {};

    WaveTimes timing(input.size());
    std::vector<IdleCacheAction> actions;
    for (auto& pages:channels)
        if (!pages.empty() && !estimate_read_wave(pages,device_.cache_,e,timing,actions,report.response_segments,
                                                  config_.description().configuration().mocs_selected))
            return {};
    if (!valid_cache_actions(device_.cache_,actions)) return {};
    const Tick end{checked_add(start.value,*std::max_element(timing.begin(),timing.end()))};
    if ((limits_.max_tick && *limits_.max_tick<end) ||
        (limits_.events.total_events && events_.executed()>=limits_.events.total_events)) return {};
    for (std::size_t i=0;i<input.size();++i)
        report.reads.push_back({{input[i].id,LogicalResult::Success,0,0,{}},Tick{checked_add(start.value,timing[i])}});
    std::stable_sort(report.reads.begin(),report.reads.end(),[](const auto& a,const auto& b){return a.at<b.at;});

    // One native event records the drained boundary. No observers, competing
    // I/O, or callbacks can enter while this synchronous batch is executing.
    events_.schedule_at(end,EventPhase::Completion,[this,actions=std::move(actions),reads=report.reads,
                                                    fragments=report.fragments,work_end] {
        for (const auto& action:actions) {
            if (action.fill) {
                const auto* data=device_.media_.read(action.address);
                const auto fill=device_.cache_.begin_idle_fill(action.address,*data,*action.slot);
                device_.cache_.finish_fill(fill);
            } else if (!device_.cache_.pin(action.address)) {
                throw std::logic_error("planned read cache touch lost its page");
            }
        }
        for (const auto& completion:reads) host_.results_.emplace(completion.result.id,completion.result);
        host_.next_work_=work_end;
        host_.stats_.logical_success+=fragments;
    });
    events_.run_next();
    return report;
}
} // namespace hbf_eventlab
