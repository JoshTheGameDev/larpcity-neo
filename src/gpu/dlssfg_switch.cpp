// dlssfg.rs (larp-gpu 06c7b857), part 3d1: taking up a generator and count (switch), the inputs let go
// (forget_inputs), the swap chain's resize (before_resize) and the pacer. See dlssfg.h.
#include <d3d12.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <format>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <utility>

#include "larp/core/log.h"
#include "larp/gpu/dlssfg.h"

namespace larp::gpu::dlssfg {

namespace {

constexpr std::string_view kModule = "larp_gpu::dlssfg";
constexpr auto kRelaxed = std::memory_order_relaxed;

const DlssfgCalls& calls() { return dlssfg_calls(); }

void info(const std::string& text) {
  if (calls().log) {
    calls().log(1, text);
    return;
  }
  log_text(Level::Info, kModule, text);
}

u64 completed(void* fence) { return calls().fence_completed ? calls().fence_completed(fence) : ~u64{0}; }
Instant now() { return calls().now ? calls().now() : std::chrono::steady_clock::now(); }

}  // namespace

bool detail::release_if_ready(std::unique_lock<std::mutex>& held) {
  auto& st = presenting_state();
  if (!st.draining.load(kRelaxed)) return true;
  if (st.polling || !st.presenting) return false;

  // Only a host present or resize polls. A failed signal can originate on the
  // pacer, which must finish attaching the list's captures before we retry.
  st.polling = true;
  const auto reason = std::exchange(st.reason, DeferredReason::None);
  const auto hr = static_cast<u32>(st.signal_hr);
  const bool retry = st.retry_signal;
  void* const fence = st.presenting->fence;
  const u64 target = st.presenting->sent;
  const usize lists = st.presenting->lists.size();
  const auto& c = calls();
  held.unlock();

  bool removed = false, ready = false, attempted = false, queued = false;
  u64 errors = 0;
  try {
    removed = c.device_removed && c.device_removed();
    ready = removed;
    if (!removed && c.fence_completed) {
      const u64 value = c.fence_completed(fence);
      ready = value != ~u64{0} && value >= target;
      if (!ready && retry && value != ~u64{0}) {
        // The original Signal may have succeeded before bookkeeping failed.
        // Never repeat a completed signal or retry a retry.
        attempted = true;
        queued = c.signal_only && c.signal_only(fence, target);
      }
    }
    // Captures needed by any submitted lists now belong to those lists or
    // the retained presenter. Discard stale inputs even if Signal never works.
    if (reason != DeferredReason::None || ready) forget_inputs();
  } catch (const std::bad_alloc&) {
    // A failed probe is no evidence of completion. Keep the owner and allow
    // the next host call to poll, without replaying a signal we already tried.
    ++errors;
    ready = false;
  }
  if (reason != DeferredReason::None || attempted) {
    try {
      const char* why = reason == DeferredReason::Allocation ? "allocation failed during submission"
                        : reason == DeferredReason::Fence    ? "unavailable completion"
                                                             : "uncertain queue signal";
      const char* status = removed ? "device removed" : ready ? "complete" : queued ? "retry queued" : "unconfirmed";
      const auto code = hr ? std::format(" (HRESULT {:#010x})", hr) : std::string{};
      const auto text = std::format("frame generation disabled: {}{}, {} lists, fence {} ({})",
                                    why, code, lists, target, status);
      if (c.log)
        c.log(2, text);
      else
        log_text(Level::Warn, kModule, text);
    } catch (const std::bad_alloc&) {
      ++errors;
    }
  }
  held.lock();
  st.recovery_errors += errors;
  if (attempted || ready) st.retry_signal = false;
  if (!ready) {
    st.polling = false;
    return false;
  }

  // Keep draining true until the last reference is gone. Detach the GPU
  // resources under lock and let go of them outside it. The pacer may wake
  // and callbacks may re-enter, but cannot reuse the owner or resize yet.
  st.presenting->let_go(&held);
  st.presenting.reset();
  st.device_lost = removed;
  const u64 uncertain = st.uncertain_submissions;
  const u64 released = ++st.deferred_released;
  const u64 failed = st.recovery_errors;
  held.unlock();
  bool log_failed = false;
  try {
    info(std::format("frame generation: retained lists released after {} (submissions uncertain {}, owners released {}, "
                     "recovery errors {})",
                     removed ? "device removal" : "fence completion", uncertain, released, failed));
  } catch (const std::bad_alloc&) {
    log_failed = true;
  }
  held.lock();
  if (log_failed) ++st.recovery_errors;
  st.polling = false;
  st.draining.store(false, std::memory_order_release);
  return true;
}

void forget_inputs() {
  detail::InputState& in = detail::inputs_state();
  // Preserve the release order and avoid releasing textures under an input lock.
  decltype(in.pending) pending;
  {
    std::lock_guard held(in.pending_lock);
    pending.swap(in.pending);
    in.pending_any.store(false, kRelaxed);
  }
  while (!pending.empty()) pending.erase(pending.begin());
  std::optional<Inputs> submitted;
  {
    std::lock_guard held(in.submitted_lock);
    submitted = std::exchange(in.submitted, std::nullopt);
  }
  submitted.reset();
  std::array<std::shared_ptr<InputCopies>, kInputRingSize> copies{};
  {
    std::lock_guard held(in.copies_lock);
    copies.swap(in.copies_ring);
    in.copies_key = {};
    in.copies_next = 0;
  }
  for (auto& slot : copies) slot.reset();
}

u32 switch_to(std::optional<Presenting>& presenting, void* swap_chain, std::array<u32, 2> size, i32 format,
              Generator generator, u32 wanted) {
  detail::State& s = detail::state();
  const auto& state = detail::presenting_state();
  if (state.draining.load(kRelaxed) || state.device_lost) return 0;
  const u32 current = generated_each();
  if (wanted == current && (wanted == 0 || running() == generator)) return current;
  if (wanted == 0) {
    if (presenting) {
      // Showing the last kept frame can itself fail after submission. Do
      // not move the owner off the shared state until that risk has passed.
      presenting->catch_up();
      if (state.draining.load(kRelaxed)) return 0;
      if (!presenting->wait()) {
        presenting->defer_release(DeferredReason::Fence);
        return 0;
      }
      presenting->land();
      presenting.reset();
    }
    forget_inputs();
    s.generated_each.store(0, kRelaxed);
    s.running.store(0, kRelaxed);
    info("frame generation: off; the title's frames are presented as they are");
    return 0;
  }
  if (presenting) {
    presenting->anew = true;
    presenting->earlier.reset();
    presenting->failures = 0;
  } else {
    // Of frames before it was on, and maybe of one long before.
    forget_inputs();
    std::optional<Presenting> made = Presenting::make(swap_chain, size, format);
    if (!made) {
      give_up(generator, "no fence", [] { return std::optional<std::string>(); });
      return 0;
    }
    presenting = std::move(made);
    // The Rust's `static PACER: Once`.
    if (!detail::presenting_state().pacer_started.exchange(true) && calls().start_pacer) calls().start_pacer();
  }
  s.generated_each.store(wanted, kRelaxed);
  s.running.store(static_cast<u32>(index(generator)) + 1, kRelaxed);
  info(std::format("{} frame generation: on, {} generated to each frame of the title ({}x) generated_each={}",
                   name(generator), wanted, wanted + 1, wanted));
  return wanted;
}

bool before_resize() {
  detail::PresentingState& s = detail::presenting_state();
  std::unique_lock held(s.lock);
  if (!detail::release_if_ready(held)) return false;
  if (!s.presenting) return true;
  Presenting& p = *s.presenting;
  s.dropped.fetch_add(p.waiting.size(), kRelaxed);
  p.waiting.clear();
  p.anchor.reset();
  p.anew = true;
  p.earlier.reset();
  if (p.wait()) return true;
  p.defer_release(DeferredReason::Fence);
  return false;
}

void pacer(const PacerWait& wait) {
  if (calls().frame_thread) calls().frame_thread();
  if (!(calls().has_host && calls().has_host())) return;
  detail::PresentingState& s = detail::presenting_state();
  std::unique_lock held(s.lock);
  std::optional<Presenting>& presenting = s.presenting;
  for (;;) {
    // A host thread may be polling the fence or releasing the owner's
    // resources outside this lock. Only a new presentation can wake us.
    if (s.draining.load(kRelaxed)) {
      if (!wait(held, std::nullopt)) return;
      continue;
    }
    if (presenting) presenting->land();
    // The first generated picture not yet made: once the card has made it, the pictures that wait move by the time
    // that took, so that each follows the one before by a whole step. Looked at every half millisecond; waited for
    // and shifted by at most anchor_wait_cap (interval / (each + 1) - margin), so the title's own picture (Kept,
    // queued at interval * each / (each + 1)) always stays strictly ahead of its next present across 2x, 3x, and 4x.
    if (presenting && presenting->anchor) {
      Presenting& p = *presenting;
      const auto [value, since] = *p.anchor;
      const bool made = completed(p.fence) >= value;
      // Instant::elapsed: none where the clock reads before `since`.
      const Nanos took = std::max(Nanos{0}, std::chrono::duration_cast<Nanos>(now() - since));
      const u32 each = std::max({static_cast<u32>(p.waiting.size()), generated_each(), u32{1}});
      const Nanos most = anchor_wait_cap(p.interval, each);
      if (made || took >= most) {
        p.anchor.reset();
        const Nanos shift = std::min(took, most);
        for (std::pair<Instant, Shown>& w : p.waiting) w.first += shift;
      } else {
        if (!wait(held, Nanos{500'000})) return;
        continue;
      }
    }
    std::optional<Instant> due;
    if (presenting && !presenting->waiting.empty()) due = presenting->waiting.front().first;
    if (!due) {
      if (!wait(held, std::nullopt)) return;
      continue;
    }
    const Instant at = *due;
    const Instant t = now();
    if (at > t) {
      if (!wait(held, std::chrono::duration_cast<Nanos>(at - t))) return;
      continue;
    }
    if (presenting) {
      if (const std::optional<std::pair<Shown, u64>> taken = take_due(presenting->waiting, t)) {
        if (taken->second != 0) s.dropped.fetch_add(taken->second, kRelaxed);
        presenting->show(taken->first);
      }
    }
  }
}

void pacer_thread() {
  pacer([](std::unique_lock<std::mutex>& held, std::optional<Nanos> at_most) {
    std::condition_variable& waiting = detail::presenting_state().waiting;
    if (at_most) {
      waiting.wait_for(held, *at_most);
    } else {
      waiting.wait(held);
    }
    return true;
  });
}

}  // namespace larp::gpu::dlssfg
