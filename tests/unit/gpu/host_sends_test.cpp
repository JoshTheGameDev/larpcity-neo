#include "larp/gpu/scatter.h"
// host.rs's sends ahead of a submission (host_sends.cpp, gpu-host-15b1) on stand-in calls: copies whose bytes meet
// going to the copy queue as two runs, a list each, or as one list with a COPY_DEST barrier between the runs where
// batched; the copy queue's fence signalled once behind them and a host queue told to wait for it once; no list for
// the copy queue said through fail (a stand-in that returns); the real table filled and fill_sends_hooks setting
// RelayCalls' card_sent and behind_copies; the copy feeder's round sending the fed heap's copies as the next
// submission's, the buffers of their own let go at its number, the graphics queue behind them, and nothing where no
// copy is queued or the submission lock is held. Every table is put back.
#include "larp/gpu/host_sends.h"

#include <array>
#include <format>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "check.h"
#include "larp/gpu/host_list.h"
#include "larp/gpu/host_relay.h"
#include "larp/gpu/host_retire.h"
#include "larp/gpu/perf_flags.h"

using namespace larp;
namespace ho = larp::gpu::host;
namespace ls = larp::gpu::list;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

std::vector<std::string> g_said;
int g_next = 1;
bool g_cast7 = true;
bool g_opt = false;
bool g_no_list = false;
u64 g_completed = 0;
std::vector<std::unique_ptr<std::string>> g_lists;

void say(std::string s) { g_said.push_back(std::move(s)); }
const std::string& name(const void* p) { return *static_cast<const std::string*>(p); }

struct Lease final : ls::HeldLease {
  void closed() noexcept override {}
};

// Resources in one array: their order is their pointers'.
std::array<std::string, 4> g_res{"R0", "R1", "R2", "R3"};
ID3D12Resource* res(usize i) { return reinterpret_cast<ID3D12Resource*>(&g_res[i]); }

ho::ListsCalls lists() {
  ho::ListsCalls c;
  c.closed_list = [](usize, ID3D12Device*) -> std::expected<ID3D12GraphicsCommandList*, ho::WinError> {
    if (g_no_list) return std::unexpected(ho::error_from_hresult(static_cast<i32>(0x80004005u)));
    g_lists.push_back(std::make_unique<std::string>(std::format("L{}", g_next++)));
    return reinterpret_cast<ID3D12GraphicsCommandList*>(g_lists.back().get());
  };
  c.open = [](usize, ID3D12GraphicsCommandList*) -> std::expected<std::unique_ptr<ls::HeldLease>, ho::WinError> {
    return std::make_unique<Lease>();
  };
  c.cast7 = [](ID3D12GraphicsCommandList* l) -> std::expected<ID3D12GraphicsCommandList7*, ho::WinError> {
    if (!g_cast7) return std::unexpected(ho::error_from_hresult(static_cast<i32>(0x80004002u)));
    return reinterpret_cast<ID3D12GraphicsCommandList7*>(l);
  };
  c.cast_command_list = [](ID3D12GraphicsCommandList* l) -> std::expected<ID3D12CommandList*, ho::WinError> {
    return reinterpret_cast<ID3D12CommandList*>(l);
  };
  c.close = [](ID3D12GraphicsCommandList*) -> std::expected<void, ho::WinError> { return {}; };
  c.made_at = [](const char*, u64) {};
  c.release = [](void*) {};
  c.add_ref = [](void*) {};
  c.log = [](Level, std::string_view t) { say(std::format("log {}", t)); };
  return c;
}

ho::SendCalls sends() {
  ho::SendCalls c;
  c.opt_copy_batch = [] { return g_opt; };
  c.copy_region = [](ID3D12GraphicsCommandList* l, ID3D12Resource* to, u64 at, ID3D12Resource* from, u64 offset,
                     u64 len) {
    say(std::format("copy {} {}@{} <- {}@{} {}", name(l), name(to), at, name(from), offset, len));
  };
  c.copy_barrier = [](ID3D12GraphicsCommandList7* l) { say("barrier " + name(l)); };
  c.execute = [](void* queue, ID3D12CommandList* l) { say(std::format("execute {} {}", name(queue), name(l))); };
  c.signal = [](void* queue, void* fence, u64 value) -> std::expected<void, ho::WinError> {
    say(std::format("signal {} {} {}", name(queue), name(fence), value));
    return {};
  };
  c.wait = [](void* queue, void* fence, u64 value) -> std::expected<void, ho::WinError> {
    say(std::format("wait {} {} {}", name(queue), name(fence), value));
    return {};
  };
  c.completed = [](void*) { return g_completed; };
  c.behind = [](usize queue, u8 what) { say(std::format("behind {} {}", queue, what)); };
  c.fail = [](std::string what) { say("fail " + what); };
  return c;
}

