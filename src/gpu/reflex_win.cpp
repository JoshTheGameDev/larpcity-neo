// reflex.rs: the driver's low latency mode through NVAPI, the frames'
// numbers from tick to present, and the log's line.
#include "larp/gpu/reflex.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <deque>
#include <format>
#include <mutex>
#include <utility>

#include "env_win.h"
#include "larp/core/log.h"
#include "larp/core/switch.h"
#include "larp/gpu/present_hooks.h"

namespace larp::gpu::reflex {

namespace {

constexpr std::string_view kModule = "larp_gpu::reflex";
constexpr auto kRelaxed = std::memory_order_relaxed;
constexpr u8 kNone = 0xff;

using detail::Api;
using detail::Kind;

// The driver's functions, or why there are none; made once.
struct Loaded {
  bool ok = false;
  Api api;
  std::string why;
};
std::atomic<const Loaded*> g_api{nullptr};
std::mutex g_loading;

std::atomic<u8> g_wanted{static_cast<u8>(Mode::On)};
std::atomic<u8> g_given{kNone};
std::atomic<bool> g_active{false};

i32 __cdecl unused_mode(void*, detail::SleepMode*) { return -1; }
i32 __cdecl unused_sleep(void*) { return -1; }
i32 __cdecl unused_marker(void*, detail::Marker*) { return -1; }

Loaded load() {
  const present::PresentHooks hooks = present::present_hooks();
  ID3D12Device* const device = hooks.host_device != nullptr ? hooks.host_device() : nullptr;
  if (device == nullptr) return {false, {}, "no host device"};
  if (hooks.slfg_reflex_ready != nullptr && hooks.slfg_reflex_ready()) {
    log_text(Level::Info, kModule,
             "Reflex: through Streamline (its frame generation needs Streamline's Reflex and PCL markers)");
    return {true, Api{true, nullptr, unused_mode, unused_sleep, unused_marker}, {}};
  }
  const HMODULE module = LoadLibraryW(L"nvapi64.dll");
  if (module == nullptr) return {false, {}, "no nvapi64.dll: the card's driver is not NVIDIA's"};
  const FARPROC found = GetProcAddress(module, "nvapi_QueryInterface");
  if (found == nullptr) return {false, {}, "nvapi64.dll has no nvapi_QueryInterface"};
  const auto query = reinterpret_cast<void*(__cdecl*)(u32)>(reinterpret_cast<void*>(found));
  void* const initialize = query(detail::kInitialize);
  if (initialize == nullptr) return {false, {}, "NVAPI has no NvAPI_Initialize"};
  void* const set_sleep_mode = query(detail::kSetSleepMode);
  if (set_sleep_mode == nullptr) return {false, {}, "NVAPI has no NvAPI_D3D_SetSleepMode"};
  void* const sleep = query(detail::kSleep);
  if (sleep == nullptr) return {false, {}, "NVAPI has no NvAPI_D3D_Sleep"};
  void* const marker = query(detail::kSetLatencyMarker);
  if (marker == nullptr) return {false, {}, "NVAPI has no NvAPI_D3D_SetLatencyMarker"};
  const i32 status = reinterpret_cast<i32(__cdecl*)()>(initialize)();
  if (status != 0) return {false, {}, std::format("NvAPI_Initialize: status {}", status)};
  return {true,
          Api{false, device, reinterpret_cast<i32(__cdecl*)(void*, detail::SleepMode*)>(set_sleep_mode),
              reinterpret_cast<i32(__cdecl*)(void*)>(sleep),
              reinterpret_cast<i32(__cdecl*)(void*, detail::Marker*)>(marker)},
          {}};
}

const Loaded* loaded_or_load() {
  if (const Loaded* have = g_api.load(std::memory_order_acquire)) return have;
  const std::lock_guard guard(g_loading);
  if (const Loaded* have = g_api.load(std::memory_order_acquire)) return have;
  const Loaded* made = new Loaded(load());  // kept for the run
  g_api.store(made, std::memory_order_release);
  return made;
}

// The mode wanted now: Streamline's frame generation needs its Reflex, so
// off is on while it is live and frames are asked for.
u8 wanted_now() {
  const u8 wanted = g_wanted.load(kRelaxed);
  if (wanted != static_cast<u8>(Mode::Off)) return wanted;
  const present::PresentHooks hooks = present::present_hooks();
  const bool live = hooks.slfg_live != nullptr && hooks.slfg_live();
  const bool asked = live && hooks.dlssfg_asked_count != nullptr && hooks.dlssfg_asked_count() != 0;
  return asked ? static_cast<u8>(Mode::On) : wanted;
}

void give(u8 wanted) {
  static std::mutex giving;
  const std::lock_guard one(giving);
  if (g_given.load(kRelaxed) == wanted) return;
  const bool on = wanted != static_cast<u8>(Mode::Off);
  const Loaded* const api = on ? loaded_or_load() : g_api.load(std::memory_order_acquire);
  bool active = false;
  if (api == nullptr) {
  } else if (!api->ok) {
    if (on) log_text(Level::Info, kModule, std::format("Reflex: not available: {}", api->why));
  } else {
    const bool boost = wanted == static_cast<u8>(Mode::Boost);
    detail::SleepMode mode{};
    mode.version = detail::kVersion<detail::SleepMode>;
    mode.low_latency = on ? 1 : 0;
    mode.boost = boost ? 1 : 0;
    mode.minimum_interval_us = 0;
    mode.use_markers = 1;
    mode.use_min_queue_time = 0;
    i32 status = -1;
    if (api->api.streamline) {
      const auto reflex_set = present::present_hooks().slfg_reflex_set;
      if (reflex_set != nullptr) status = reflex_set((on ? 1u : 0u) + (boost ? 1u : 0u));
    } else {
      status = api->api.set_sleep_mode(api->api.device, &mode);
    }
    if (status != 0) {
      log_text(Level::Warn, kModule,
               std::format("Reflex: NvAPI_D3D_SetSleepMode refused the low latency mode (status -3: the driver has "
                           "none) status={}",
                           status));
    } else if (on) {
      log_text(Level::Info, kModule,
               std::format("Reflex: low latency mode on; the update thread sleeps before each game tick for as long "
                           "as the driver says boost={}",
                           boost));
      active = true;
    } else {
      log_text(Level::Info, kModule, "Reflex: low latency mode off");
    }
  }
  g_active.store(active, kRelaxed);
  g_given.store(wanted, kRelaxed);
}

// The driver's functions while the mode is on.
const Api* api() {
  const u8 wanted = wanted_now();
  if (g_given.load(kRelaxed) != wanted) give(wanted);
  if (!g_active.load(kRelaxed)) return nullptr;
  const Loaded* const have = g_api.load(std::memory_order_acquire);
  return have != nullptr && have->ok ? &have->api : nullptr;
}

// Frames are numbered from 1, by whichever thread starts one.
std::atomic<u64> g_last{0};
u64 number() { return g_last.fetch_add(1, kRelaxed) + 1; }

// The frame of the tick being run (only the update thread ticks), and the
// last one whose heaps flipped.
std::atomic<u64> g_tick{0};
std::atomic<u64> g_flipped{0};
// The frame the update thread has built and the render thread has not begun,
// 0 for none.
std::atomic<u64> g_built{0};

// A frame's number, and whether a tick gave it.
using Frame = std::pair<u64, bool>;
// Frames whose token item the render thread has posted and the submit thread
// has not run, oldest first, and the frame the submit thread is in.
struct Submitting {
  std::deque<Frame> posted;
  std::optional<Frame> current;
};
std::mutex g_submitting_lock;
Submitting g_submitting;
// The render thread ends a frame only when the submit thread has made the
// present before last (one present is in flight), so more posted frames than
// this are of items that did not come to the origin event.
constexpr usize kPosted = 4;

// Since the last line.
std::atomic<u64> g_sleeps{0};
std::atomic<u64> g_slept_us{0};
std::atomic<u64> g_longest_us{0};
std::atomic<u64> g_of_a_tick{0};
std::atomic<u64> g_of_their_own{0};
std::atomic<u64> g_not_begun{0};
std::atomic<u64> g_not_run{0};
std::atomic<u64> g_refused{0};

std::atomic<u64> g_presenting{0};
std::atomic<u64> g_last_claimed{0};

void mark(const Api& a, u64 frame, Kind kind) {
  if (a.streamline) {
    const auto pcl = present::present_hooks().slfg_pcl_marker;
    if (pcl == nullptr || pcl(frame, static_cast<u32>(kind)) != 0) g_refused.fetch_add(1, kRelaxed);
    return;
  }
  detail::Marker marker{};
  marker.version = detail::kVersion<detail::Marker>;
  marker.frame = frame;
  marker.kind = static_cast<u32>(kind);
  if (a.marker(a.device, &marker) != 0) g_refused.fetch_add(1, kRelaxed);
}

// 0: not read; 1: on; 2: off.
std::atomic<u8> g_sleep_enabled{0};
bool sleep_enabled() {
  u8 on = g_sleep_enabled.load(kRelaxed);
  if (on == 0) {
    const auto value = env::var(L"LARP_REFLEX_SLEEP");
    on = detail::parse_sleep_enabled(value ? std::optional<std::string_view>(*value) : std::nullopt) ? 1 : 2;
    u8 unread = 0;
    if (g_sleep_enabled.compare_exchange_strong(unread, on, kRelaxed) && on == 2)
      log_text(Level::Info, kModule,
               "Reflex: pre-tick CPU sleep disabled (LARP_REFLEX_SLEEP=0); Streamline Reflex & PCL markers remain "
               "active for frame generation");
    on = g_sleep_enabled.load(kRelaxed);
  }
  return on == 1;
}

}  // namespace

void set(Mode mode) noexcept { g_wanted.store(static_cast<u8>(mode), kRelaxed); }

std::string status() {
  const u8 wanted = wanted_now();
  if (g_given.load(kRelaxed) != wanted)
    return std::string(present::text("status.reflex_next_frame", "Given to the driver at the title's next frame."));
  const bool on = wanted != static_cast<u8>(Mode::Off);
  const Loaded* const have = g_api.load(std::memory_order_acquire);
  if (have != nullptr && !have->ok && on) {
    const std::string_view args[] = {have->why};
    return present::format_template(present::text("status.not_there", "Not there: {0}."), args);
  }
  if (on && !g_active.load(kRelaxed))
    return std::string(present::text("status.reflex_refused", "The driver refused the mode."));
  return {};
}

void tick_begin() {
  const Api* const a = api();
  if (a == nullptr) return;
  const u64 frame = number();
  if (sleep_enabled()) {
    const auto before = std::chrono::steady_clock::now();
    bool refused = false;
    if (a->streamline) {
      const auto sleep = present::present_hooks().slfg_reflex_sleep;
      refused = sleep == nullptr || sleep(frame) != 0;
    } else {
      refused = a->sleep(a->device) != 0;
    }
    if (refused) g_refused.fetch_add(1, kRelaxed);
    detail::slept(static_cast<u64>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - before).count()));
  }
  g_tick.store(frame, kRelaxed);
  mark(*a, frame, Kind::SimulationStart);
}

