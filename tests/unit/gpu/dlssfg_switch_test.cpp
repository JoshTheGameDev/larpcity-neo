// dlssfg.rs part 3d1 on stand-ins: a switch on makes the presenting side and starts the pacer once, a switch to what
// is in use changes nothing, a switch off lets it and the inputs go; no fence gives the generator up; the pacer moves
// the pictures that wait once the card made the first and shows what is due; a resize drops what waits. The calls
// table saved and restored.
#include <algorithm>
#include <array>
#include <chrono>
#include <expected>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "check.h"
#include "larp/gpu/cardzones.h"
#include "larp/gpu/dlssfg.h"

using namespace larp;
namespace fg = larp::gpu::dlssfg;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

std::vector<std::string> g_said;
u64 g_completed = 0;
u32 g_next = 100;
u64 g_clock = 0;
u32 g_pacers = 0;
bool g_fence = true;

template <class T = void>
T* ptr(usize i) {
  return reinterpret_cast<T*>(i);
}
std::string n(const void* p) { return std::to_string(reinterpret_cast<usize>(p)); }

struct Calls {
  fg::DlssfgCalls before = fg::dlssfg_calls();
  Calls() {
    g_said.clear();
    g_completed = 0;
    g_next = 100;
    g_clock = 0;
    g_pacers = 0;
    g_fence = true;
    fg::DlssfgCalls c;
    c.log = [](int level, const std::string& text) { g_said.push_back(std::to_string(level) + " " + text); };
    c.create_texture = [](const D3D12_RESOURCE_DESC*, i32) -> std::optional<std::expected<ID3D12Resource*, std::string>> {
      return ptr<ID3D12Resource>(g_next++);
    };
    c.release = [](ID3D12Resource* t) { g_said.push_back("rel " + n(t)); };
    c.release_object = [](void* o) { g_said.push_back("obj " + n(o)); };
    c.create_fence = []() -> void* { return g_fence ? ptr(7) : nullptr; };
    c.fence_completed = [](void*) { return g_completed; };
    c.create_allocator = []() -> std::expected<ID3D12CommandAllocator*, std::string> {
      return ptr<ID3D12CommandAllocator>(g_next++);
    };
    c.create_list = [](ID3D12CommandAllocator*) -> std::expected<ID3D12GraphicsCommandList*, std::string> {
      return ptr<ID3D12GraphicsCommandList>(g_next++);
    };
    c.close_list = [](ID3D12GraphicsCommandList*) -> std::expected<void, std::string> { return {}; };
    c.reset_allocator = [](ID3D12CommandAllocator*) -> std::expected<void, std::string> { return {}; };
    c.reset_list = [](ID3D12GraphicsCommandList*, ID3D12CommandAllocator*) -> std::expected<void, std::string> {
      return {};
    };
    c.run_own = [](ID3D12GraphicsCommandList*, void*, u64) -> fg::RunResult { return {fg::Submission::Tracked, {}}; };
    c.back_buffer = [](void*) -> std::expected<ID3D12Resource*, std::string> { return ptr<ID3D12Resource>(9); };
    c.present = [](void* sc, u32) -> i32 {
      g_said.push_back("present " + n(sc));
      return 0;
    };
    c.card_times = [] { return false; };
    c.zones_begin = [](gpu::cardzones::OwnerLanded&, ID3D12GraphicsCommandList*, const char*) {};
    c.zones_close = [](gpu::cardzones::OwnerLanded&, ID3D12GraphicsCommandList*) {};
    c.zones_not_sent = [](gpu::cardzones::OwnerLanded&) {};
    c.zones_landed = [](gpu::cardzones::OwnerLanded&) {};
    c.now = [] { return fg::Instant(fg::Nanos(static_cast<i64>(g_clock))); };
    c.sleep = [](std::chrono::nanoseconds d) { g_clock += static_cast<u64>(d.count()); };
    c.start_pacer = [] { ++g_pacers; };
    c.has_host = [] { return true; };
    fg::set_dlssfg_calls(c);
    fg::detail::reset_for_tests();
    fg::detail::reset_presenting_for_tests();
  }
  ~Calls() {
    fg::detail::reset_presenting_for_tests();
    fg::detail::reset_for_tests();
    fg::set_dlssfg_calls(before);
  }
  Calls(const Calls&) = delete;
  Calls& operator=(const Calls&) = delete;
};

}  // namespace

