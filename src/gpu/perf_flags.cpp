#include "larp/gpu/perf_flags.h"

#include <atomic>
#include <string>

#include "larp/core/log.h"
#include "perf_flags_host.h"

namespace larp::gpu::perf_flags {
namespace {

// What a test forced: 0 nothing, 1 off, 2 on.
std::atomic<u8> g_forced[static_cast<usize>(Flag::Count)];
std::atomic<i32> g_forced_copy_coalesce_gap{-1};

bool blank(char c) noexcept { return c == ' ' || (c >= '\t' && c <= '\r'); }

// The environment's answer for `var`, said in the log.
bool read(const char* var, const char* label, bool default_on = true) {
  const auto setting = host::environment(var);
  const bool on = default_on ? flag_on(setting) : opted_in(setting);
  const std::string text = std::string("perf: ") + label + " (" + var + ")";
  log_text(Level::Info, "larp_gpu::perf_flags", text + (on ? " on=true" : " on=false"));
  return on;
}

bool answer(Flag flag, bool from_environment) noexcept {
  const u8 forced = g_forced[static_cast<usize>(flag)].load(std::memory_order_relaxed);
  return forced == 0 ? from_environment : forced == 2;
}

}  // namespace

bool flag_on(std::optional<std::string_view> value) noexcept {
  if (!value) return true;
  std::string_view v = *value;
  while (!v.empty() && blank(v.front())) v.remove_prefix(1);
  while (!v.empty() && blank(v.back())) v.remove_suffix(1);
  if (v == "0") return false;
  if (v.size() != 3) return true;
  const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
  return !(lower(v[0]) == 'o' && lower(v[1]) == 'f' && lower(v[2]) == 'f');
}

bool opted_in(std::optional<std::string_view> value) noexcept {
  auto v = value.value_or("");
  while (!v.empty() && blank(v.front())) v.remove_prefix(1);
  while (!v.empty() && blank(v.back())) v.remove_suffix(1);
  return v == "1" || (v.size() == 2 && (v[0] == 'o' || v[0] == 'O') && (v[1] == 'n' || v[1] == 'N'));
}

bool opt_early_copy_signal() {
  static const bool on = read("LARP_OPT_EARLY_COPY_SIGNAL", "signal copies before upload cleanup", false);
  return answer(Flag::OptEarlyCopySignal, on);
}

bool opt_feed_cursor() {
  static const bool on = read("LARP_OPT_FEED_CURSOR", "amortize partial heap drains", false);
  return answer(Flag::OptFeedCursor, on);
}

bool fast_heap_tables() {
  static const bool on = read("LARP_FAST_HEAP_TABLES", "fast heap table cache");
  return answer(Flag::FastHeapTables, on);
}

bool producer_times() {
  static const bool on = read("LARP_PRODUCER_TIMES", "per-thread draw and submission counts", false);
  return on;
}

bool opt_copy_batch() {
  static const bool on = read("LARP_OPT_COPY_BATCH", "copy-upload batching & coalescing");
  return answer(Flag::OptCopyBatch, on);
}

bool opt_view_mirror() {
  static const bool on = read("LARP_OPT_VIEW_MIRROR", "descriptor view mirror fast path");
  return answer(Flag::OptViewMirror, on);
}

bool opt_list_reuse() {
  static const bool on = read("LARP_OPT_LIST_REUSE", "command-list reset/recycle fast path");
  return answer(Flag::OptListReuse, on);
}

bool opt_release_held() {
  static const bool on = read("LARP_OPT_RELEASE_HELD", "non-blocking release_held + bounded COM reaper");
  return answer(Flag::OptReleaseHeld, on);
}

bool opt_skip_untouched_lists() {
  static const bool on = read("LARP_OPT_SKIP_UNTOUCHED_LISTS", "skip submitting untouched title command lists");
  return answer(Flag::OptSkipUntouchedLists, on);
}

bool record_priority_ab(std::optional<std::string_view> value) noexcept {
  auto v = value.value_or("");
  while (!v.empty() && blank(v.front())) v.remove_prefix(1);
  while (!v.empty() && blank(v.back())) v.remove_suffix(1);
  return v.size() == 2 && (v[0] == 'a' || v[0] == 'A') && (v[1] == 'b' || v[1] == 'B');
}

bool opt_copy_feeder() {
  static const bool on = read("LARP_OPT_COPY_FEEDER", "fed heap copies sent between submissions");
  return answer(Flag::OptCopyFeeder, on);
}

bool copy_same() {
  static const bool on = read("LARP_COPY_SAME", "report repeated payload at identical range", false);
  return answer(Flag::CopySame, on);
}

bool opt_coalesce_gap_on_feed() {
  static const bool on = read("LARP_OPT_COALESCE_GAP_ON_FEED", "fed heap gap bridging on the feeder's drain", false);
  return answer(Flag::OptCoalesceGapOnFeed, on);
}

bool opt_rt_tlas_fast_build() {
  static const bool on = read("LARP_RT_TLAS_FAST_BUILD", "prefer fast build for RT top-level structures", false);
  return answer(Flag::OptRtTlasFastBuild, on);
}

bool opt_async_copy_batch() {
  static const bool on = read("LARP_ASYNC_COPY_BATCH", "batched async CopyBufferRegions", false);
  return answer(Flag::OptAsyncCopyBatch, on);
}

bool opt_async_tex_copy_batch() {
  static const bool on = read("LARP_ASYNC_TEX_COPY_BATCH", "batched async CopyTextureRegions", false);
  return answer(Flag::OptAsyncTexCopyBatch, on);
}

bool opt_native_depth_uav() {
  static const bool on = read("LARP_NATIVE_DEPTH_UAV", "native depth/stencil UAVs (1.621)", false);
  return answer(Flag::OptNativeDepthUav, on);
}

bool opt_gpu_copy_descriptors() {
  static const bool on = read("LARP_GPU_COPY_DESCRIPTORS", "GPU timeline CopyDescriptors (1.722 preview)", false);
  return answer(Flag::OptGpuCopyDescriptors, on);
}

bool opt_fence_barriers() {
  static const bool on = read("LARP_FENCE_BARRIERS", "command-list fence barriers (1.620+)", false);
  return answer(Flag::OptFenceBarriers, on);
}

bool ui_tex_diag() {
  static const bool on = read("LARP_UI_TEX_DIAG", "UI texture upload diagnostics", false);
  return answer(Flag::UiTexDiag, on);
}

u32 copy_coalesce_gap() {
  static const u32 env_gap = []() -> u32 {
    u32 gap = 0u;
    const auto value = host::environment("LARP_OPT_COPY_COALESCE_GAP");
    if (value) {
      std::string_view v(*value);
      while (!v.empty() && blank(v.front())) v.remove_prefix(1);
      while (!v.empty() && blank(v.back())) v.remove_suffix(1);
      if (!v.empty()) {
        u64 parsed = 0;
        bool ok = true;
        for (const char c : v) {
          if (c < '0' || c > '9') {
            ok = false;
            break;
          }
          parsed = parsed * 10u + static_cast<u64>(c - '0');
          if (parsed > 4096u) {
            parsed = 4096u;
            break;
          }
        }
        if (ok) gap = static_cast<u32>(parsed);
      }
    }
    log_text(Level::Info, "larp_gpu::perf_flags",
             "perf: fed heap copy coalesce gap (LARP_OPT_COPY_COALESCE_GAP) bytes=" + std::to_string(gap));
    return gap;
  }();
  const i32 forced = g_forced_copy_coalesce_gap.load(std::memory_order_relaxed);
  return forced >= 0 ? static_cast<u32>(forced) : env_gap;
}

namespace detail {
void force(Flag flag, std::optional<bool> on) noexcept {
  g_forced[static_cast<usize>(flag)].store(on ? (*on ? u8{2} : u8{1}) : u8{0}, std::memory_order_relaxed);
}
void force_copy_coalesce_gap(std::optional<u32> gap) noexcept {
  if (!gap) {
    g_forced_copy_coalesce_gap.store(-1, std::memory_order_relaxed);
  } else {
    const u32 clamped = *gap > 4096u ? 4096u : *gap;
    g_forced_copy_coalesce_gap.store(static_cast<i32>(clamped), std::memory_order_relaxed);
  }
}
}  // namespace detail

}  // namespace larp::gpu::perf_flags