std::string g_copy_queue = "C", g_copy_fence = "CF", g_graphics = "G", g_compute = "K";

// Runs `body` on the stand-ins with a host of names; the pools and the tables put back after.
template <class F>
void with_stand_ins(F&& body) {
  const ho::ListsCalls saved_lists = ho::lists_calls();
  const ho::SendCalls saved_sends = ho::send_calls();
  ho::set_lists_calls(lists());
  ho::set_send_calls(sends());
  g_said.clear();
  g_next = 1;
  ho::Host host;
  host.copy_queue = &g_copy_queue;
  host.copy_fence = &g_copy_fence;
  host.queues = {&g_graphics, &g_compute};
  body(host);
  host.copy_queue = nullptr;
  host.copy_fence = nullptr;
  host.queues = {nullptr, nullptr};
  {
    ho::ListPools& p = ho::list_pools();
    std::vector<ho::CopyList> kept = std::move(p.copy_lists);
    p.copy_lists.clear();
    p.copies_unsignalled.store(false);
  }
  ho::set_lists_calls(saved_lists);
  ho::set_send_calls(saved_sends);
  g_lists.clear();
}

// Three copies: the third writes bytes the first wrote, so it begins a second run.
std::vector<ho::CopyUp> meeting() {
  return {ho::CopyUp{ho::CopyClass::Heap, res(0), res(2), 0, 0, 64},
          ho::CopyUp{ho::CopyClass::Taken, res(1), res(3), 16, 0, 32},
          ho::CopyUp{ho::CopyClass::Object, res(0), res(3), 64, 32, 16}};
}

}  // namespace

TEST(gpu_host_sends_runs_a_list_each) {
  g_opt = false;
  g_no_list = false;
  with_stand_ins([](ho::Host& host) {
    ho::ListPools& p = ho::list_pools();
    const u64 lists_before = p.copy_counts[ho::kCopyListCount].load();
    const u64 heap_bytes = p.copy_counts[1].load();
    ho::copy_send(host, 5, meeting());
    const std::vector<std::string> want{"copy L1 R0@0 <- R2@0 64", "copy L1 R1@0 <- R3@16 32", "execute C L1",
                                       "copy L2 R0@32 <- R3@64 16", "execute C L2"};
    CK(g_said == want);
    CK(p.copy_counts[ho::kCopyListCount].load() == lists_before + 2);
    CK(p.copy_counts[1].load() == heap_bytes + 64);
    CK(p.copy_lists.size() == 2 && p.copy_lists[0].number == 5);
    CK(p.copies_unsignalled.load());
  });
}

TEST(gpu_host_sends_runs_batched) {
  g_opt = true;
  g_no_list = false;
  for (const bool cast7 : {true, false}) {
    g_cast7 = cast7;
    with_stand_ins([cast7](ho::Host& host) {
      ho::copy_send(host, 3, meeting());
      if (cast7) {
        const std::vector<std::string> want{"copy L1 R0@0 <- R2@0 64", "copy L1 R1@0 <- R3@16 32", "barrier L1",
                                           "copy L1 R0@32 <- R3@64 16", "execute C L1"};
        CK(g_said == want);
        CK(ho::list_pools().copy_lists.size() == 1);
      } else {
        // The list opened for the batch goes to the first run.
        CK(g_said.size() == 5 && g_said[2] == "execute C L1" && g_said[4] == "execute C L2");
        CK(ho::list_pools().copy_lists.size() == 2);
      }
    });
  }
  g_cast7 = true;
  g_opt = false;
}

TEST(gpu_host_sends_signal_and_behind) {
  g_opt = false;
  g_no_list = false;
  with_stand_ins([](ho::Host& host) {
    ho::ListPools& p = ho::list_pools();
    const u64 waits = p.copy_waits[1].load();
    host.copy_sent.store(4);
    ho::copy_send(host, 1, std::vector<ho::CopyUp>{meeting()[1]});
    g_said.clear();
    g_completed = 0;
    ho::behind_copies(host, 1);
    const std::vector<std::string> want{"signal C CF 5", "wait K CF 5", "behind 1 1"};
    CK(g_said == want);
    CK(host.copy_sent.load() == 5 && host.copy_waited.value[1] == 5);
    CK(p.copy_waits[1].load() == waits + 1);
    // Behind them already: nothing more; the other queue's fence passed: counted, no wait.
    g_said.clear();
    ho::behind_copies(host, 1);
    CK(g_said.empty());
    g_completed = 5;
    ho::behind_copies(host, 0);
    CK(g_said.empty() && host.copy_waited.value[0] == 5);
  });
}