TEST(dlssfg_switch_on_again_and_off) {
  Calls calls;
  fg::detail::PresentingState& s = fg::detail::presenting_state();
  std::lock_guard held(s.lock);
  CK(fg::switch_to(s.presenting, ptr(5), {64, 64}, 28, fg::Generator::Fsr, 2) == 2);
  CK(s.presenting.has_value() && fg::generated_each() == 2 && fg::running() == fg::Generator::Fsr);
  CK(g_pacers == 1);
  CK(g_said.size() == 1 && g_said[0].starts_with("1 ") &&
     g_said[0].ends_with(" frame generation: on, 2 generated to each frame of the title (3x) generated_each=2"));
  // What is in use: nothing changes.
  s.presenting->anew = false;
  CK(fg::switch_to(s.presenting, ptr(5), {64, 64}, 28, fg::Generator::Fsr, 2) == 2);
  CK(!s.presenting->anew);
  // Another count: the same presenting side, starting anew; the pacer is not started again.
  s.presenting->failures = 3;
  CK(fg::switch_to(s.presenting, ptr(5), {64, 64}, 28, fg::Generator::Fsr, 1) == 1);
  CK(s.presenting->anew && s.presenting->failures == 0 && g_pacers == 1 && fg::generated_each() == 1);
  // Inputs gathered, then off: the presenting side and the inputs let go.
  {
    auto copies = std::make_shared<fg::InputCopies>();
    copies->depth = ptr<ID3D12Resource>(60);
    copies->vectors = ptr<ID3D12Resource>(61);
    fg::detail::InputState& in = fg::detail::inputs_state();
    fg::Inputs i;
    i.copies = copies;
    in.pending.emplace_back(usize{3}, std::move(i));
    in.pending_any.store(true);
    in.copies_ring[0] = std::move(copies);
  }
  g_said.clear();
  CK(fg::switch_to(s.presenting, ptr(5), {64, 64}, 28, fg::Generator::Fsr, 0) == 0);
  CK(!s.presenting.has_value() && fg::generated_each() == 0 && !fg::running().has_value());
  const fg::detail::InputState& in = fg::detail::inputs_state();
  CK(in.pending.empty() && !in.pending_any.load() && !in.copies_ring[0] && !in.submitted.has_value());
  // The swap chain and the fence let go, then the inputs' copies (depth first), then the line.
  CK(g_said.size() == 5 && g_said[0] == "obj 5" && g_said[1] == "obj 7" && g_said[2] == "rel 60" &&
     g_said[3] == "rel 61" && g_said[4] == "1 frame generation: off; the title's frames are presented as they are");
}

TEST(dlssfg_switch_with_no_fence_gives_the_generator_up) {
  Calls calls;
  g_fence = false;
  fg::detail::PresentingState& s = fg::detail::presenting_state();
  std::lock_guard held(s.lock);
  CK(fg::switch_to(s.presenting, ptr(5), {64, 64}, 28, fg::Generator::Mvfg, 1) == 0);
  CK(!s.presenting.has_value() && fg::generated_each() == 0 && g_pacers == 0);
  CK(fg::detail::state().gave_up[fg::index(fg::Generator::Mvfg)].get() != nullptr);
  CK(g_said.size() == 1 && g_said[0].starts_with("3 ") && g_said[0].find("no fence") != std::string::npos);
}