void tick_end() {
  const u64 frame = g_tick.exchange(0, kRelaxed);
  if (frame == 0) return;
  if (const Api* const a = api()) mark(*a, frame, Kind::SimulationEnd);
}

void frame_built() noexcept {
  const u64 frame = g_tick.load(kRelaxed);
  if (frame != 0 && g_flipped.exchange(frame, kRelaxed) != frame && g_built.exchange(frame, kRelaxed) != 0)
    g_not_begun.fetch_add(1, kRelaxed);
}

void frame_posted(u64 token) {
  const u64 built = g_built.exchange(0, kRelaxed);
  if (token != 0) {
    g_not_begun.fetch_add(built != 0 ? 1 : 0, kRelaxed);
    return;
  }
  if (!g_active.load(kRelaxed)) return;
  const Frame frame = built != 0 ? Frame{built, true} : Frame{number(), false};
  const std::lock_guard guard(g_submitting_lock);
  g_submitting.posted.push_back(frame);
  while (g_submitting.posted.size() > kPosted) {
    g_submitting.posted.pop_front();
    g_not_run.fetch_add(1, kRelaxed);
  }
}

void submit_begin() {
  const Api* const a = api();
  if (a == nullptr) return;
  u64 frame = 0;
  {
    const std::lock_guard guard(g_submitting_lock);
    const u64 prev = g_last_claimed.load(kRelaxed);
    while (!g_submitting.posted.empty() && g_submitting.posted.front().first <= prev) {
      g_submitting.posted.pop_front();
      g_not_run.fetch_add(1, kRelaxed);
    }
    Frame next;
    if (g_submitting.posted.empty()) {
      next = Frame{number(), false};
    } else {
      next = g_submitting.posted.front();
      g_submitting.posted.pop_front();
    }
    g_submitting.current = next;
    frame = next.first;
  }
  mark(*a, frame, Kind::SubmitStart);
}