TEST(gpu_host_sends_clock_observes_only_outstanding_graphics_copy_waits) {
  ho::detail::reset_card_clock();
  with_stand_ins([](ho::Host& host) {
    auto calls = lists();
    calls.create_fence = [](ID3D12Device*) { return reinterpret_cast<ID3D12Fence*>(&g_graphics); };
    calls.spawn = [](std::string, std::function<void()>) -> std::optional<std::string> { return std::nullopt; };
    ho::set_lists_calls(calls);
    auto* clock = ho::card_clock(host);
    REQUIRE(clock && clock == ho::current_card_clock());
    clock->state.gaps.watching = true;
    host.copy_sent.store(2);
    g_completed = 2;
    ho::behind_copies(host, 0);
    host.copy_sent.store(3);
    ho::behind_copies(host, 1);
    CK(clock->state.waits[0].empty() && clock->state.waits[1].empty());
    ho::behind_copies(host, 0);
    ho::behind_copies(host, 0);
    CK(clock->copy == static_cast<ID3D12Fence*>(host.copy_fence));
    REQUIRE(clock->state.waits[0].size() == 1);
    const auto& w = clock->state.waits[0].front();
    CK(w.before == 0 && w.value == 3 && w.copy && clock->state.gaps.copy_waits == 1);
  });
  ho::detail::reset_card_clock();
  g_completed = 0;
}

