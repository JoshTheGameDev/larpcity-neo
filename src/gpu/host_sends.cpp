#include "larp/gpu/scatter.h"
// host.rs's sends ahead of a submission (gpu-host-15b1; host.rs 8041-8528, 8901-8923). See host_sends.h.
#include "larp/gpu/host_sends.h"

#include <array>
#include <format>
#include <mutex>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>

#include "larp/core/prof.h"
#include "larp/gpu/allocators.h"
#include "larp/gpu/cardzones.h"
#include "larp/gpu/host_copies.h"
#include "larp/gpu/host_relay.h"
#include "larp/gpu/host_report.h"
#include "larp/gpu/host_retire.h"
#include "larp/gpu/queues.h"
#include "larp/gpu/async_route.h"
#include "larp/gpu/submitzones.h"
#ifdef _WIN32
#include "larp/gpu/scatter_win.h"
#endif

namespace larp::gpu::host {

namespace {

SendCalls g_calls = real_send_calls();

const SendCalls& c() noexcept { return g_calls; }
const ListsCalls& l() noexcept { return lists_calls(); }

constexpr auto RX = std::memory_order_relaxed;

ID3D12Resource* res(const pieces::HostRef& r) noexcept { return static_cast<ID3D12Resource*>(r.get()); }

usize add(usize a, u64 b) noexcept {
  const usize n = static_cast<usize>(b);
  return a > ~usize{0} - n ? ~usize{0} : a + n;
}

// The submitzones::host closure's end: `list` closed and sent to `queue`.
std::expected<void, WinError> close_and_execute(void* queue, ID3D12GraphicsCommandList* list) {
  LARP_ZONE("copy list close and execute");
  if (auto closed = l().close(list); !closed) return std::unexpected(closed.error());
  auto cl = l().cast_command_list(list);
  if (!cl) return std::unexpected(cl.error());
  c().execute(queue, *cl);
  l().release(*cl);
  return {};
}

// The readback objects' bytes up on the graphics queue, behind every compute flight that names them: the list,
// sent (none: failed, said).
std::optional<Small> readback_up(Host& host, std::span<const shadow::OwnedSend> owned) {
  c().graphics_send(host, queues::kSendReadback, [owned](const Touch& t) {
    for (const shadow::OwnedSend& send : owned) {
      if (t.names(reinterpret_cast<usize>(send.copy.get()))) return true;
    }
    return false;
  });
  std::optional<Small> got = small_list(host);
  if (!got) {
    c().fail("no host list to send readback objects' bytes up");
    return std::nullopt;
  }
  // The Rust's two locals: the list goes before the lease.
  std::unique_ptr<list::HeldLease> lease = std::move(got->lease);
  ListRef list = std::move(got->list);
  got.reset();
  l().layer(list.get(), true, "layer: readback objects' bytes up");
  auto sent = [&]() -> std::expected<void, WinError> {
    // What shaders of submissions before wrote, first.
    c().uav_barrier(list.get());
    // In the order they were made: a later one holds later bytes.
    for (const shadow::OwnedSend& send : owned) {
      c().copy_region(list.get(), c().copy_buffer(send.copy), 0, send.upload.get(), send.offset, send.len);
    }
    l().layer_close(list.get());
    return submitzones::host([&] { return close_and_execute(host.queues[queues::kGraphics], list.get()); });
  }();
  if (!sent) {
    c().fail(std::format("readback objects' bytes could not be sent up ({})", error_text(sent.error())));
    return std::nullopt;
  }
  card_sent(host, queues::kGraphics);
  Small out;
  out.list = std::move(list);
  out.lease = std::move(lease);
  return out;
}

using Local = std::array<u64, 2 * kCopyClasses>;

template <class InfoFn>
void emit_copy_run(ID3D12GraphicsCommandList* list, copy_stream::Runs& runs, usize k, std::span<const CopyRef> copies,
                   const InfoFn& info, bool opt, Local& local) {
  const auto async_fn = c().copy_regions_async;
  if (async_fn == nullptr) {
    runs.emit(k, info, opt, [&](usize i, u64 len) {
      const CopyRef& x = copies[i];
      // The list is open and the caller keeps both buffers alive; emission joins only contiguous ranges in the
      // same pair of buffers.
      c().copy_region(list, x.to, x.at, x.from, x.offset, len);
      local[2 * static_cast<usize>(x.class_)] += 1;
      local[2 * static_cast<usize>(x.class_) + 1] += len;
    });
    return;
  }
  thread_local std::vector<BufferCopyRegion> batch;
  batch.clear();
  bool safe_batch = true;
  ID3D12Resource* first_dst = nullptr;
  bool multi_dst = false;
  runs.emit(k, info, opt, [&](usize i, u64 len) {
    const CopyRef& x = copies[i];
    if (x.to == x.from || len == 0) safe_batch = false;
    if (first_dst == nullptr) {
      first_dst = x.to;
    } else if (x.to != first_dst) {
      multi_dst = true;
    }
    batch.push_back(BufferCopyRegion{x.to, x.at, x.from, x.offset, len});
    local[2 * static_cast<usize>(x.class_)] += 1;
    local[2 * static_cast<usize>(x.class_) + 1] += len;
  });
  if (safe_batch && batch.size() > 1 && multi_dst) {
    thread_local std::unordered_set<ID3D12Resource*> dst_set;
    dst_set.clear();
    dst_set.reserve(batch.size());
    for (const BufferCopyRegion& e : batch) dst_set.insert(e.dst);
    for (const BufferCopyRegion& e : batch) {
      if (dst_set.contains(e.src)) {
        safe_batch = false;
        break;
      }
    }
  }
  if (safe_batch && batch.size() > 1 && async_fn(list, batch)) return;
  for (const BufferCopyRegion& e : batch) c().copy_region(list, e.dst, e.dst_offset, e.src, e.src_offset, e.bytes);
}

#ifdef _WIN32
void copy_send_refs_with_list(Host& host, u64 number, std::span<const CopyRef> copies, std::optional<Small> first_list);

bool record_copy_and_scatter(Host& host, u64 number, std::span<const CopyRef> native_copies,
                             std::span<const CopyRef> heap_copies) {
  const usize min_count = scatter::min_copies();
  if (native_copies.empty() || heap_copies.size() < min_count || heap_copies.size() > 65535) return false;
  ID3D12Resource* const heap_dst = heap_copies.front().to;
  if (!heap_dst) return false;
  for (const CopyRef& x : native_copies) {
    if (x.to == heap_dst || x.from == heap_dst) return false;
  }
  for (const CopyRef& h : heap_copies) {
    if (h.class_ != CopyClass::Heap || h.to != heap_dst || !h.from || h.from == heap_dst ||
        !scatter::fits(h.offset, h.at, h.len)) {
      return false;
    }
  }
  auto make_info = [](std::span<const CopyRef> src) {
    return [src](usize i) {
      const CopyRef& x = src[i];
      return copy_stream::Info{reinterpret_cast<usize>(x.to), reinterpret_cast<usize>(x.from), x.at, x.offset, x.len,
                               static_cast<usize>(x.class_)};
    };
  };
  auto prepare_runs = [&](std::span<const CopyRef> src) {
    return copy_stream::prepare(src.size(), make_info(src), [src] {
      return copy_runs_core(src.size(), [src](usize i) {
        return std::tuple{reinterpret_cast<usize>(src[i].to), src[i].at, src[i].len};
      });
    });
  };
  copy_stream::Runs native_runs = prepare_runs(native_copies);
  copy_stream::Runs heap_runs = prepare_runs(heap_copies);
  const usize native_count = native_runs.len();
  const bool opt = c().opt_copy_batch();
  if (native_count == 0 || heap_runs.len() == 0 || (native_count > 1 && !opt)) return false;
  std::optional<Small> got = copy_list(host);
  if (!got) {
    c().fail("no list for the copy queue");
    return true;
  }
  ID3D12GraphicsCommandList7* barrier_list = nullptr;
  if (native_count > 1) {
    if (auto list7 = l().cast7(got->list.get())) barrier_list = *list7;
  }
  Local local{};
  u64 heap_records = 0;
  u64 heap_bytes = 0;
  if ((native_count <= 1 || barrier_list != nullptr) &&
      scatter_heap(host.device, *got, heap_copies, heap_runs, heap_records, heap_bytes)) {
    local[0] = heap_records;
    local[1] = heap_bytes;
    const auto native_info = make_info(native_copies);
    auto sent = submitzones::host([&]() -> std::expected<void, WinError> {
      for (usize r = 0; r < native_count; ++r) {
        if (r > 0) c().copy_barrier(barrier_list);
        emit_copy_run(got->list.get(), native_runs, r, native_copies, native_info, opt, local);
      }
      return close_and_execute(host.copy_queue, got->list.get());
    });
    if (barrier_list != nullptr) l().release(barrier_list);
    if (!sent) {
      c().fail(std::format("scatter submission failed ({})", error_text(sent.error())));
      return true;
    }
    ListPools& p = list_pools();
    p.scatter_records.fetch_add(heap_records, RX);
    p.scatter_lists.fetch_add(1, RX);
    keep_copy(number, std::move(*got));
    for (usize idx = 0; idx < local.size(); ++idx) {
      if (local[idx] != 0) p.copy_counts[idx].fetch_add(local[idx], RX);
    }
    p.copy_counts[kCopyListCount].fetch_add(1, RX);
    p.copies_unsignalled.store(true, RX);
    return true;
  }
  if (barrier_list != nullptr) l().release(barrier_list);
  copy_send_refs_with_list(host, number, native_copies, std::move(got));
  copy_send_refs(host, number, heap_copies);
  return true;
}
#endif

}  // namespace

const SendCalls& send_calls() noexcept { return g_calls; }

void set_send_calls(const SendCalls& calls) noexcept {
  const SendCalls real = real_send_calls();
  g_calls = calls;
  auto fill = [](auto& entry, auto real_entry) {
    if (entry == nullptr) entry = real_entry;
  };
  fill(g_calls.pieces_take, real.pieces_take);
  fill(g_calls.pieces_sent, real.pieces_sent);
  fill(g_calls.owned_sends_waiting, real.owned_sends_waiting);
  fill(g_calls.owned_sends, real.owned_sends);
  fill(g_calls.copy_readback, real.copy_readback);
  fill(g_calls.copy_uploaded, real.copy_uploaded);
  fill(g_calls.copy_buffer, real.copy_buffer);
  fill(g_calls.heap_queued, real.heap_queued);
  fill(g_calls.heap_take, real.heap_take);
  fill(g_calls.sparse_send, real.sparse_send);
  fill(g_calls.copies_behind_tiles, real.copies_behind_tiles);
  fill(g_calls.graphics_send, real.graphics_send);
  fill(g_calls.opt_copy_batch, real.opt_copy_batch);
  fill(g_calls.opt_early_copy_signal, real.opt_early_copy_signal);
  fill(g_calls.retire_kept, real.retire_kept);
  fill(g_calls.retire_copy, real.retire_copy);
  fill(g_calls.retire_ref, real.retire_ref);
  fill(g_calls.retire_pieces, real.retire_pieces);
  fill(g_calls.release_ups, real.release_ups);
  fill(g_calls.release_sent, real.release_sent);
  fill(g_calls.uav_barrier, real.uav_barrier);
  fill(g_calls.copy_region, real.copy_region);
  if (calls.copy_regions_async == nullptr && calls.copy_region == nullptr) {
    g_calls.copy_regions_async = real.copy_regions_async;
  }
  fill(g_calls.copy_barrier, real.copy_barrier);
  if (calls.copy_barrier == nullptr) {
    fill(g_calls.copy_barrier_fence, real.copy_barrier_fence);
    fill(g_calls.signal_copy_barrier, real.signal_copy_barrier);
    fill(g_calls.wait_copy_barrier, real.wait_copy_barrier);
  }
  fill(g_calls.execute, real.execute);
  fill(g_calls.signal, real.signal);
  fill(g_calls.wait, real.wait);
  fill(g_calls.completed, real.completed);
  fill(g_calls.behind, real.behind);
  fill(g_calls.now, real.now);
  fill(g_calls.fail, real.fail);
  fill(g_calls.heap_take_most, real.heap_take_most);
  fill(g_calls.started, real.started);
  fill(g_calls.release_at, real.release_at);
}

void small_and_heap_send(Host& host, u64 number) {
  LARP_ZONE("small and heap send");
  std::vector<pieces::CopyUp> pieces = c().pieces_take();
  std::vector<shadow::OwnedSend> owned_all;
  if (c().owned_sends_waiting()) owned_all = c().owned_sends(number);
  std::vector<shadow::OwnedSend> owned;
  std::vector<shadow::OwnedSend> up;
  for (shadow::OwnedSend& send : owned_all) (c().copy_readback(send.copy) ? owned : up).push_back(std::move(send));
  std::optional<std::pair<std::vector<heapfeed::Queued>, heapfeed::Kept>> heap;
  if (c().heap_queued()) heap = c().heap_take(number);
  const usize total = pieces.size() + up.size() + (heap ? heap->first.size() : 0);
  if (total > 0) {
    if (!pieces.empty()) {
      c().sparse_send();
      c().copies_behind_tiles(host);
    }
    thread_local std::vector<CopyRef> copies;
    copies.clear();
    if (copies.capacity() < total) copies.reserve(total);
    for (const pieces::CopyUp& p : pieces) {
      copies.push_back(
          CopyRef{static_cast<CopyClass>(p.copy_class), res(p.to), res(p.from), p.offset, p.at, p.len});
    }
    for (const shadow::OwnedSend& send : up) {
      copies.push_back(CopyRef{c().copy_uploaded(send.copy) ? CopyClass::Object : CopyClass::Taken,
                               c().copy_buffer(send.copy), send.upload.get(), send.offset, 0, send.len});
    }
    if (heap) {
      for (const heapfeed::Queued& q : heap->first) {
        copies.push_back(CopyRef{CopyClass::Heap, heap->second.get(), q.buffer.get(), q.offset, q.at, q.len});
      }
    }
    // Keep the fed heap in its own scatter dispatch; on compute copy queues, combine
    // disjoint native copies + scatter into one command list when possible.
    if (scatter::enabled() && heap && heap->first.size() >= scatter::min_copies() && total > heap->first.size()) {
      const auto span = std::span<const CopyRef>(copies);
      const auto native_span = span.first(total - heap->first.size());
      const auto heap_span = span.last(heap->first.size());
#ifdef _WIN32
      if (!record_copy_and_scatter(host, number, native_span, heap_span)) {
        copy_send_refs(host, number, native_span);
        copy_send_refs(host, number, heap_span);
      }
#else
      copy_send_refs(host, number, native_span);
      copy_send_refs(host, number, heap_span);
#endif
    } else {
      copy_send_refs(host, number, copies);
    }
    // All copy-queue lists of the batch are out. Let the fence progress
    // during retirement and readback_up. The consumer waits stay in place.
    if (c().opt_early_copy_signal()) signal_copies(host);
    copies.clear();
    if (!pieces.empty()) c().pieces_sent(pieces);
    usize retired_bytes = 0;
    for (const pieces::CopyUp& p : pieces) retired_bytes = add(retired_bytes, p.len);
    std::vector<SendKept> retired_up;
    std::vector<SendRef> retired_shadows;
    retired_shadows.reserve(up.size());
    for (shadow::OwnedSend& each : up) {
      shadow::OwnedSend send = std::move(each);
      if (send.own_buffer()) {
        retired_bytes = add(retired_bytes, send.len);
        retired_up.push_back(std::move(send.upload));
      }
      retired_shadows.push_back(std::move(send.copy));
    }
    if (heap) {
      auto taken = std::move(*heap);
      heap.reset();
      for (heapfeed::Queued& each : taken.first) {
        heapfeed::Queued q = std::move(each);
        if (!q.arena) {
          retired_bytes = add(retired_bytes, q.len);
          retired_up.push_back(std::move(q.buffer));
        }
      }
    }
    if (!pieces.empty() || !retired_up.empty() || !retired_shadows.empty()) {
      c().release_sent(retired_bytes, std::move(pieces), std::move(retired_up), std::move(retired_shadows));
    }
  }
  if (owned.empty()) return;
  std::optional<Small> sent = readback_up(host, owned);
  if (!sent) return;
  std::vector<SendRef> held;
  held.reserve(owned.size());
  std::vector<SendKept> retired_up;
  usize retired_bytes = 0;
  for (shadow::OwnedSend& each : owned) {
    shadow::OwnedSend send = std::move(each);
    if (send.own_buffer()) {
      retired_bytes = add(retired_bytes, send.len);
      retired_up.push_back(std::move(send.upload));
    }
    held.push_back(std::move(send.copy));
  }
  if (!retired_up.empty()) c().release_ups(retired_bytes, std::move(retired_up));
  keep_small(number, std::move(*sent), std::move(held));
}

void small_send(Host& host, u64 number) {
  LARP_ZONE("small send");
  std::vector<shadow::OwnedSend> all;
  if (c().owned_sends_waiting()) all = c().owned_sends(number);
  if (all.empty()) return;
  std::vector<shadow::OwnedSend> owned;
  std::vector<shadow::OwnedSend> up;
  for (shadow::OwnedSend& send : all) (c().copy_readback(send.copy) ? owned : up).push_back(std::move(send));
  if (!up.empty()) {
    std::vector<CopyUp> copies;
    copies.reserve(up.size());
    for (const shadow::OwnedSend& send : up) {
      copies.push_back(CopyUp{c().copy_uploaded(send.copy) ? CopyClass::Object : CopyClass::Taken,
                              c().copy_buffer(send.copy), send.upload.get(), send.offset, 0, send.len});
    }
    copy_send(host, number, copies);
    // Until this submission has finished (it is counted started), whose queue runs behind the copies: the copies
    // they go into, and the upload buffers of their own (an arena's piece is kept by its arena until then).
    // The Rust's copies hold references to the arena's buffers until after the loop: so do these.
    std::vector<SendKept> arena_ups;
    for (shadow::OwnedSend& each : up) {
      shadow::OwnedSend send = std::move(each);
      if (send.own_buffer()) {
        c().retire_kept(std::move(send.upload));
      } else {
        arena_ups.push_back(std::move(send.upload));
      }
      c().retire_copy(std::move(send.copy));
    }
    for (SendKept& kept : arena_ups) {
      SendKept gone = std::move(kept);
    }
  }
  if (owned.empty()) return;
  std::optional<Small> sent = readback_up(host, owned);
  if (!sent) return;
  std::vector<SendRef> held;
  for (shadow::OwnedSend& each : owned) {
    shadow::OwnedSend send = std::move(each);
    // Until this submission has finished (it is counted started); an arena's piece is kept by its arena until then.
    if (send.own_buffer()) c().retire_kept(std::move(send.upload));
    held.push_back(std::move(send.copy));
  }
  keep_small(number, std::move(*sent), std::move(held));
}

std::optional<Small> copy_list(Host& host) {
  const u64 done = finished();
  std::vector<std::unique_ptr<list::HeldLease>> dropped_leases;
  ListRef kept;
  std::shared_ptr<ScatterScratch> scratch;
  {
    ListPools& p = list_pools();
    std::lock_guard lock(p.copy_mu);
    // Those whose submission has finished give their allocators back (let go outside the lock so that an
    // allocator's Reset does not hold it).
    for (CopyList& e : p.copy_lists) {
      if (e.number <= done && e.lease) dropped_leases.push_back(std::move(e.lease));
    }
    for (usize i = 0; i < p.copy_lists.size(); ++i) {
      if (p.copy_lists[i].number > done) continue;
      CopyList taken = std::move(p.copy_lists[i]);
      if (i + 1 != p.copy_lists.size()) p.copy_lists[i] = std::move(p.copy_lists.back());
      p.copy_lists.pop_back();
      scratch = std::move(taken.scatter);
      kept = std::move(taken.list);
      break;
    }
  }
  for (auto& lease : dropped_leases) lease.reset();
  dropped_leases.clear();
  if (!kept) {
    kept = closed_list(host, allocators::kCopy);
    if (!kept) return std::nullopt;
  }
  auto lease = l().open(allocators::kCopy, kept.get());
  if (!lease) {
    l().log(Level::Warn, std::format("copy queue: no list error={}", error_text(lease.error())));
    return std::nullopt;
  }
  Small out;
  out.scatter = std::move(scratch);
  out.list = std::move(kept);
  out.lease = std::move(*lease);
  return out;
}

void copy_send(Host& host, u64 number, std::span<const CopyUp> copies) {
  if (copies.empty()) return;
  copy_send_refs(host, number, copies);
}

static void copy_batch(Host& host, u64 number, std::span<const CopyRef> copies, std::span<const CopyRef> tail,
                       std::optional<Small> first_list = std::nullopt);

namespace {
#ifdef _WIN32
void copy_send_refs_with_list(Host& host, u64 number, std::span<const CopyRef> copies, std::optional<Small> first_list) {
  if (copies.empty()) return;
  const usize min_count = scatter::min_copies();
  if (scatter::enabled() && copies.size() > min_count && copies.size() <= 65535 &&
      copies.front().class_ == CopyClass::Heap) {
    std::vector<CopyRef> gpu, native;
    if (scatter::split(copies, gpu, native) && std::ranges::all_of(copies, [&](const CopyRef& x) {
          return x.class_ == CopyClass::Heap && x.to == copies.front().to && x.from != x.to;
        })) {
      if (scatter::independent_tail<CopyRef>(native)) {
        copy_batch(host, number, gpu, native, std::move(first_list));
      } else {
        copy_batch(host, number, gpu, {}, std::move(first_list));
        copy_batch(host, number, native, {});
      }
      return;
    }
  }
  copy_batch(host, number, copies, {}, std::move(first_list));
}
#endif
}  // namespace

void copy_send_refs(Host& host, u64 number, std::span<const CopyRef> copies) {
  if (copies.empty()) return;
  const usize min_count = scatter::min_copies();
  if (scatter::enabled() && copies.size() > min_count && copies.size() <= 65535 &&
      copies.front().class_ == CopyClass::Heap) {
    std::vector<CopyRef> gpu, native;
    if (scatter::split(copies, gpu, native) && std::ranges::all_of(copies, [&](const CopyRef& x) {
          return x.class_ == CopyClass::Heap && x.to == copies.front().to && x.from != x.to;
        })) {
      if (scatter::independent_tail<CopyRef>(native)) {
        copy_batch(host, number, gpu, native);
      } else {
        copy_batch(host, number, gpu, {});
        copy_batch(host, number, native, {});
      }
      return;
    }
  }
  copy_batch(host, number, copies, {});
}

static void copy_batch(Host& host, u64 number, std::span<const CopyRef> copies, std::span<const CopyRef> tail,
                       std::optional<Small> first_list) {
  LARP_ZONE("copy batch");
  const bool opt = c().opt_copy_batch();
  auto info = [copies](usize i) {
    const CopyRef& x = copies[i];
    return copy_stream::Info{reinterpret_cast<usize>(x.to), reinterpret_cast<usize>(x.from), x.at, x.offset, x.len,
                             static_cast<usize>(x.class_)};
  };
  auto prepare = [&] {
    return copy_stream::prepare(copies.size(), info, [copies] {
      return copy_runs_core(copies.size(), [copies](usize i) {
        return std::tuple{reinterpret_cast<usize>(copies[i].to), copies[i].at, copies[i].len};
      });
    });
  };
  copy_stream::Runs runs;
  auto emit_run = [&](ID3D12GraphicsCommandList* list, usize k, Local& local) {
    emit_copy_run(list, runs, k, copies, info, opt, local);
  };
  ListPools& p = list_pools();
  auto counted = [&p](const Local& local) {
    for (usize idx = 0; idx < local.size(); ++idx) {
      if (local[idx] != 0) p.copy_counts[idx].fetch_add(local[idx], RX);
    }
    p.copy_counts[kCopyListCount].fetch_add(1, RX);
    p.copies_unsignalled.store(true, RX);
  };
#ifdef _WIN32
  const usize min_count = scatter::min_copies();
  if (scatter::enabled() && copies.size() >= min_count && copies.front().class_ == CopyClass::Heap) {
    if (!first_list) first_list = copy_list(host);
    Local local{};
    std::vector<CopyRef> flat;
    const bool trimmed = std::ranges::all_of(copies, [](const CopyRef& x) { return x.class_ == CopyClass::Heap; }) &&
                         !copy_stream::detail::linear(copies.size(), info) && scatter::partition_uploads(copies, flat);
    if (trimmed) runs.direct = flat.size();
    else runs = prepare();
    const auto batch = trimmed ? std::span<const CopyRef>(flat) : copies;
    if (first_list && scatter_heap(host.device, *first_list, batch, runs, local[0], local[1])) {
      const auto scattered = local[0];
      if (!tail.empty()) {
        scatter_tail(*first_list, tail);
        local[0] += tail.size();
        for (const auto& x : tail) local[1] += x.len;
      }
      auto sent = submitzones::host([&] { return close_and_execute(host.copy_queue, first_list->list.get()); });
      if (!sent) {
        c().fail(std::format("scatter submission failed ({})", error_text(sent.error())));
        return;
      }
      list_pools().scatter_records.fetch_add(scattered, RX);
      list_pools().scatter_lists.fetch_add(1, RX);
      keep_copy(number, std::move(*first_list));
      counted(local);
      return;
    }
  }
#endif
  // On a failed dispatch setup, use the original ordered plan for all
  // writes. The independent tail cannot alias any surviving GPU interval.
  if (!tail.empty()) copy_batch(host, number, tail, {});
  runs = prepare();
  const usize count = runs.len();
  if (count == 0) return;
  if (opt && count > 1) {
    std::optional<Small> got = first_list ? std::move(first_list) : copy_list(host);
    first_list.reset();
    if (!got) {
      c().fail("no list for the copy queue");
      return;
    }
    std::unique_ptr<list::HeldLease> lease = std::move(got->lease);
    auto scratch = std::move(got->scatter);
    ListRef list = std::move(got->list);
    got.reset();
    if (auto list7 = l().cast7(list.get())) {
      Local local{};
      // The list is open on this thread's copy allocator; the buffers stay live until `number` finishes; the global
      // COPY_DEST -> COPY_DEST barrier orders overlapping runs on the copy queue.
      auto sent = submitzones::host([&]() -> std::expected<void, WinError> {
        for (usize r = 0; r < count; ++r) {
          if (r > 0) c().copy_barrier(*list7);
          emit_run(list.get(), r, local);
        }
        return close_and_execute(host.copy_queue, list.get());
      });
      l().release(*list7);
      if (!sent) {
        c().fail(std::format("copies could not be sent on the copy queue ({})", error_text(sent.error())));
        return;
      }
      Small kept;
      kept.scatter = std::move(scratch);
      kept.list = std::move(list);
      kept.lease = std::move(lease);
      keep_copy(number, std::move(kept));
      counted(local);
      return;
    }
    // The open list goes to the first run.
    first_list.emplace();
    first_list->scatter = std::move(scratch);
    first_list->list = std::move(list);
    first_list->lease = std::move(lease);
  }
  for (usize r = 0; r < count; ++r) {
    std::optional<Small> got;
    if (first_list) {
      got = std::move(first_list);
      first_list.reset();
    } else {
      got = copy_list(host);
    }
    if (!got) {
      c().fail("no list for the copy queue");
      return;
    }
    std::unique_ptr<list::HeldLease> lease = std::move(got->lease);
    auto scratch = std::move(got->scatter);
    ListRef list = std::move(got->list);
    got.reset();
    Local local{};
    auto sent = submitzones::host([&]() -> std::expected<void, WinError> {
      emit_run(list.get(), r, local);
      return close_and_execute(host.copy_queue, list.get());
    });
    if (!sent) {
      c().fail(std::format("copies could not be sent on the copy queue ({})", error_text(sent.error())));
      return;
    }
    Small kept;
    kept.scatter = std::move(scratch);
    kept.list = std::move(list);
    kept.lease = std::move(lease);
    keep_copy(number, std::move(kept));
    counted(local);
  }
}

void signal_copies(Host& host) {
  LARP_ZONE("signal copy fence");
  ListPools& p = list_pools();
  if (!p.copies_unsignalled.exchange(false, RX)) return;
  const u64 value = host.copy_sent.load(std::memory_order_acquire) + 1;
  if (auto signalled = c().signal(host.copy_queue, host.copy_fence, value); !signalled) {
    c().fail(std::format("the copy queue's fence could not be signalled ({})", error_text(signalled.error())));
    return;
  }
  host.copy_sent.store(value, std::memory_order_release);
  p.copy_counts[kCopySignalCount].fetch_add(1, RX);
}

void behind_copies(Host& host, usize queue) {
  LARP_ZONE("behind copies");
  signal_copies(host);
  const u64 value = host.copy_sent.load(std::memory_order_acquire);
  std::lock_guard lock(host.copy_waited.lock);
  std::array<u64, 2>& waited = host.copy_waited.value;
  if (value <= waited[queue]) return;
  waited[queue] = value;
  ListPools& p = list_pools();
  p.copy_waits[0].fetch_add(1, RX);
  if (c().completed(host.copy_fence) >= value) return;
  // Our queue and the copy queue's fence, at a value whose signal is on the copy queue.
  if (auto waits = c().wait(submission_queue(host, queue), host.copy_fence, value); !waits) {
    c().fail(std::format("a host queue could not be told to wait for the copy queue ({})", error_text(waits.error())));
    return;
  }
  p.copy_waits[1].fetch_add(1, RX);
  c().behind(queue, cardzones::kWaitCopy);
  if (queue == queues::kGraphics) {
    if (CardClock* clock = current_card_clock()) {
      const std::lock_guard guard(clock->lock);
      if (clock->state.gaps.watching) {
        if (!clock->copy) {
          l().add_ref(host.copy_fence);
          clock->copy = static_cast<ID3D12Fence*>(host.copy_fence);
        }
        // No observer wake for a feeder wait alone. Wake with the next
        // graphics send, when a pending wait can first hold up a list.
        card_clock_wait(clock->state, queue, value, true);
      }
    }
  }
}

usize feed_copies(Host& host, usize most) {
  LARP_ZONE("copy feeder");
  if (!c().heap_queued()) return 0;
  // A submission being prepared holds it, and sends them itself (small_and_heap_send).
  std::unique_lock lock(host.submitted.lock, std::try_to_lock);
  if (!lock.owns_lock()) return 0;
  // STARTED advances only under this lock (submit, execute_own): the next submission to start takes this number,
  // and its queue runs behind these copies, by its own behind_copies (submit, on either queue) or by the graphics
  // queue's wait below (execute_own, which has none). So its finish, which reuses the arenas and copy lists and
  // lets the buffers of their own go, comes after they ran.
  const u64 number = c().started() + 1;
  std::optional<std::pair<std::vector<heapfeed::Queued>, heapfeed::Kept>> heap = c().heap_take_most(number, most);
  if (!heap) return 0;
  auto& [queued, buffer] = *heap;
  std::vector<CopyRef> copies;
  copies.reserve(queued.size());
  for (const heapfeed::Queued& q : queued) {
    copies.push_back(CopyRef{CopyClass::Heap, buffer.get(), q.buffer.get(), q.offset, q.at, q.len});
  }
  copy_send_refs(host, number, copies);
  if (c().opt_early_copy_signal()) signal_copies(host);
  usize retired_bytes = 0;
  std::vector<SendKept> retired_up;
  for (heapfeed::Queued& each : queued) {
    heapfeed::Queued q = std::move(each);
    if (!q.arena) {
      retired_bytes = add(retired_bytes, q.len);
      retired_up.push_back(std::move(q.buffer));
    }
  }
  if (!retired_up.empty()) c().release_at(number, retired_bytes, std::move(retired_up));
  // Signalled at once, so the copy queue runs them while the title records; whatever goes to the graphics queue
  // under this lock from here on goes behind them.
  behind_copies(host, queues::kGraphics);
  return copies.size();
}

void pieces_send(Host& host, u64 number) {
  LARP_ZONE("pieces send");
  std::vector<pieces::CopyUp> copies = c().pieces_take();
  if (copies.empty()) return;
  c().sparse_send();
  c().copies_behind_tiles(host);
  std::vector<CopyUp> refs;
  refs.reserve(copies.size());
  for (const pieces::CopyUp& p : copies) {
    refs.push_back(
        CopyUp{static_cast<CopyClass>(p.copy_class), res(p.to), res(p.from), p.offset, p.at, p.len});
  }
  copy_send(host, number, refs);
  c().pieces_sent(copies);
  // Until this submission has finished (it is counted started), whose queue runs behind the copies: the upload
  // memory, and the buffer written (a piece's own buffer is let go when its piece's release has settled, which can
  // be before the copy has run).
  if (c().opt_copy_batch()) {
    c().retire_pieces(std::move(copies));
  } else {
    for (pieces::CopyUp& each : copies) {
      pieces::CopyUp x = std::move(each);
      c().retire_ref(std::move(x.from));
      c().retire_ref(std::move(x.to));
    }
  }
}

void card_sent(Host& host, usize queue) {
  CardClock* const clock = card_clock(host);
  if (clock == nullptr) return;
  const auto zone = submitzones::within(submitzones::Kind::Host);
  bool wake_waits = false;
  std::optional<WinError> failed;
  {
    std::lock_guard lock(clock->lock);
    const u64 value = clock->state.sent[queue] + 1;
    // Our queue and the clock's fence. Commit the send only if it is signalled, so the watcher never waits for a
    // value its fence will not reach.
    if (auto signalled = c().signal(submission_queue(host, queue), clock->fences[queue], value); !signalled) {
      failed = signalled.error();
    } else {
      (void)card_clock_sent(clock->state, queue, c().now());
      wake_waits = queue == queues::kGraphics && !clock->state.waits[queue].empty();
    }
  }
  if (failed) {
    l().log(Level::Warn, std::format("the card's clock fence could not be signalled on the {} queue ({})",
                                     queues::name(queue), error_text(*failed)));
    return;
  }
  clock->sent[queue].notify_one();
  if (wake_waits) clock->waits[queue].notify_one();
}

void fill_sends_hooks() {
  RelayCalls r = relay_calls();
  r.card_sent = [](Host& h, usize queue) { card_sent(h, queue); };
  r.behind_copies = [](Host& h, usize queue) { behind_copies(h, queue); };
  set_relay_calls(r);
}

}  // namespace larp::gpu::host