u64 claim_present_frame() {
  const Api* const a = api();
  if (a == nullptr) return 0;
  Frame current;
  {
    const std::lock_guard guard(g_submitting_lock);
    const u64 prev = g_last_claimed.load(kRelaxed);
    if (g_submitting.current) {
      current = *g_submitting.current;
      g_submitting.current.reset();
    } else {
      current = Frame{number(), false};
    }
    if (current.first <= prev) current = Frame{number(), false};
    g_last_claimed.store(current.first, kRelaxed);
  }
  (current.second ? g_of_a_tick : g_of_their_own).fetch_add(1, kRelaxed);
  g_presenting.store(current.first, kRelaxed);
  return current.first;
}

void mark_submit_end(u64 frame) {
  if (frame == 0) return;
  if (const Api* const a = api()) mark(*a, frame, Kind::SubmitEnd);
}

void mark_present_start(u64 frame) {
  if (frame == 0) return;
  if (const Api* const a = api()) mark(*a, frame, Kind::PresentStart);
}

u64 present_begin() {
  const u64 frame = claim_present_frame();
  if (frame == 0) return 0;
  mark_submit_end(frame);
  mark_present_start(frame);
  return frame;
}

u64 presenting() noexcept { return g_active.load(kRelaxed) ? g_presenting.load(kRelaxed) : 0; }

