// The title's life cycle (port of larp-hle modules/lifecycle.rs), its
// platform-neutral part: the notifications, the suspend before the end, the
// window fit and the title bar's theme choice; see the header. The window,
// the theme, the relaunch and the end of the process are in
// lifecycle_win.cpp.
#include "larp/hle/modules/lifecycle.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>

#include "larp/core/log.h"
#include "larp/core/platform.h"
#include "larp/hle/modules/placement.h"
#include "lifecycle_internal.h"

namespace larp::hle::lifecycle {

using internal::trimmed;

namespace {

// The constrained-before-quiesced delivery of the console. A desktop host
// does not deliver the constrained notification on a title window close.
detail::Notifications& constrained() {
  static detail::Notifications* n = new detail::Notifications;  // title threads until exit
  return *n;
}
detail::Notifications& routines() {
  static detail::Notifications* n = new detail::Notifications;
  return *n;
}

// How long the console lets suspend routines run before it ends the title.
constexpr std::chrono::seconds kSuspendDeadline{1};

constexpr u32 kInvalidParameter = 87;  // ERROR_INVALID_PARAMETER

// Whoever comes first (the routines or the deadline) runs `then`; the other
// waits for it, so the process never ends halfway through.
struct Ending {
  std::mutex lock;
  std::function<void()> then;
};

void finish(const std::shared_ptr<Ending>& ending, std::string_view how) {
  const std::lock_guard guard(ending->lock);
  LARP_LOG(Info, "hle", "title: ending", log_arg("how", how));
  if (std::function<void()> then = std::exchange(ending->then, nullptr)) then();
  internal::end_process();
}

}  // namespace

namespace internal {

std::string_view trimmed(std::string_view v) {
  const auto space = [](char c) { return c == ' ' || (c >= 9 && c <= 13); };
  while (!v.empty() && space(v.front())) v.remove_prefix(1);
  while (!v.empty() && space(v.back())) v.remove_suffix(1);
  return v;
}

}  // namespace internal

u32 RegisterAppStateChangeNotification(Routine* routine, void* context, usize* registration) {
  return routines().add(routine, context, registration);
}

void UnregisterAppStateChangeNotification(usize registration) { routines().remove(registration); }

u32 RegisterAppConstrainedChangeNotification(Routine* routine, void* context, usize* registration) {
  return constrained().add(routine, context, registration);
}

void UnregisterAppConstrainedChangeNotification(usize registration) { constrained().remove(registration); }

namespace detail {

std::pair<i32, i32> fit_into(const Area& area, i32 width, i32 height) noexcept {
  const i32 aw = area.right - area.left;
  const i32 ah = area.bottom - area.top;
  if (width <= 0 || height <= 0 || aw <= 0 || ah <= 0 || (width <= aw && height <= ah)) return {width, height};
  const double sx = static_cast<double>(aw) / static_cast<double>(width);
  const double sy = static_cast<double>(ah) / static_cast<double>(height);
  const double scale = sx < sy ? sx : sy;
  return {static_cast<i32>(static_cast<double>(width) * scale), static_cast<i32>(static_cast<double>(height) * scale)};
}

u32 Notifications::add(Routine* routine, void* context, usize* out) {
  if (routine == nullptr) return kInvalidParameter;
  if (out == nullptr) return kInvalidParameter;
  // One counter for every notification, as the Rust's.
  static std::atomic<usize> next{1};
  const usize id = next.fetch_add(1, std::memory_order_relaxed);
  const std::lock_guard guard(mu_);
  // The title's token is written before the routine can run.
  *out = id;
  entries_.push_back({id, routine, context});
  return 0;
}

void Notifications::remove(usize id) {
  const std::thread::id me = std::this_thread::get_id();
  std::unique_lock lock(mu_);
  std::erase_if(entries_, [id](const Entry& e) { return e.id == id; });
  done_.wait(lock, [&] {
    for (const Running& r : running_)
      if (r.id == id && r.thread != me) return false;
    return true;
  });
}

void Notifications::notify() {
  std::vector<usize> ids;
  {
    const std::lock_guard guard(mu_);
    for (const Entry& e : entries_) ids.push_back(e.id);
  }
  const std::thread::id me = std::this_thread::get_id();
  for (const usize id : ids) {
    Entry entry{};
    {
      const std::lock_guard guard(mu_);
      const auto it = std::find_if(entries_.begin(), entries_.end(), [id](const Entry& e) { return e.id == id; });
      if (it == entries_.end()) continue;
      entry = *it;
      running_.push_back({id, me});
    }
    entry.routine(1, entry.context);
    {
      const std::lock_guard guard(mu_);
      for (usize i = running_.size(); i-- > 0;) {
        if (running_[i].id == id && running_[i].thread == me) {
          running_[i] = running_.back();
          running_.pop_back();
          break;
        }
      }
    }
    done_.notify_all();
  }
}

void constrain_then_suspend(Notifications& constrained, Notifications& suspend) {
  constrained.notify();
  suspend.notify();
}

ThemeMode theme_mode(std::optional<std::string_view> text) noexcept {
  if (!text) return ThemeMode::Auto;
  const std::string_view t = trimmed(*text);
  if (t == "1") return ThemeMode::Dark;
  if (t == "0") return ThemeMode::Off;
  return ThemeMode::Auto;
}

std::optional<bool> wants_dark(ThemeMode mode, std::optional<u32> apps_use_light_theme) noexcept {
  switch (mode) {
    case ThemeMode::Off: return std::nullopt;
    case ThemeMode::Dark: return true;
    case ThemeMode::Auto: break;
  }
  return apps_use_light_theme == 0u;
}

}  // namespace detail

namespace {
// Set by the first `end_title`: the title is suspending to end.
std::atomic<bool> g_ending{false};
}  // namespace

bool title_ending() noexcept { return g_ending.load(std::memory_order_acquire); }

void end_title(std::string_view why, std::function<void()> then) {
  if (g_ending.exchange(true, std::memory_order_acq_rel)) return;
  LARP_LOG(Info, "hle", "title: constraining then suspending", log_arg("why", why));
  auto ending = std::make_shared<Ending>();
  ending->then = std::move(then);
  // Not on the calling thread: titles hand the suspend to their window
  // thread and wait for it inside the routine.
  std::thread([ending]() {
    ::larp::thread::set_name("larp: title suspend routines");
    placement::title_thread();
    detail::constrain_then_suspend(constrained(), routines());
    finish(ending, "suspended");
  }).detach();
  std::thread([ending]() {
    std::this_thread::sleep_for(kSuspendDeadline);
    finish(ending, "did not finish suspending in time");
  }).detach();
}

}  // namespace larp::hle::lifecycle