TEST(gpu_host_sends_card_sent_does_not_publish_a_failed_signal) {
  ho::detail::reset_card_clock();
  ho::CardClock* clock = nullptr;
  with_stand_ins([&clock](ho::Host& host) {
    auto calls = lists();
    calls.create_fence = [](ID3D12Device*) { return reinterpret_cast<ID3D12Fence*>(&g_graphics); };
    calls.spawn = [](std::string, std::function<void()>) -> std::optional<std::string> { return std::nullopt; };
    ho::set_lists_calls(calls);
    clock = ho::card_clock(host);
    REQUIRE(clock && clock == ho::current_card_clock());
    auto sends = ho::send_calls();
    sends.signal = [](void* queue, void* fence, u64 value) -> std::expected<void, ho::WinError> {
      say(std::format("signal {} {} {}", name(queue), name(fence), value));
      return std::unexpected(ho::error_from_hresult(static_cast<i32>(0x8876'017C)));
    };
    ho::set_send_calls(sends);
    const auto idle = clock->state.idle[0];
    const auto err = ho::error_from_hresult(static_cast<i32>(0x8876'017C));
    g_said.clear();
    ho::card_sent(host, 0);
    const std::vector<std::string> want{
        "signal G G 1",
        std::format("log the card's clock fence could not be signalled on the graphics queue ({})",
                    ho::error_text(err))};
    CK(g_said == want);
    CK(clock->state.sent[0] == 0 && clock->state.idle[0] == idle && clock->state.gaps.sends == 0);
    // The failed send did not take a value: the next one signals and commits 1.
    sends.signal = [](void* queue, void* fence, u64 value) -> std::expected<void, ho::WinError> {
      say(std::format("signal {} {} {}", name(queue), name(fence), value));
      return {};
    };
    ho::set_send_calls(sends);
    g_said.clear();
    ho::card_sent(host, 0);
    CK(g_said == std::vector<std::string>{"signal G G 1"});
    CK(clock->state.sent[0] == 1 && !clock->state.idle[0] && clock->state.gaps.sends == 1);
  });
  ho::detail::reset_card_clock();
  delete clock;
}

TEST(gpu_host_sends_no_list) {
  g_opt = false;
  g_no_list = true;
  with_stand_ins([](ho::Host& host) {
    ho::copy_send(host, 2, meeting());
    CK(g_said.size() == 2);
    CK(g_said[0].starts_with("log host lists: no list of our own"));
    CK(g_said[1] == "fail no list for the copy queue");
    CK(ho::list_pools().copy_lists.empty());
  });
  g_no_list = false;
}

namespace {

bool g_heap_queued = false;
std::vector<std::pair<u64, usize>> g_taken;
std::vector<std::pair<u64, usize>> g_released;

// The fed heap's queue on stand-ins: two arena pieces and a buffer of its own. Buffers held by no reference (Kept's
// release would reach D3D12), so the copies are said by their offsets alone.
void feed_stand_ins() {
  ho::SendCalls c = ho::send_calls();
  c.heap_queued = [] { return g_heap_queued; };
  c.heap_take_most =
      [](u64 number, usize most) -> std::optional<std::pair<std::vector<gpu::heapfeed::Queued>, gpu::heapfeed::Kept>> {
    g_taken.emplace_back(number, most);
    std::vector<gpu::heapfeed::Queued> q;
    q.push_back(gpu::heapfeed::Queued{{}, 0, usize{0}, 0, 64, 2});
    q.push_back(gpu::heapfeed::Queued{{}, 64, usize{0}, 128, 32, 1});
    q.push_back(gpu::heapfeed::Queued{{}, 0, std::nullopt, 512, 16, 1});
    return std::pair{std::move(q), gpu::heapfeed::Kept{}};
  };
  c.started = [] { return u64{7}; };
  c.release_at = [](u64 number, usize bytes, std::vector<ho::SendKept> ups) {
    g_released.emplace_back(number, bytes);
    CK(ups.size() == 1);
  };
  c.copy_region = [](ID3D12GraphicsCommandList* l, ID3D12Resource*, u64 at, ID3D12Resource*, u64 offset, u64 len) {
    say(std::format("copy {} @{} <- @{} {}", name(l), at, offset, len));
  };
  ho::set_send_calls(c);
}

}  // namespace

TEST(gpu_host_sends_feed_copies) {
  g_opt = false;
  g_no_list = false;
  g_completed = 0;
  with_stand_ins([](ho::Host& host) {
    feed_stand_ins();
    g_taken.clear();
    g_released.clear();
    // Nothing queued: nothing taken.
    g_heap_queued = false;
    CK(ho::feed_copies(host) == 0 && g_taken.empty() && g_said.empty());
    // A submission holds the lock: it sends them itself.
    g_heap_queued = true;
    {
      const std::lock_guard held(host.submitted.lock);
      usize sent = 1;
      std::thread other([&] { sent = ho::feed_copies(host); });
      other.join();
      CK(sent == 0 && g_taken.empty() && g_said.empty());
    }
    // Taken by the next submission to start, at most `most`; the copy queue signalled, the graphics queue behind.
    CK(ho::feed_copies(host, 2) == 3);
    CK(g_taken == std::vector<std::pair<u64, usize>>{{8, 2}});
    const std::vector<std::string> want{"copy L1 @0 <- @0 64", "copy L1 @128 <- @64 32", "copy L1 @512 <- @0 16",
                                        "execute C L1",        "signal C CF 1",          "wait G CF 1",
                                        "behind 0 1"};
    CK(g_said == want);
    CK(g_released == std::vector<std::pair<u64, usize>>{{8, 16}});
    ho::ListPools& p = ho::list_pools();
    CK(p.copy_lists.size() == 1 && p.copy_lists[0].number == 8);
    CK(host.copy_sent.load() == 1 && host.copy_waited.value[0] == 1 && !p.copies_unsignalled.load());
  });
  g_heap_queued = false;
}

TEST(gpu_host_sends_early_signal_precedes_cleanup_but_follows_the_last_copy) {
  namespace pf = gpu::perf_flags;
  g_opt = true;
  g_no_list = false;
  g_heap_queued = true;
  for (const bool early : {false, true}) {
    pf::detail::force(pf::Flag::OptEarlyCopySignal, early);
    for (const bool feeder : {false, true}) {
      g_completed = 0;
      with_stand_ins([&](ho::Host& host) {
        feed_stand_ins();
        auto c = ho::send_calls();
        c.pieces_take = [] { return std::vector<gpu::pieces::CopyUp>{}; };
        c.owned_sends_waiting = [] { return false; };
        c.heap_take = [](u64 n) { return ho::send_calls().heap_take_most(n, 3); };
        c.release_at = [](u64 n, usize bytes, std::vector<ho::SendKept>) {
          CK(n == 8 && bytes == 16);
          say("cleanup");
        };
        c.release_sent = [](usize bytes, std::vector<gpu::pieces::CopyUp>, std::vector<ho::SendKept>,
                            std::vector<ho::SendRef>) {
          CK(bytes == 16);
          say("cleanup");
        };
        ho::set_send_calls(c);
        if (feeder) {
          CK(ho::feed_copies(host) == 3);
        } else {
          ho::small_and_heap_send(host, 8);
          ho::signal_copies(host);
          ho::behind_copies(host, 0);
        }
        REQUIRE(g_said.size() == 8);
        CK(g_said[3] == "execute C L1");
        CK(g_said[early ? 4 : 5] == "signal C CF 1" && g_said[early ? 5 : 4] == "cleanup");
        CK(g_said[6] == "wait G CF 1" && g_said[7] == "behind 0 1");
        CK(host.copy_sent.load() == 1 && !ho::list_pools().copies_unsignalled.load());
      });
    }
  }
  pf::detail::force(pf::Flag::OptEarlyCopySignal, std::nullopt);
  g_heap_queued = false;
  g_opt = false;
}

TEST(gpu_host_sends_real_and_hooks) {
  const ho::SendCalls r = ho::real_send_calls();
  CK(r.pieces_take != nullptr && r.owned_sends != nullptr && r.heap_take != nullptr && r.execute != nullptr &&
     r.signal != nullptr && r.wait != nullptr && r.release_sent != nullptr && r.fail != nullptr &&
     r.graphics_send != nullptr && r.copies_behind_tiles != nullptr && r.heap_take_most != nullptr &&
     r.started != nullptr && r.release_at != nullptr);
  const ho::RelayCalls saved = ho::relay_calls();
  ho::fill_sends_hooks();
  CK(ho::relay_calls().card_sent != saved.card_sent && ho::relay_calls().behind_copies != saved.behind_copies);
  ho::set_relay_calls(saved);
}

TEST(gpu_heap_scatter_partition_matches_ordered_writes_and_preserves_gaps) {
  struct Copy {
    u64 to, from, offset, at, len;
  };
  namespace sc = larp::gpu::scatter;
  u32 seed = 913;
  auto next = [&] {
    seed = seed * 1664525u + 1013904223u;
    return seed >> 8;
  };
  for (unsigned trial = 0; trial < 1024; ++trial) {
    std::vector<Copy> original;
    // Independent components, each with up to 16 overlapping intervals.
    // Bind two distinct upload buffers and include equal starts and ends.
    for (unsigned i = 0; i < 64; ++i) {
      const u32 n = 1 + next() % 16;
      for (u32 j = 0; j < n; ++j) {
        const u64 at = 4 * (next() % 16);
        const u64 len = 4 * (1 + next() % 16);
        original.push_back({3, 1 + next() % 2, 128 * original.size(), i * 128 + at, len});
      }
    }
    std::vector<Copy> result;
    CK(sc::partition_uploads<Copy>(original, result));
    std::array<u64, 2048> before{}, after{};
    for (const auto& c : original) {
      for (u64 j = 0; j < c.len; j += 4) before[(c.at + j) / 4] = (c.from << 32) | (c.offset + j);
    }
    bool valid = true;
    for (const auto& c : result) {
      if (c.to != 3 || !sc::fits(c.offset, c.at, c.len) || c.at + c.len > 8192) {
        valid = false;
        break;
      }
      for (u64 j = 0; j < c.len; j += 4) {
        auto& value = after[(c.at + j) / 4];
        if (value != 0) valid = false;
        value = (c.from << 32) | (c.offset + j);
      }
    }
    CK(valid && before == after);
  }
}

TEST(gpu_heap_scatter_partition_rejects_unrelated_and_dense_ranges) {
  struct Copy {
    u64 to, from, offset, at, len;
  };
  namespace sc = larp::gpu::scatter;
  std::vector<Copy> input, output;
  for (u64 i = 0; i < 64; ++i) input.push_back({2, 1, 4 * i, 4 * i, 4});
  const auto plan = [&] { return sc::partition_uploads<Copy>(input, output); };
  input.back() = {2, 1, 0xfffffffc, 0xfffffffc, 4};
  CK(plan() && output.size() == 64 && output.back().offset == 0xfffffffc);
  output.clear();
  input.back().offset += 4;
  CK(!plan());
  input.back() = {3, 1, 4, 4, 4};
  CK(!plan());
  input.back() = {2, 2, 4, 4, 4};
  CK(!plan());
  input.back() = {2, 1, 4, 5, 4};
  CK(!plan());
  input.back() = {2, 1, 4, 4, 4};
  for (int i = 0; i < 17; ++i) input.push_back(input.front());
  CK(!plan() && output.empty());

  std::vector<Copy> tail{{2, 1, 1, 3, 5}, {2, 1, 5, 8, 1}};
  CK(sc::independent_tail<Copy>(tail));
  tail.back().at = 7;
  CK(!sc::independent_tail<Copy>(tail));
  tail.back().at = ~u64{0};
  CK(!sc::independent_tail<Copy>(tail));
  tail.back() = {2, 1, 5, 8, 0};
  CK(!sc::independent_tail<Copy>(tail));
}

TEST(gpu_heap_scatter_byte_ranges) {
  using larp::gpu::scatter::fits;
  CK(fits(4, 8, 12));
  CK(fits(0xfffffffcULL, 0xfffffffcULL, 4));
  CK(!fits(0xfffffffcULL, 0, 8));
  CK(!fits(0, 0xfffffffcULL, 8));
  CK(!fits(~0ULL, 0, 4));
  CK(!fits(0, 0, 0));
  CK(!fits(0, 0, 3));
  CK(!fits(2, 0, 4));
  CK(!fits(0, 1, 4));
  CK(!fits(0, 0, (1u << 20) + 4));
}

TEST(gpu_heap_scatter_split_keeps_overlapping_chains) {
  std::vector<ho::CopyRef> copies(70);
  for (usize i = 0; i < copies.size(); ++i) {
    copies[i].at = i * 16;
    copies[i].len = 16;
  }
  std::vector<ho::CopyRef> gpu, native;
  const auto split = [&] { return larp::gpu::scatter::split<ho::CopyRef>(copies, gpu, native); };
  CK(!split());
  copies[1].len = 20;
  copies[2].len = 20;
  copies[3].len = 15;
  CK(split());
  CK(native.size() == 3 && native[0].at == 16 && native[1].at == 32 && native[2].at == 48);
  CK(gpu.size() == 67 && gpu[0].at == 0 && gpu[1].at == 64);
  gpu.clear();
  native.clear();
  for (usize i = 0; i < 10; ++i) copies[i].len = 17;
  CK(!split() && gpu.empty() && native.empty());
}

TEST(gpu_heap_scatter_min_copies_threshold) {
  using larp::gpu::scatter::detail::parse_min_copies;
  CK(parse_min_copies(std::nullopt) == 16);
  CK(parse_min_copies("") == 16);
  CK(parse_min_copies(" 24 \r\n") == 24);
  CK(parse_min_copies("2") == 8);
  CK(parse_min_copies("999") == 256);
  CK(parse_min_copies("bad") == 16);

  std::vector<ho::CopyRef> fifteen(15);
  for (usize i = 0; i < fifteen.size(); ++i) {
    fifteen[i].at = i * 16;
    fifteen[i].len = 16;
  }
  fifteen[1].len = 20;
  std::vector<ho::CopyRef> gpu, native;
  CK(!larp::gpu::scatter::split<ho::CopyRef>(fifteen, gpu, native));

  std::vector<ho::CopyRef> twenty(20);
  for (usize i = 0; i < twenty.size(); ++i) {
    twenty[i].at = i * 16;
    twenty[i].len = 16;
  }
  twenty[1].len = 20;
  twenty[2].len = 20;
  twenty[3].len = 15;
  CK(larp::gpu::scatter::split<ho::CopyRef>(twenty, gpu, native));
  CK(native.size() == 3 && gpu.size() == 17);
}

TEST(gpu_host_sends_copy_regions_async_batches_and_falls_back) {
  static bool g_async_answer = true;
  static std::vector<std::vector<ho::BufferCopyRegion>> g_batches;
  g_batches.clear();
  g_async_answer = true;
  with_stand_ins([&](ho::Host& host) {
    const bool saved_opt = g_opt;
    g_opt = true;
    ho::SendCalls sc = ho::send_calls();
    sc.copy_regions_async = [](ID3D12GraphicsCommandList*, std::span<const ho::BufferCopyRegion> regions) -> bool {
      g_batches.emplace_back(regions.begin(), regions.end());
      return g_async_answer;
    };
    ho::set_send_calls(sc);
    // 1. Multi-region disjoint run invokes copy_regions_async once with merged spans and skips copy_region.
    const std::array<ho::CopyUp, 3> multi = {
        ho::CopyUp{ho::CopyClass::Object, res(0), res(1), 0, 0, 64},
        ho::CopyUp{ho::CopyClass::Object, res(0), res(1), 64, 64, 64},
        ho::CopyUp{ho::CopyClass::Object, res(2), res(3), 16, 128, 32},
    };
    ho::copy_send(host, 1, multi);
    CK(g_batches.size() == 1);
    CK(g_batches[0].size() == 2);
    CK(g_batches[0][0].dst == res(0) && g_batches[0][0].dst_offset == 0 && g_batches[0][0].src == res(1) &&
       g_batches[0][0].src_offset == 0 && g_batches[0][0].bytes == 128);
    CK(g_batches[0][1].dst == res(2) && g_batches[0][1].dst_offset == 128 && g_batches[0][1].src == res(3) &&
       g_batches[0][1].src_offset == 16 && g_batches[0][1].bytes == 32);
    for (const std::string& line : g_said) CK(line.rfind("copy ", 0) != 0);

    // 2. Single-region run invokes copy_region directly, not copy_regions_async.
    g_batches.clear();
    g_said.clear();
    const std::array<ho::CopyUp, 1> single = {ho::CopyUp{ho::CopyClass::Taken, res(0), res(1), 8, 16, 24}};
    ho::copy_send(host, 2, single);
    CK(g_batches.empty());
    CK(std::ranges::any_of(g_said, [](const std::string& s) { return s == "copy L2 R0@16 <- R1@8 24"; }));

    // 3. When copy_regions_async returns false, falls back to copy_region for every region in order.
    g_batches.clear();
    g_said.clear();
    g_async_answer = false;
    const std::array<ho::CopyUp, 2> fallback = {
        ho::CopyUp{ho::CopyClass::Object, res(0), res(1), 0, 0, 32},
        ho::CopyUp{ho::CopyClass::Object, res(2), res(3), 4, 64, 16},
    };
    ho::copy_send(host, 3, fallback);
    CK(g_batches.size() == 1);
    CK(std::ranges::any_of(g_said, [](const std::string& s) { return s == "copy L3 R0@0 <- R1@0 32"; }));
    CK(std::ranges::any_of(g_said, [](const std::string& s) { return s == "copy L3 R2@64 <- R3@4 16"; }));
    g_opt = saved_opt;
  });
}

TEST(gpu_host_sends_intra_list_uses_copy_barrier) {
  static int g_fake_fence = 0;
  g_cast7 = true;
  g_no_list = false;
  with_stand_ins([&](ho::Host& host) {
    const bool saved_opt = g_opt;
    g_opt = true;
    ho::SendCalls sc = ho::send_calls();
    sc.copy_barrier_fence = [](ID3D12Device*) -> ID3D12Fence* {
      return reinterpret_cast<ID3D12Fence*>(&g_fake_fence);
    };
    sc.signal_copy_barrier = [](ID3D12GraphicsCommandList* l, ID3D12Fence*, u64 v) -> bool {
      say(std::format("signal_barrier {} {}", name(l), v));
      return true;
    };
    sc.wait_copy_barrier = [](ID3D12GraphicsCommandList* l, ID3D12Fence*, u64 v) -> bool {
      say(std::format("wait_barrier {} {}", name(l), v));
      return true;
    };
    ho::set_send_calls(sc);

    // Partial overlap (meeting()) triggers 2 runs: intra-list copy_barrier is used instead of SignalBarrier/WaitBarrier.
    g_said.clear();
    ho::copy_send(host, 1, meeting());
    CK(std::ranges::any_of(g_said, [](const std::string& s) { return s == "barrier L1"; }));
    CK(std::ranges::none_of(g_said, [](const std::string& s) {
      return s.starts_with("signal_barrier ") || s.starts_with("wait_barrier ");
    }));
    g_opt = saved_opt;
  });
}

TEST(gpu_host_sends_async_copy_rejects_cross_buffer_alias) {
  static std::vector<std::vector<ho::BufferCopyRegion>> g_batches;
  g_batches.clear();
  with_stand_ins([&](ho::Host& host) {
    const bool saved_opt = g_opt;
    g_opt = true;
    ho::SendCalls sc = ho::send_calls();
    sc.copy_regions_async = [](ID3D12GraphicsCommandList*, std::span<const ho::BufferCopyRegion> regions) -> bool {
      g_batches.emplace_back(regions.begin(), regions.end());
      return true;
    };
    ho::set_send_calls(sc);

    // Aliased run: batch[0].dst (R0) == batch[1].src (R0) -> must fall back to serialized copy_region.
    g_said.clear();
    const std::array<ho::CopyUp, 2> aliased = {
        ho::CopyUp{ho::CopyClass::Object, res(0), res(1), 0, 0, 32},
        ho::CopyUp{ho::CopyClass::Object, res(2), res(0), 0, 0, 32},
    };
    ho::copy_send(host, 1, aliased);
    CK(g_batches.empty());
    CK(std::ranges::any_of(g_said, [](const std::string& s) { return s == "copy L1 R0@0 <- R1@0 32"; }));
    CK(std::ranges::any_of(g_said, [](const std::string& s) { return s == "copy L1 R2@0 <- R0@0 32"; }));

    // Disjoint 2-copy run still uses copy_regions_async.
    g_batches.clear();
    g_said.clear();
    const std::array<ho::CopyUp, 2> disjoint = {
        ho::CopyUp{ho::CopyClass::Object, res(0), res(1), 0, 0, 32},
        ho::CopyUp{ho::CopyClass::Object, res(2), res(3), 4, 64, 16},
    };
    ho::copy_send(host, 2, disjoint);
    CK(g_batches.size() == 1 && g_batches[0].size() == 2);
    g_opt = saved_opt;
  });
}

TEST(gpu_host_sends_empty_batch_and_completed_fence_emit_no_signals_or_waits) {
  g_opt = true;
  g_no_list = false;
  g_heap_queued = false;
  g_completed = 0;
  with_stand_ins([](ho::Host& host) {
    auto c = ho::send_calls();
    c.pieces_take = [] { return std::vector<gpu::pieces::CopyUp>{}; };
    c.owned_sends_waiting = [] { return false; };
    c.heap_queued = [] { return false; };
    ho::set_send_calls(c);

    // Zero pending copies followed by behind_copies emits zero signals and zero waits.
    ho::small_and_heap_send(host, 1);
    ho::signal_copies(host);
    ho::behind_copies(host, 0);
    ho::behind_copies(host, 1);
    CK(g_said.empty());
    CK(host.copy_sent.load() == 0);

    // Once copy_fence has already completed past copy_sent, behind_copies emits zero waits.
    host.copy_sent.store(7);
    g_completed = 7;
    ho::behind_copies(host, 0);
    ho::behind_copies(host, 1);
    CK(g_said.empty());
    CK(host.copy_waited.value[0] == 7 && host.copy_waited.value[1] == 7);
  });
  g_opt = false;
  g_completed = 0;
}

TEST(gpu_host_sends_async_copy_rejects_zero_length_region) {
  static std::vector<std::vector<ho::BufferCopyRegion>> g_batches;
  g_batches.clear();
  with_stand_ins([&](ho::Host& host) {
    const bool saved_opt = g_opt;
    g_opt = true;
    ho::SendCalls sc = ho::send_calls();
    sc.copy_regions_async = [](ID3D12GraphicsCommandList*, std::span<const ho::BufferCopyRegion> regions) -> bool {
      g_batches.emplace_back(regions.begin(), regions.end());
      return true;
    };
    ho::set_send_calls(sc);

    const std::array<ho::CopyUp, 2> with_zero = {
        ho::CopyUp{ho::CopyClass::Object, res(0), res(1), 0, 0, 32},
        ho::CopyUp{ho::CopyClass::Object, res(2), res(3), 0, 0, 0},
    };
    ho::copy_send(host, 1, with_zero);
    CK(g_batches.empty());
    CK(std::ranges::any_of(g_said, [](const std::string& s) { return s == "copy L1 R0@0 <- R1@0 32"; }));
    CK(std::ranges::any_of(g_said, [](const std::string& s) { return s == "copy L1 R2@0 <- R3@0 0"; }));
    g_opt = saved_opt;
  });
}

TEST(gpu_host_sends_async_copy_splits_overlapping_same_dst_ranges) {
  static std::vector<std::vector<ho::BufferCopyRegion>> g_batches;
  g_batches.clear();
  g_cast7 = true;
  g_no_list = false;
  with_stand_ins([&](ho::Host& host) {
    const bool saved_opt = g_opt;
    g_opt = true;
    ho::SendCalls sc = ho::send_calls();
    sc.copy_regions_async = [](ID3D12GraphicsCommandList* l, std::span<const ho::BufferCopyRegion> regions) -> bool {
      g_batches.emplace_back(regions.begin(), regions.end());
      say(std::format("async {} {}", name(l), regions.size()));
      return true;
    };
    ho::set_send_calls(sc);

    // R0[32..96) overlaps R0[0..64), so it must split across runs with a copy_barrier between batches.
    const std::array<ho::CopyUp, 4> copies = {
        ho::CopyUp{ho::CopyClass::Object, res(0), res(1), 0, 0, 64},
        ho::CopyUp{ho::CopyClass::Object, res(0), res(1), 64, 128, 64},
        ho::CopyUp{ho::CopyClass::Object, res(0), res(1), 128, 32, 64},
        ho::CopyUp{ho::CopyClass::Object, res(2), res(3), 0, 0, 32},
    };
    ho::copy_send(host, 1, copies);
    REQUIRE(g_batches.size() == 2);
    const auto first_async = std::ranges::find(g_said, std::string("async L1 2"));
    REQUIRE(first_async != g_said.end());
    const auto barrier_it = std::find(std::next(first_async), g_said.end(), std::string("barrier L1"));
    REQUIRE(barrier_it != g_said.end());
    const auto second_async = std::find(std::next(barrier_it), g_said.end(), std::string("async L1 2"));
    CHECK(second_async != g_said.end());

    for (const auto& batch : g_batches) {
      for (usize i = 0; i < batch.size(); ++i) {
        for (usize j = i + 1; j < batch.size(); ++j) {
          if (batch[i].dst != batch[j].dst) continue;
          const u64 a0 = batch[i].dst_offset;
          const u64 a1 = a0 + batch[i].bytes;
          const u64 b0 = batch[j].dst_offset;
          const u64 b1 = b0 + batch[j].bytes;
          CHECK((a1 <= b0 || b1 <= a0));
        }
      }
    }
    CHECK(g_batches[0][0].dst == res(0) && g_batches[0][0].dst_offset == 0 && g_batches[0][0].bytes == 64);
    CHECK(g_batches[0][1].dst == res(0) && g_batches[0][1].dst_offset == 128 && g_batches[0][1].bytes == 64);
    CHECK(g_batches[1][0].dst == res(0) && g_batches[1][0].dst_offset == 32 && g_batches[1][0].bytes == 64);
    CHECK(g_batches[1][1].dst == res(2) && g_batches[1][1].dst_offset == 0 && g_batches[1][1].bytes == 32);
    g_opt = saved_opt;
  });
}
