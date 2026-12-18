#include "larp/core/overlay_gate.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <format>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>

#include "larp/core/log.h"

namespace larp::overlay_gate {

namespace {

// How long the hold runs after the overlay's window was last seen, and how often the windows are
// asked. 30 ms covers a menu that blinks, a window made and destroyed inside one screen change, and a
// focus lost and won in the same frame: without it the title's input and Streamline's frame generation
// flip over every time one of those happens. 8 ms asks often enough that a menu opening is held before
// the title's next poll, and one ask is a GetForegroundWindow and two or three cheap follow-ups.
constexpr u64 kHoldUs = 30'000;
constexpr u64 kAskUs = 8'000;

// The overlay's window must be seen this many times in a row before the hold starts, so a window that
// lives for one sample cannot take the input away for a whole hold. Once the hold is on, one sighting
// is enough to run it on: a menu that blinks for a sample would otherwise have to be seen twice again
// and the input could come back in the middle of a page.
constexpr u32 kSeenRun = 2;

// `LARP_OVERLAY_GATE` and `LARP_OVERLAY_FG`: 1, on, true, yes; 0, off, false, no. Unset, empty or
// anything else: the default. The same words and the same tolerance of cmd's blanks as every other
// switch of the runtime (larp/hle/perf_switch.h).
[[nodiscard]] std::optional<bool> switch_value(std::optional<std::string_view> value) noexcept {
  if (!value) return std::nullopt;
  std::string_view v = *value;
  const auto blank = [](char c) { return c == ' ' || (c >= '\t' && c <= '\r'); };
  while (!v.empty() && blank(v.front())) v.remove_prefix(1);
  while (!v.empty() && blank(v.back())) v.remove_suffix(1);
  const auto equal = [](std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (usize i = 0; i < a.size(); ++i) {
      char x = a[i], y = b[i];
      if (x >= 'A' && x <= 'Z') x = static_cast<char>(x + 32);
      if (y >= 'A' && y <= 'Z') y = static_cast<char>(y + 32);
      if (x != y) return false;
    }
    return true;
  };
  if (v.empty()) return std::nullopt;
  if (equal(v, "1") || equal(v, "on") || equal(v, "true") || equal(v, "yes")) return true;
  if (equal(v, "0") || equal(v, "off") || equal(v, "false") || equal(v, "no")) return false;
  return std::nullopt;
}

[[nodiscard]] std::optional<bool> read_switch(const char* name) noexcept {
  if (const char* const value = std::getenv(name)) return switch_value(std::string_view{value});
  return std::nullopt;
}

// How long a hold runs, in microseconds: kHoldUs unless LARP_OVERLAY_HOLD_MS says otherwise. Read once.
std::atomic<u64> g_hold_us{kHoldUs};

// LARP_OVERLAY_DIAG=1: say each window the probe sees in front while the game does not have the screen,
// with its class, whether it is of this process and whether it is in the topmost/layered band. A menu
// that does not hold the input is otherwise invisible here, which is the question to answer first.
std::atomic<bool> g_diag{false};

struct State {
  std::atomic<bool> gate_on{true};
  std::atomic<bool> fg_on{true};
  std::atomic<bool> switches_read{false};

  std::atomic<u32> source{none};    // how the last ask reached its answer
  std::atomic<bool> held_now{false};  // what the title's input and frame generation are told
  std::atomic<u64> hold_until_us{0};  // the hold runs to this moment
  std::atomic<u32> seen{0};           // the overlay's window, seen in a row
  std::atomic<u64> last_ask_us{0};