TEST(dlssfg_pacer_moves_what_waits_once_made_and_shows_what_is_due) {
  Calls calls;
  fg::detail::PresentingState& s = fg::detail::presenting_state();
  {
    std::lock_guard held(s.lock);
    CK(fg::switch_to(s.presenting, ptr(5), {64, 64}, 28, fg::Generator::Fsr, 1) == 1);
    fg::Presenting& p = *s.presenting;
    CK(p.pictures_for({64, 64}, 28, 1, {}) != nullptr);
    p.waiting.emplace_back(fg::Instant(fg::Nanos(10'000'000)), fg::Shown{false, 0});
    p.waiting.emplace_back(fg::Instant(fg::Nanos(20'000'000)), fg::Shown{true, 0});
    // The first generated picture is made (the fence passed 0) after 2 ms: what waits moves by 2 ms.
    p.anchor = std::pair<u64, fg::Instant>{0, fg::Instant{}};
  }
  g_clock = 2'000'000;
  g_said.clear();
  std::vector<std::optional<fg::Nanos>> waits;
  fg::pacer([&](std::unique_lock<std::mutex>& held, std::optional<fg::Nanos> at_most) {
    CK(held.owns_lock());
    waits.push_back(at_most);
    if (waits.size() > 3 || !at_most) return false;
    g_clock += static_cast<u64>(at_most->count());
    return true;
  });
  // Waited until the generated picture (12 ms), showed it; waited until the title's (22 ms), showed it; then
  // nothing waits: a wait without a time ends the pacer.
  CK(waits.size() == 3 && waits[0] == fg::Nanos(10'000'000) && waits[1] == fg::Nanos(10'000'000) && !waits[2]);
  CK(s.presented.load() == 2 && s.dropped.load() == 0);
  std::lock_guard held(s.lock);
  CK(s.presenting->waiting.empty() && !s.presenting->anchor.has_value());
}

TEST(dlssfg_before_resize_drops_what_waits) {
  Calls calls;
  fg::detail::PresentingState& s = fg::detail::presenting_state();
  fg::before_resize();  // none: nothing
  {
    std::lock_guard held(s.lock);
    CK(fg::switch_to(s.presenting, ptr(5), {64, 64}, 28, fg::Generator::Dlss, 1) == 1);
    s.presenting->waiting.emplace_back(fg::Instant{}, fg::Shown{false, 0});
    s.presenting->waiting.emplace_back(fg::Instant{}, fg::Shown{true, 0});
    s.presenting->anchor = std::pair<u64, fg::Instant>{1, fg::Instant{}};
    s.presenting->anew = false;
  }
  fg::before_resize();
  std::lock_guard held(s.lock);
  CK(s.dropped.load() == 2 && s.presenting->waiting.empty() && !s.presenting->anchor && s.presenting->anew);
}

