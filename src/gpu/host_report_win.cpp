// host.rs's report lines on Windows (gpu/host_report.h): the process's memory counters, VKD3D_CONFIG as the
// Rust's std::env::var reads it, the pipelines' removal note and the card's clock's threads.
#include <windows.h>

#include <d3d12.h>
#include <psapi.h>

#include <string>

#include "larp/core/prof.h"
#include "larp/gpu/host_report.h"
#include "larp/gpu/host_retire.h"
#include "larp/gpu/pipeline.h"

namespace larp::gpu::host {

namespace detail {

std::string pipeline_removal_note() { return pipeline::removal_note(); }

// std::env::var: nullopt when unset or not valid Unicode.
std::optional<std::string> vkd3d_config_env() {
  const wchar_t* const name = L"VKD3D_CONFIG";
  const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
  if (size == 0) return std::nullopt;
  std::wstring wide(size, L'\0');
  const DWORD got = GetEnvironmentVariableW(name, wide.data(), size);
  if (got >= size) return std::nullopt;
  wide.resize(got);
  if (wide.empty()) return std::string();
  const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), static_cast<int>(wide.size()),
                                        nullptr, 0, nullptr, nullptr);
  if (bytes <= 0) return std::nullopt;
  std::string out(static_cast<usize>(bytes), '\0');
  WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), static_cast<int>(wide.size()), out.data(), bytes,
                      nullptr, nullptr);
  return out;
}

}  // namespace detail

namespace {

// PROCESS_MEMORY_COUNTERS_EX2, including SDKs declaring only EX.
struct Counters {
  PROCESS_MEMORY_COUNTERS_EX process{};
  SIZE_T private_working_set = ~SIZE_T{0};
  ULONG64 shared_commit = ~ULONG64{0};
};

// stall::doing(Doing::Idle, 0) for as long as it lives.
struct Idle {
  Idle() {
    if (auto f = report_hooks().stall_idle) f(true);
  }
  ~Idle() {
    if (auto f = report_hooks().stall_idle) f(false);
  }
  Idle(const Idle&) = delete;
  Idle& operator=(const Idle&) = delete;
};

u64 clock_now() { return report_hooks().now ? report_hooks().now() : now_us(); }

}  // namespace

u64 private_bytes() {
  PROCESS_MEMORY_COUNTERS c{};
  c.cb = sizeof(c);
  K32GetProcessMemoryInfo(GetCurrentProcess(), &c, c.cb);
  return static_cast<u64>(c.PagefileUsage);
}

u64 private_resident(u64* committed) {
  Counters c;
  c.process.cb = sizeof c;
  const bool filled =
      K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&c), sizeof c) != 0;
  if (committed != nullptr) {
    // PagefileUsage reports private commit even when the working set
    // extension is missing. Only retry if the long query itself failed.
    *committed = filled ? static_cast<u64>(c.process.PagefileUsage) : private_bytes();
  }
  return private_resident_from(filled, static_cast<u64>(c.private_working_set)).value_or(0);
}

void graphics_present(bool on) {
  if (CardClock* clock = current_card_clock()) {
    const std::lock_guard lock(clock->lock);
    graphics_present_at(clock->state, on, clock_now());
  }
}

void graphics_frame() {
  std::optional<GraphicsGaps> window;
  if (CardClock* clock = current_card_clock()) {
    const std::lock_guard lock(clock->lock);
    window = graphics_frame_at(clock->state, clock_now());
  } else {
    // Even a failure to create the two clock fences should be visible.
    static std::atomic<u64> last{clock_now()};
    u64 before = last.load(std::memory_order_relaxed);
    const u64 at = clock_now();
    if (at >= before + 60'000'000 && last.compare_exchange_strong(before, at, std::memory_order_relaxed))
      log_text(Level::Info, "larp_gpu::host", graphics_gap_text({}, false));
  }
  if (window) {
    const bool watched = report_counters().card_clock_watched[0].load(std::memory_order_relaxed);
    log_text(Level::Info, "larp_gpu::host", graphics_gap_text(*window, watched));
  }
}

void card_clock_watch(CardClock& clock, usize queue) {
  const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (event == nullptr) {
    if (auto log = report_hooks().log) {
      log(Level::Warn, "card's clock: no event to wait on; its idle times stay 0");
    } else {
      log_text(Level::Warn, "larp_gpu::host", "card's clock: no event to wait on; its idle times stay 0");
    }
    return;
  }
  report_counters().card_clock_watched[queue].store(true, std::memory_order_relaxed);
  u64 seen = 0;
  for (;;) {
    u64 target = 0;
    {
      std::unique_lock lock(clock.lock);
      const Idle noted;
      clock.sent[queue].wait(lock, [&] { return clock.state.sent[queue] != seen; });
      target = clock.state.sent[queue];
    }
    {
      LARP_ZONE("card clock fence wait");
      if (SUCCEEDED(clock.fences[queue]->SetEventOnCompletion(target, event))) WaitForSingleObject(event, INFINITE);
    }
    seen = target;
    const std::scoped_lock lock(clock.lock);
    card_clock_reached(clock.state, queue, target, clock_now());
  }
}

void card_clock_held(CardClock& clock, usize queue) {
  const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (event == nullptr) return;
  const auto reached = [&](ID3D12Fence* fence, u64 value) {
    LARP_ZONE("card clock fence wait");
    if (fence->GetCompletedValue() < value && SUCCEEDED(fence->SetEventOnCompletion(value, event))) {
      WaitForSingleObject(event, INFINITE);
    }
  };
  const usize other = 1 - queue;
  if (queue == 0) {
    const std::lock_guard lock(clock.lock);
    clock.state.gaps.watching = true;
  }
  for (;;) {
    ClockWait wait;
    {
      std::unique_lock lock(clock.lock);
      const Idle noted;
      clock.waits[queue].wait(lock, [&] {
        const auto& pending = clock.state.waits[queue];
        return !pending.empty() && (!pending.front().copy || pending.front().before < clock.state.sent[queue]);
      });
      wait = clock.state.waits[queue].front();
      clock.state.waits[queue].pop_front();
    }
    ID3D12Fence* const dependency = wait.copy ? clock.copy : clock.host[other];
    // Often the feeder finished before there was even a consumer. Avoid
    // arming a graphics fence event for a dependency already satisfied.
    if (wait.copy && dependency->GetCompletedValue() >= wait.value) continue;
    reached(clock.fences[queue], wait.before);
    if (dependency->GetCompletedValue() >= wait.value) continue;
    {
      const std::scoped_lock lock(clock.lock);
      if (wait.copy)
        graphics_copy_at(clock.state, true, clock_now());
      else
        card_clock_held_from(clock.state, queue, clock_now());
    }
    reached(dependency, wait.value);
    const std::scoped_lock lock(clock.lock);
    if (wait.copy)
      graphics_copy_at(clock.state, false, clock_now());
    else
      card_clock_held_until(clock.state, queue, clock_now());
  }
}

}  // namespace larp::gpu::host