  std::atomic<u64> flips{0};          // changes of the held state
  std::atomic<u64> asks{0};           // probes actually run
  std::atomic<u64> front_seen{0};     // probes where the game did not have the screen
  std::atomic<bool> say_pending{false};
  std::mutex text_lock;
  std::string pending;  // the line status_line() hands out
  std::string window;   // the overlay's window, for the log
};

State& state() noexcept {
  static State s;
  return s;
}

u64 now_us() noexcept {
  return static_cast<u64>(
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

void read_switches_once(State& s) noexcept {
  if (s.switches_read.exchange(true, std::memory_order_relaxed)) return;
  const std::optional<bool> gate = read_switch("LARP_OVERLAY_GATE");
  const std::optional<bool> fg = read_switch("LARP_OVERLAY_FG");
  if (const std::optional<bool> diag = read_switch("LARP_OVERLAY_DIAG")) g_diag.store(*diag, std::memory_order_relaxed);
  if (const char* const ms = std::getenv("LARP_OVERLAY_HOLD_MS")) {
    const long v = std::strtol(ms, nullptr, 10);
    if (v >= 1 && v <= 10000) g_hold_us.store(static_cast<u64>(v) * 1000, std::memory_order_relaxed);
  }
  const bool gate_on = gate.value_or(true);
  const bool fg_on = fg.value_or(true);
  s.gate_on.store(gate_on, std::memory_order_relaxed);
  s.fg_on.store(fg_on, std::memory_order_relaxed);
  log_text(Level::Info, "larp::overlay_gate",
           std::format("an overlay window of a mod menu holds the title's input (LARP_OVERLAY_GATE) on={} {}; "
                       "frame generation stands aside with it (LARP_OVERLAY_FG) on={} {}; hold_ms={} diag={}",
                       gate_on, gate ? "(set)" : "(default)", fg_on, fg ? "(set)" : "(default)",
                       g_hold_us.load(std::memory_order_relaxed) / 1000,
                       g_diag.load(std::memory_order_relaxed)));
}

// The state machine, with the clock handed in so it can be tested. The overlay's window, seen kSeenRun
// times in a row, holds; the hold then runs for kHoldUs after the last time it was seen, so a single
// sample that misses it cannot hand the input back in the middle of a menu.
void apply(State& s, bool raw, u64 at) noexcept {
  const bool holding = at < s.hold_until_us.load(std::memory_order_relaxed);
  if (raw) {
    const u32 seen = s.seen.load(std::memory_order_relaxed) + 1;
    s.seen.store(seen, std::memory_order_relaxed);
    if (seen >= kSeenRun || holding)
      s.hold_until_us.store(at + g_hold_us.load(std::memory_order_relaxed), std::memory_order_relaxed);
  } else {
    s.seen.store(0, std::memory_order_relaxed);
  }
  const bool next = at < s.hold_until_us.load(std::memory_order_relaxed);
  if (next == s.held_now.load(std::memory_order_relaxed)) return;
  s.held_now.store(next, std::memory_order_relaxed);
  const u64 flips = s.flips.fetch_add(1, std::memory_order_relaxed) + 1;
  // Said for the first twenty changes and then every hundredth, so a window that cannot make up its
  // mind cannot write the play.log full.
  if (flips > 20 && flips % 100 != 0) return;
  std::lock_guard held(s.text_lock);
  s.pending = next
                  ? std::format("overlay window {} has the screen: the title's input is held{}", s.window,
                                s.fg_on.load(std::memory_order_relaxed) ? ", frame generation stands aside" : "")
                  : std::format("overlay window gone: the title's input is back (#{} of them)", flips);
  s.say_pending.store(true, std::memory_order_relaxed);
}

}  // namespace

void sample() noexcept {
  State& s = state();
  read_switches_once(s);
  const u64 at = now_us();
  if (at >= s.last_ask_us.load(std::memory_order_relaxed) + kAskUs) {
    s.last_ask_us.store(at, std::memory_order_relaxed);
    const bool gated = s.gate_on.load(std::memory_order_relaxed);
    s.asks.fetch_add(1, std::memory_order_relaxed);
    const platform::Probe probe = gated ? platform::probe() : platform::Probe{};
    s.source.store(probe.source, std::memory_order_relaxed);
    std::lock_guard held(s.text_lock);
    if (probe.window != s.window) s.window = probe.window;
    apply(s, gated && probe.raw, at);
    return;
  }
  apply(s, s.source.load(std::memory_order_relaxed) != none, at);
}

bool gate_enabled() noexcept {
  State& s = state();
  read_switches_once(s);
  return s.gate_on.load(std::memory_order_relaxed);
}

bool fg_enabled() noexcept {
  State& s = state();
  read_switches_once(s);
  return s.fg_on.load(std::memory_order_relaxed);
}

bool held() noexcept {
  if (!gate_enabled()) return false;
  return state().held_now.load(std::memory_order_relaxed);
}

u32 sources() noexcept { return state().source.load(std::memory_order_relaxed); }

// The two hooks the platform's probe uses when LARP_OVERLAY_DIAG=1. They live in namespace platform
// because that is the side that calls them; their answers come from this file's own state.
namespace platform {
bool diagnostics() noexcept {
  read_switches_once(state());
  return g_diag.load(std::memory_order_relaxed);
}

void note_front_window(std::string_view text) noexcept {
  State& s = state();
  const u64 seen = s.front_seen.fetch_add(1, std::memory_order_relaxed) + 1;
  // Said for the first ten and then every fiftieth, so a desktop full of overlapping windows cannot
  // write the play.log full.
  if (seen > 10 && seen % 50 != 0) return;
  log_text(Level::Info, "larp::overlay_gate", std::format("front window: {} (#{} seen)", text, seen));
}
}  // namespace platform

std::string status_line() noexcept {
  State& s = state();
  if (!s.say_pending.exchange(false, std::memory_order_relaxed)) return {};
  std::lock_guard held(s.text_lock);
  return std::move(s.pending);
}

void set_switches_for_tests(bool gate, bool fg) noexcept {
  State& s = state();
  s.switches_read.store(true, std::memory_order_relaxed);
  s.gate_on.store(gate, std::memory_order_relaxed);
  s.fg_on.store(fg, std::memory_order_relaxed);
}

void reset_for_tests() noexcept {
  State& s = state();
  s.gate_on.store(true, std::memory_order_relaxed);
  s.fg_on.store(true, std::memory_order_relaxed);
  s.switches_read.store(true, std::memory_order_relaxed);  // a test says what it wants by calling the setter
  s.source.store(none, std::memory_order_relaxed);
  s.held_now.store(false, std::memory_order_relaxed);
  s.hold_until_us.store(0, std::memory_order_relaxed);
  s.seen.store(0, std::memory_order_relaxed);
  s.last_ask_us.store(0, std::memory_order_relaxed);
  s.flips.store(0, std::memory_order_relaxed);
  s.asks.store(0, std::memory_order_relaxed);
  s.front_seen.store(0, std::memory_order_relaxed);
  s.say_pending.store(false, std::memory_order_relaxed);
  {
    std::lock_guard held(s.text_lock);
    s.pending.clear();
    s.window.clear();
  }
  platform::forget();
}

void sample_at_for_tests(bool raw, u64 at_us) noexcept {
  State& s = state();
  {
    std::lock_guard held(s.text_lock);
    if (raw && s.window.empty()) s.window = "KeroseneOverlayWindow (test)";
  }
  apply(s, raw, at_us);  // apply takes the lock itself
}

bool held_for_tests(u64 at_us) noexcept {
  State& s = state();
  if (!s.gate_on.load(std::memory_order_relaxed)) return false;
  return at_us < s.hold_until_us.load(std::memory_order_relaxed);
}

#if !defined(_WIN32)
// No window system to ask, so the hold never starts on its own. overlay_win.cpp has the real answers.
namespace platform {
Probe probe() noexcept { return {}; }
void forget() noexcept {}
}  // namespace platform
#endif

}  // namespace larp::overlay_gate