void present_end(u64 frame) {
  if (frame == 0) return;
  if (const Api* const a = api()) mark(*a, frame, Kind::PresentEnd);
}

void line() {
  const auto [sleeps, debug] = detail::lines();
  if (sleeps) log_text(Level::Info, kModule, *sleeps);
  if (debug) log_text(Level::Debug, kModule, *debug);
}

namespace detail {

bool parse_sleep_enabled(std::optional<std::string_view> value) {
  if (!value) return true;
  std::string word(switches::detail::trimmed(*value));
  for (char& ch : word)
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  return !(word == "0" || word == "off" || word == "false" || word == "no");
}

std::optional<std::string> sleeps_line(const Counts& c) {
  if (c.sleeps == 0) return std::nullopt;
  return std::format(
      "  Reflex: {} sleeps before a game tick since the last line, {:.1f} ms on average, the longest {:.1f} ms",
      c.sleeps, static_cast<f64>(c.slept_us) / 1e3 / static_cast<f64>(c.sleeps), static_cast<f64>(c.longest_us) / 1e3);
}

std::string debug_line(const Counts& c) {
  return std::format(
      "Reflex since the last line: {} sleeps before a game tick, {:.1f} ms on average, the longest {:.1f} ms; "
      "presents with a tick's frame number {} and with one of their own {}; built frames the render thread did not "
      "begin {} and posted ones the submit thread did not {}; calls refused {}",
      c.sleeps, static_cast<f64>(c.slept_us) / 1e3 / static_cast<f64>(c.sleeps > 1 ? c.sleeps : 1),
      static_cast<f64>(c.longest_us) / 1e3, c.of_a_tick, c.of_their_own, c.not_begun, c.not_run, c.refused);
}

std::pair<std::optional<std::string>, std::optional<std::string>> lines() {
  Counts c;
  c.sleeps = g_sleeps.exchange(0, kRelaxed);
  c.slept_us = g_slept_us.exchange(0, kRelaxed);
  c.longest_us = g_longest_us.exchange(0, kRelaxed);
  if (!g_active.load(kRelaxed)) return {};
  c.of_a_tick = g_of_a_tick.exchange(0, kRelaxed);
  c.of_their_own = g_of_their_own.exchange(0, kRelaxed);
  c.not_begun = g_not_begun.exchange(0, kRelaxed);
  c.not_run = g_not_run.exchange(0, kRelaxed);
  c.refused = g_refused.exchange(0, kRelaxed);
  return {sleeps_line(c), debug_line(c)};
}

void set_slept(u64 us, u64 longest_us) noexcept {
  g_slept_us.store(us, kRelaxed);
  g_longest_us.store(longest_us, kRelaxed);
}

void slept(u64 us) noexcept {
  g_sleeps.fetch_add(1, kRelaxed);
  g_slept_us.fetch_add(us, kRelaxed);
  u64 longest = g_longest_us.load(kRelaxed);
  while (longest < us && !g_longest_us.compare_exchange_weak(longest, us, kRelaxed)) {
  }
}

void reset(std::optional<Api> api) {
  {
    const std::lock_guard guard(g_loading);
    // The one before is kept: a thread may still read it.
    g_api.store(api ? new Loaded{true, *api, {}} : nullptr, std::memory_order_release);
  }
  g_wanted.store(static_cast<u8>(Mode::On), kRelaxed);
  g_given.store(kNone, kRelaxed);
  g_active.store(false, kRelaxed);
  for (std::atomic<u64>* count : {&g_last, &g_tick, &g_flipped, &g_built, &g_sleeps, &g_slept_us, &g_longest_us,
                                  &g_of_a_tick, &g_of_their_own, &g_not_begun, &g_not_run, &g_refused, &g_presenting,
                                  &g_last_claimed})
    count->store(0, kRelaxed);
  const std::lock_guard guard(g_submitting_lock);
  g_submitting.posted.clear();
  g_submitting.current.reset();
}

void set_active(bool on) noexcept { g_active.store(on, kRelaxed); }

}  // namespace detail

}  // namespace larp::gpu::reflex
