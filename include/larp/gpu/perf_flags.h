// Switches of the layer's optimizations of CPU overhead, read from the
// environment (port of larp-gpu perf_flags.rs). Unless marked opt-in, each
// defaults on and accepts 0 or off to disable. Read and logged once.
#pragma once

#include <optional>
#include <string_view>

#include "larp/core/base.h"

namespace larp::gpu::perf_flags {

// Whether a flag's value (none: not set) leaves its optimization on: unset,
// or anything but 0 / off (any case). Blanks around the value are ignored:
// `set LARP_OPT_COPY_BATCH=0 ` in a .cmd keeps the space, and the switch must
// still turn the path off.
[[nodiscard]] bool flag_on(std::optional<std::string_view> value) noexcept;

// LARP_FAST_HEAP_TABLES: fast heap table cache.
[[nodiscard]] bool fast_heap_tables();
// Optional per-thread recording and submission counts for card timing reports.
[[nodiscard]] bool producer_times();
// LARP_OPT_COPY_BATCH: copy-upload batching & coalescing.
[[nodiscard]] bool opt_copy_batch();
// LARP_OPT_VIEW_MIRROR: descriptor view mirror fast path.
[[nodiscard]] bool opt_view_mirror();
// LARP_OPT_LIST_REUSE: command-list reset/recycle fast path.
[[nodiscard]] bool opt_list_reuse();
// LARP_OPT_RELEASE_HELD: non-blocking release_held + bounded COM reaper.
[[nodiscard]] bool opt_release_held();
// LARP_OPT_SKIP_UNTOUCHED_LISTS: skip submitting untouched title command lists.
[[nodiscard]] bool opt_skip_untouched_lists();
// One in-run measurement only. The persistent priority modes remain disabled.
[[nodiscard]] bool record_priority_ab(std::optional<std::string_view> value) noexcept;
// LARP_OPT_COPY_FEEDER: the fed heap's copies sent between submissions by a thread of their own.
[[nodiscard]] bool opt_copy_feeder();
// LARP_COPY_SAME (opt-in): hash copy-queue uploads and report repeated payload at identical range (same bytes as the
// last piece to the same destination range); the count is diagnostic, not removable traffic.
// LARP_COPY_SAME_EVERY (default 8; 1 = every copy, invalid or 0 -> 8): watch 1 in N destinations; same counts are sampled.
[[nodiscard]] bool copy_same();
// Opt-in (1 or on): signal the last copy list before CPU cleanup, and
// amortize moving the backlog when the feeder takes a prefix.
[[nodiscard]] bool opt_early_copy_signal();
[[nodiscard]] bool opt_feed_cursor();
// LARP_OPT_COPY_COALESCE_GAP: max gap in bytes (0..4096, default 0) to bridge
// between adjacent fed-heap copies during drain.
[[nodiscard]] u32 copy_coalesce_gap();
// Opt-in (1 or on): let that gap be bridged on the copy feeder's bounded drain too. The gap is
// off there by default because a bounded drain takes a prefix of the queue and the gap's bytes
// are filled from the title's memory rather than from a copy of its own. Either way only gaps
// the whole-range checks allow are bridged: outside the card buffer's own bytes, outside the
// regions the GPU owns, outside what the copy queue is still writing.
[[nodiscard]] bool opt_coalesce_gap_on_feed();
// Opt-in (1 or on): prefer FAST_BUILD over FAST_TRACE for RT top-level acceleration structures.
[[nodiscard]] bool opt_rt_tlas_fast_build();
// Opt-in (1 or on): batch disjoint copy-queue buffer copies via ID3D12GraphicsCommandList12::CopyBufferRegions.
[[nodiscard]] bool opt_async_copy_batch();
// Opt-in (1 or on): batch disjoint Enhanced-Barrier texture uploads via ID3D12GraphicsCommandList12::CopyTextureRegions.
[[nodiscard]] bool opt_async_tex_copy_batch();
// Opt-in (1 or on): native depth/stencil UAVs (Agility 1.621) to skip depth colour twins.
[[nodiscard]] bool opt_native_depth_uav();
// Opt-in (1 or on): GPU timeline CopyDescriptors (Agility 1.722 preview, ResourceBindingTier >= 4).
[[nodiscard]] bool opt_gpu_copy_descriptors();
// Opt-in (1 or on): ID3D12GraphicsCommandList11 SignalBarrier/WaitBarrier on copy-queue lists.
[[nodiscard]] bool opt_fence_barriers();
// Opt-in (1 or on): log UI/dynamic texture upload and async copy batch diagnostics.
[[nodiscard]] bool ui_tex_diag();
[[nodiscard]] bool opted_in(std::optional<std::string_view> value) noexcept;

// For tests: a switch's answer whatever the environment says (0 off, 1 on;
// none: what the environment said). Not for the title's threads.
enum class Flag : u8 {
  FastHeapTables,
  OptCopyBatch,
  OptViewMirror,
  OptListReuse,
  OptReleaseHeld,
  OptSkipUntouchedLists,
  OptCopyFeeder,
  OptEarlyCopySignal,
  OptFeedCursor,
  CopySame,
  OptCoalesceGapOnFeed,
  OptRtTlasFastBuild,
  OptAsyncCopyBatch,
  OptAsyncTexCopyBatch,
  OptNativeDepthUav,
  OptGpuCopyDescriptors,
  OptFenceBarriers,
  UiTexDiag,
  Count,
};
namespace detail {
void force(Flag flag, std::optional<bool> on) noexcept;
void force_copy_coalesce_gap(std::optional<u32> gap) noexcept;
}

}  // namespace larp::gpu::perf_flags