TEST(dlssfg_inflight_resize_and_switch_off_retain_resources_after_the_wait_limit) {
  for (const bool resize : {false, true}) {
    for (const bool unavailable : {false, true}) {
      Calls calls;
      auto c = fg::dlssfg_calls();
      c.signal_only = [](void*, u64) {
        CK(false);  // The original submission already has a signal.
        return false;
      };
      fg::set_dlssfg_calls(c);
      auto& s = fg::detail::presenting_state();
      const auto resource = std::make_shared<int>(7);
      const auto change = [&](u32 n) { return fg::switch_to(s.presenting, ptr(5), {64, 64}, 28, fg::Generator::Fsr, n); };
      {
        std::lock_guard held(s.lock);
        CK(change(1) == 1);
        REQUIRE(s.presenting);
        REQUIRE(s.presenting->pictures_for({64, 64}, 28, 1, {}));
        CK(s.presenting->run("tracked", [](ID3D12GraphicsCommandList*, gpu::cardzones::OwnerLanded&) {}));
        s.presenting->retire(resource);
        if (unavailable) g_completed = ~u64{0};
        if (!resize) CK(change(0) == 0);
      }
      if (resize) CK(!fg::before_resize());
      CK(s.draining.load() && s.presenting && !s.retry_signal);
      CK(s.uncertain_submissions == 0 && resource.use_count() == 2);
      {
        std::lock_guard held(s.lock);
        REQUIRE(s.presenting);
        const auto original = s.presenting->pictures;
        CK(!s.presenting->pictures_for({64, 64}, 28, 1, {}));
        CK(!s.presenting->pictures_for({128, 64}, 28, 1, {}));
        CK(original && s.presenting->pictures == original);
      }
      int waits = 0;
      fg::pacer([&](std::unique_lock<std::mutex>& held, std::optional<fg::Nanos> timeout) {
        CK(held.owns_lock() && !timeout);
        ++waits;
        return false;
      });
      CK(waits == 1);
      CK(g_clock == (unavailable ? 0u : 2'000'000'000u));
      const u64 waited = g_clock;
      CK(!fg::before_resize() && g_clock == waited);
      CK(!fg::running() && fg::generated_each() == 0 && resource.use_count() == 2);
      g_completed = 1;
      CK(fg::before_resize() && !s.draining.load() && !s.presenting);
      CK(resource.use_count() == 1 && s.deferred_released == 1);
      CK(fg::before_resize() && s.deferred_released == 1);
    }
  }
}

TEST(dlssfg_rejected_list_can_be_reused_without_a_recovery_signal) {
  Calls calls;
  auto& s = fg::detail::presenting_state();
  std::lock_guard held(s.lock);
  const auto change = [&](u32 n) { return fg::switch_to(s.presenting, ptr(5), {64, 64}, 28, fg::Generator::Fsr, n); };
  CK(change(1) == 1);
  REQUIRE(s.presenting);
  const auto record = [](ID3D12GraphicsCommandList*, gpu::cardzones::OwnerLanded&) {};
  auto c = fg::dlssfg_calls();
  const auto submit = c.run_own;
  c.run_own = [](ID3D12GraphicsCommandList*, void*, u64) -> fg::RunResult {
    return {fg::Submission::NotSubmitted, "rejected before execute"};
  };
  c.signal_only = [](void*, u64) {
    CHECK(false);
    return false;
  };
  fg::set_dlssfg_calls(c);
  CK(!s.presenting->run("rejected", record));
  CK(!s.draining.load() && s.presenting->sent == 0 && s.uncertain_submissions == 0);
  c.run_own = submit;
  fg::set_dlssfg_calls(c);
  CK(s.presenting->run("submitted", record));
  CK(s.presenting->sent == 1 && s.presenting->lists.size() == 1 && !s.draining.load());
  g_completed = 1;
  CK(change(0) == 0 && !s.presenting);
}

TEST(dlssfg_timing_failure_after_signal_keeps_the_original_fence_without_retry) {
  Calls calls;
  auto c = fg::dlssfg_calls();
  c.run_own = [](ID3D12GraphicsCommandList*, void*, u64 target) -> fg::RunResult {
    CK(target == 1);
    g_said.emplace_back("execute");
    return {fg::Submission::Tracked, {}, 0, true};
  };
  c.signal_only = [](void*, u64) {
    g_said.emplace_back("retry");
    return false;
  };
  fg::set_dlssfg_calls(c);
  auto& s = fg::detail::presenting_state();
  {
    std::lock_guard held(s.lock);
    CK(fg::switch_to(s.presenting, ptr(5), {64, 64}, 28, fg::Generator::Fsr, 1) == 1);
    REQUIRE(s.presenting);
    auto& p = *s.presenting;
    CK(p.run("tracked", [](ID3D12GraphicsCommandList*, gpu::cardzones::OwnerLanded&) {}));
    CK(p.sent == 1 && p.lists.size() == 1 && p.lists.front().sent == 1);
    CK(!s.draining.load() && !s.retry_signal && s.uncertain_submissions == 0 && s.recovery_errors == 1);
  }
  g_completed = 1;
  CK(fg::before_resize() && g_clock == 0);
  CK(std::ranges::count(g_said, std::string("execute")) == 1);
  CK(std::ranges::count(g_said, std::string("retry")) == 0);
}

TEST(dlssfg_failed_signal_keeps_back_buffer_and_list_until_device_removal) {
  Calls calls;
  auto c = fg::dlssfg_calls();
  c.run_own = [](ID3D12GraphicsCommandList*, void*, u64) -> fg::RunResult {
    g_said.emplace_back("execute");
    return {fg::Submission::Uncertain, "signal failed"};
  };
  c.signal_only = [](void* fence, u64 target) {
    CK(fence == ptr(7) && target == 1);
    g_said.emplace_back("retry");
    return false;
  };
  c.device_removed = [] {
    CK(!fg::before_resize());  // A callback cannot re-enter the poll.
    return false;
  };
  c.overlay_shown = [] { return true; };
  c.overlay_record = [](ID3D12GraphicsCommandList*, ID3D12Resource*, i32, u32, u32) {
    return std::shared_ptr<void>(ptr(999), [](void*) {
      if (fg::detail::presenting_state().polling) CK(!fg::before_resize());
      g_said.emplace_back("panel released");
    });
  };
  c.zones_not_sent = [](gpu::cardzones::OwnerLanded&) { CHECK(false); };
  fg::set_dlssfg_calls(c);
  auto& s = fg::detail::presenting_state();
  {
    std::lock_guard held(s.lock);
    CK(fg::switch_to(s.presenting, ptr(5), {64, 64}, 28, fg::Generator::Fsr, 1) == 1);
    REQUIRE(s.presenting);
    auto& p = *s.presenting;
    CK(p.pictures_for({64, 64}, 28, 1, {}));
    REQUIRE(p.pictures);
    p.waiting.emplace_back(fg::Instant{}, fg::Shown{false, 0});
    p.waiting.emplace_back(fg::Instant(fg::Nanos(5'000'000)), fg::Shown{true, 0});
  }
  fg::pacer([](std::unique_lock<std::mutex>&, std::optional<fg::Nanos> delay) {
    CK(!delay);
    return false;
  });
  {
    std::lock_guard held(s.lock);
    REQUIRE(s.draining.load() && s.presenting && s.presenting->lists.size() == 1);
    auto& p = *s.presenting;
    CK(p.sent == 1 && p.lists[0].sent == 1 && p.waiting.empty() && s.dropped.load() == 1);
    p.show(fg::Shown{true, 0});
    CK(!p.run("blocked", [](ID3D12GraphicsCommandList*, gpu::cardzones::OwnerLanded&) {}));
  }
  const auto count = [](std::string_view line) { return std::ranges::count(g_said, std::string(line)); };
  CK(count("execute") == 1 && count("retry") == 0 && count("rel 9") == 0 && count("present 5") == 0);
  CK(!fg::before_resize() && g_clock == 0 && s.uncertain_submissions == 1);
  const auto completed = c.fence_completed;
  c.fence_completed = nullptr;
  fg::set_dlssfg_calls(c);
  CK(!fg::before_resize() && count("rel 9") == 0);
  c.fence_completed = completed;
  fg::set_dlssfg_calls(c);
  g_completed = ~u64{0};
  CK(!fg::before_resize() && count("rel 9") == 0);
  CK(count("retry") == 1 && count("panel released") == 0);
  c.device_removed = [] { return true; };
  fg::set_dlssfg_calls(c);
  CK(fg::before_resize() && count("rel 9") == 1 && g_clock == 0);
  CK(count("retry") == 1 && count("panel released") == 1);
  std::lock_guard held(s.lock);
  CK(!s.presenting && s.device_lost && s.deferred_released == 1 && !s.draining.load());
  CK(fg::switch_to(s.presenting, ptr(5), {64, 64}, 28, fg::Generator::Fsr, 1) == 0 && !s.presenting);
}

TEST(dlssfg_switch_off_keeps_a_failed_catch_up_until_its_own_target_completes) {
  Calls calls;
  auto c = fg::dlssfg_calls();
  c.run_own = [](ID3D12GraphicsCommandList*, void*, u64 target) -> fg::RunResult {
    if (target == 1) return {fg::Submission::Tracked, {}};
    CK(target == 2);
    return {fg::Submission::Uncertain, "catch up signal"};
  };
  c.signal_only = [](void* fence, u64 target) {
    CK(fence == ptr(7) && target == 2);
    CK(!fg::before_resize());
    g_said.emplace_back("retry");
    return true;
  };
  fg::set_dlssfg_calls(c);
  auto& s = fg::detail::presenting_state();
  auto resource = std::make_shared<int>(1);
  const auto change = [&](u32 n) { return fg::switch_to(s.presenting, ptr(5), {64, 64}, 28, fg::Generator::Fsr, n); };
  {
    std::lock_guard held(s.lock);
    CK(change(1) == 1);
    REQUIRE(s.presenting);
    auto& p = *s.presenting;
    CK(p.run("first", [](ID3D12GraphicsCommandList*, gpu::cardzones::OwnerLanded&) {}));
    p.retire(resource);
    CK(p.pictures_for({64, 64}, 28, 1, {}));
    p.waiting.emplace_back(fg::Instant{}, fg::Shown{true, 0});
    CK(change(0) == 0 && s.draining.load() && s.presenting);
    CK(change(0) == 0 && change(1) == 0 && fg::generated_each() == 0 && !fg::running());
    CK(s.presenting && s.presenting->sent == 2 && resource.use_count() == 2 && g_clock == 0);
  }
  g_completed = 1;
  CK(!fg::before_resize() && resource.use_count() == 2);
  CK(!fg::before_resize() && g_clock == 0 && s.uncertain_submissions == 1);
  g_completed = 2;
  CK(fg::before_resize() && resource.use_count() == 1);
  CK(!s.presenting && !s.draining.load() && s.deferred_released == 1);
  CK(std::ranges::count(g_said, std::string("retry")) == 1);
  std::lock_guard held(s.lock);
  CK(change(1) == 1 && g_pacers == 1);
}

TEST(dlssfg_reentrant_recovery_survives_allocation_failure_without_repeating_the_retry) {
  Calls calls;
  auto c = fg::dlssfg_calls();
  c.run_own = [](ID3D12GraphicsCommandList*, void*, u64) -> fg::RunResult {
    return {fg::Submission::Uncertain, {}, -1};
  };
  c.device_removed = []() -> bool { throw std::bad_alloc{}; };
  c.signal_only = [](void*, u64) -> bool {
    g_said.emplace_back("retry");
    throw std::bad_alloc{};
  };
  c.log = [](int, const std::string& text) {
    if (text.starts_with("frame generation disabled:") || text.starts_with("frame generation: retained lists")) {
      CK(!fg::before_resize());
      throw std::bad_alloc{};
    }
  };
  fg::set_dlssfg_calls(c);
  auto& s = fg::detail::presenting_state();
  {
    std::lock_guard held(s.lock);
    CK(fg::switch_to(s.presenting, ptr(5), {64, 64}, 28, fg::Generator::Fsr, 1) == 1);
    REQUIRE(s.presenting);
    auto& p = *s.presenting;
    CK(p.pictures_for({64, 64}, 28, 1, {}));
    p.show(fg::Shown{true, 0});
    CK(s.draining.load() && p.retained_back == ptr<ID3D12Resource>(9));
    CK(s.reason == fg::DeferredReason::Signal && s.signal_hr == -1);
  }
  CK(!fg::before_resize() && !s.polling && s.retry_signal && s.recovery_errors == 2);
  c.device_removed = [] { return false; };
  fg::set_dlssfg_calls(c);
  CK(!fg::before_resize() && !s.polling && !s.retry_signal);
  CK(!fg::before_resize() && g_clock == 0 && s.draining.load());
  CK(std::ranges::count(g_said, std::string("retry")) == 1);
  CK(std::ranges::count(g_said, std::string("rel 9")) == 0);
  g_completed = 1;
  CK(fg::before_resize() && !s.polling && !s.draining.load() && !s.presenting);
  CK(std::ranges::count(g_said, std::string("rel 9")) == 1 && s.recovery_errors == 5);
}

TEST(dlssfg_retirement_keeps_incomplete_captures_and_reserves_before_execute) {
  Calls calls;
  auto& s = fg::detail::presenting_state();
  std::lock_guard held(s.lock);
  CK(fg::switch_to(s.presenting, ptr(5), {64, 64}, 28, fg::Generator::Fsr, 1) == 1);
  REQUIRE(s.presenting);
  auto& p = *s.presenting;
  auto a = std::make_shared<int>(0);
  auto b = std::make_shared<int>(0);
  auto c = std::make_shared<int>(0);
  const auto record = [&](ID3D12GraphicsCommandList*, gpu::cardzones::OwnerLanded&) {
    CK(p.retiring.capacity() >= p.retiring.size() + 2);
  };
  CK(p.run("first", record));
  p.retire(a);
  p.retire(b);
  CK(p.run("second", record));
  p.retire(c);
  CK(a.use_count() == 2 && b.use_count() == 2 && c.use_count() == 2);
  g_completed = 1;
  CK(p.run("third", record));
  CK(a.use_count() == 1 && b.use_count() == 1 && c.use_count() == 2);
  CK(p.retiring.size() == 1 && p.retiring[0].first == 2);
  g_completed = 3;
  CK(fg::switch_to(s.presenting, ptr(5), {64, 64}, 28, fg::Generator::Fsr, 0) == 0);
  CK(!s.presenting && c.use_count() == 1);
}
