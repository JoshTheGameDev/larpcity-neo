// Switches of the runtime's own optimisations (the console services in
// src/hle and the start in apps/larp), after the layer's perf_flags
// (larp/gpu/perf_flags.h) and design/LESSONS-FROM-LARP.md B.3: one switch per
// optimisation, read once, said once in the log with what it came to, and
// the old path kept beside the new one (the tests run both and compare).
//
// A switch takes 1, on, true, yes or 0, off, false, no (any case, blanks
// around the value ignored: cmd's `set X=1 && ...` stores "1 "). Unset or
// empty is the switch's default; so is any other value, with a warning.
// (Empty is not "on": a wrapper that exports X="" means "the default".)
//
// Each switch is read where its module is registered (`module()`), which the
// start does before the title runs, so a play.log has every line near its top:
//   perf: <label> (<VAR>) on=<bool> (default|set)
//
// The switches, their defaults and their exit plans (design/HYBRID.md,
// "Performance switches of the C++ runtime", has the measurements):
// - LARP_AUDIO_DECODE_THREAD, off: xapu.dll's commands and chad.dll's
//   convolutions run on a worker of each connection instead of the caller's
//   thread. On by default once an in-game drive shows no late audio; the
//   inline path then stays as the kill switch for one release, then goes.
// - LARP_DSTORAGE_WORKER_HANDLES, off: a storage read takes a handle of its
//   own on a drive known not to seek. Measured 1.7x to 2.4x the bytes a
//   second with 2 to 12 readers at once and 0.97x with one (3% less, the
//   same in three runs), so it is not on by default until the in-game gate
//   shows the storage workers' read time fall; then the old path stays as
//   the kill switch for one release.
// - LARP_DSTORAGE_STORE_ZLIB, off: zlib-only results are kept in the decoded
//   store. On by default only if the gate on a 6-core PC shows the worker
//   time fall without a longer tail; otherwise it stays an option (it trades
//   disk space and reads for CPU time).
// - LARP_SOUND_THREADS, off: the sound threads this runtime can name join
//   Windows' "Pro Audio" class (larp/hle/sound_class.h). On by default only
//   after an in-game leg on a 6-core PC with every core busy shows fewer
//   output gaps and no lower frame rate.
// - LARP_RESIDENCY_BY_CARD, off: the start sets LARP_RESIDENCY_PRIORITY=0 on
//   cards under 7 GiB when the user has not set it. On by default once a
//   6 GiB card has run the gate both ways on Neo.
#pragma once

#include <atomic>
#include <cstdlib>
#include <format>
#include <optional>
#include <string>
#include <string_view>

#include "larp/core/base.h"
#include "larp/core/log.h"

namespace larp::hle::perfsw {

// What a switch's value says: on, off, or nothing (unset, empty, or a word
// that is neither; `unknown` is then set for the last).
[[nodiscard]] constexpr std::optional<bool> switch_value(std::optional<std::string_view> value,
                                                         bool* unknown = nullptr) noexcept {
  if (unknown != nullptr) *unknown = false;
  if (!value) return std::nullopt;
  std::string_view v = *value;
  const auto blank = [](char c) { return c == ' ' || (c >= '\t' && c <= '\r'); };
  while (!v.empty() && blank(v.front())) v.remove_prefix(1);
  while (!v.empty() && blank(v.back())) v.remove_suffix(1);
  if (v.empty()) return std::nullopt;
  const auto is = [&](std::string_view word) {
    if (v.size() != word.size()) return false;
    for (usize i = 0; i < v.size(); ++i) {
      const char c = (v[i] >= 'A' && v[i] <= 'Z') ? static_cast<char>(v[i] + ('a' - 'A')) : v[i];
      if (c != word[i]) return false;
    }
    return true;
  };
  if (is("1") || is("on") || is("true") || is("yes")) return true;
  if (is("0") || is("off") || is("false") || is("no")) return false;
  if (unknown != nullptr) *unknown = true;
  return std::nullopt;
}

// One switch: its variable, what it turns on (for the log), its default.
class Switch {
 public:
  constexpr Switch(const char* var, const char* label, bool by_default) noexcept
      : var_(var), label_(label), default_(by_default) {}

  // The switch's answer: the environment's, read and said at the first call;
  // what a test forced instead, if it did.
  [[nodiscard]] bool on() noexcept {
    const u8 forced = forced_.load(std::memory_order_relaxed);
    if (forced != 0) return forced == 2;
    u8 state = state_.load(std::memory_order_acquire);
    if (state == 0) state = read();
    return state == 2;
  }

  // For tests: the answer whatever the environment says (none: the
  // environment's again). Not while the title's threads run.
  void force(std::optional<bool> on) noexcept {
    forced_.store(on ? (*on ? u8{2} : u8{1}) : u8{0}, std::memory_order_relaxed);
  }

  [[nodiscard]] const char* var() const noexcept { return var_; }
  [[nodiscard]] bool by_default() const noexcept { return default_; }

 private:
  u8 read() noexcept {
    const char* const raw = std::getenv(var_);
    bool unknown = false;
    const std::optional<bool> said =
        switch_value(raw != nullptr ? std::optional<std::string_view>(raw) : std::nullopt, &unknown);
    const bool on = said.value_or(default_);
    u8 expected = 0;
    const u8 state = on ? u8{2} : u8{1};
    // Two first readers: one of them says it.
    if (!state_.compare_exchange_strong(expected, state, std::memory_order_acq_rel)) return expected;
    if (unknown) {
      log_text(Level::Warn, "larp_hle::perf",
               std::format("{}: \"{}\" is none of 1, on, true, yes, 0, off, false, no; the default is used", var_,
                           raw));
    }
    log_text(Level::Info, "larp_hle::perf",
             std::format("perf: {} ({}) on={} ({})", label_, var_, on, said ? "set" : "default"));
    return state;
  }

  const char* var_;
  const char* label_;
  bool default_;
  // 0 not read, 1 off, 2 on.
  std::atomic<u8> state_{0};
  std::atomic<u8> forced_{0};
};

inline Switch audio_decode_thread{"LARP_AUDIO_DECODE_THREAD",
                                  "audio decode and reverb convolution on a worker, off the title's mixer thread",
                                  false};
// LARP_OPT_DSP_FMA, off: chad.dll's reverb convolution multiplies and adds
// its partitions' spectra with AVX2 and FMA, eight bins at a time, where the
// processor has both (the sums round once per bin instead of twice, so the
// samples differ from the scalar path's in the last bits).
inline Switch dsp_fma{"LARP_OPT_DSP_FMA", "reverb convolution's spectrum multiply-add with AVX2 and FMA", false};
inline Switch dstorage_worker_handles{
    "LARP_DSTORAGE_WORKER_HANDLES", "a file handle of its own for each storage read on drives that do not seek", false};
inline Switch dstorage_store_zlib{"LARP_DSTORAGE_STORE_ZLIB", "zlib-only results kept in the decoded-result store",
                                  false};
inline Switch sound_threads{"LARP_SOUND_THREADS",
                            "the XMA decoder, the title's mixer thread and the APU's caller in the Pro Audio class",
                            false};
inline Switch residency_by_card{
    "LARP_RESIDENCY_BY_CARD", "LARP_RESIDENCY_PRIORITY chosen by the card's memory at the start", false};

}  // namespace larp::hle::perfsw
