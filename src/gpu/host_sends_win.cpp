// The real SendCalls (gpu-host-15b1; host_sends.h): pieces', host copies' and the heap feed's sends, sparse's
// mappings, the D3D12 list and queue calls, retire and retire_release, cardzones' waits, the clock and fail.
// graphics_send and copies_behind_tiles (host-17's) do nothing until host-21 sets them.
#include "larp/gpu/host_sends.h"

#include <windows.h>
#include <d3d12.h>

#include <atomic>
#include <format>
#include <mutex>
#include <tuple>
#include <utility>
#include <vector>

#include "larp/core/log.h"
#include "larp/gpu/cardzones.h"
#include "larp/gpu/host_report.h"
#include "larp/gpu/host_retire.h"
#include "larp/gpu/perf_flags.h"
#include "larp/gpu/shadow_copy.h"
#include "larp/gpu/sparse.h"

#include "larp/gpu/host.h"

namespace larp::gpu::host {

namespace {

#ifndef __ID3D12GraphicsCommandList11_INTERFACE_DEFINED__
#define __ID3D12GraphicsCommandList11_INTERFACE_DEFINED__
MIDL_INTERFACE("823aee5b-c932-4b15-b4c4-4a28e7c34dea")
ID3D12GraphicsCommandList11 : public ID3D12GraphicsCommandList10 {
 public:
  virtual void STDMETHODCALLTYPE WaitBarrier(UINT NumBarrierGroups, const D3D12_BARRIER_GROUP* pBarrierGroups,
                                             UINT NumFences, ID3D12Fence* const* ppFences,
                                             const UINT64* pFenceValues) = 0;
  virtual void STDMETHODCALLTYPE SignalBarrier(UINT NumBarrierGroups, const D3D12_BARRIER_GROUP* pBarrierGroups,
                                               ID3D12Fence* pFence, UINT64 FenceValue) = 0;
};
#endif

#ifndef __ID3D12GraphicsCommandList12_INTERFACE_DEFINED__
#define __ID3D12GraphicsCommandList12_INTERFACE_DEFINED__
MIDL_INTERFACE("9524ea5e-c1b0-4fe5-a203-a75abc5d8e3a")
ID3D12GraphicsCommandList12 : public ID3D12GraphicsCommandList11 {
 public:
  virtual void STDMETHODCALLTYPE CopyBufferRegions(UINT NumRegions, ID3D12Resource* const* ppDestBuffers,
                                                   const UINT64* pDestOffsets, ID3D12Resource* const* ppSourceBuffers,
                                                   const UINT64* pSourceOffsets, const UINT64* pSizes) = 0;
};
#endif

constexpr D3D12_FEATURE kFeatureAsyncCommands = static_cast<D3D12_FEATURE>(63);
constexpr u32 kAsyncCommandsImplNative = 2;

bool async_copy_supported(ID3D12GraphicsCommandList* list) {
  if (list == nullptr || !perf_flags::opt_async_copy_batch()) return false;
  ID3D12Device* dev = nullptr;
  if (FAILED(list->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&dev))) || dev == nullptr) {
    return false;
  }
  static std::mutex mu;
  static ID3D12Device* cached_dev = nullptr;
  static bool cached_supported = false;
  {
    const std::lock_guard lock(mu);
    if (cached_dev == dev) {
      const bool out = cached_supported;
      dev->Release();
      return out;
    }
  }
  struct AsyncCommandsData {
    u32 impl = 0;
  } data{};
  const HRESULT feat_hr = dev->CheckFeatureSupport(kFeatureAsyncCommands, &data, sizeof data);
  ID3D12GraphicsCommandList12* list12 = nullptr;
  const HRESULT qi_hr = list->QueryInterface(__uuidof(ID3D12GraphicsCommandList12), reinterpret_cast<void**>(&list12));
  const bool has_list12 = SUCCEEDED(qi_hr) && list12 != nullptr;
  if (list12 != nullptr) list12->Release();
  const bool supported = SUCCEEDED(feat_hr) && data.impl == kAsyncCommandsImplNative && has_list12;
  {
    const std::lock_guard lock(mu);
    cached_dev = dev;
    cached_supported = supported;
  }
  dev->Release();
  log_text(Level::Info, "larp_gpu::host",
           std::format("async copy batch (ID3D12GraphicsCommandList12, D3D12_FEATURE_ASYNC_COMMANDS): enabled={} "
                       "impl={} list12={}",
                       supported, data.impl, has_list12));
  return supported;
}

bool real_copy_regions_async(ID3D12GraphicsCommandList* list, std::span<const BufferCopyRegion> regions) {
  if (list == nullptr || regions.size() <= 1 || regions.size() > 0xffff'ffffu || !async_copy_supported(list)) {
    return false;
  }
  ID3D12GraphicsCommandList12* list12 = nullptr;
  const HRESULT qi = list->QueryInterface(__uuidof(ID3D12GraphicsCommandList12), reinterpret_cast<void**>(&list12));
  if (FAILED(qi) || list12 == nullptr) return false;
  thread_local std::vector<ID3D12Resource*> dsts;
  thread_local std::vector<UINT64> dst_offsets;
  thread_local std::vector<ID3D12Resource*> srcs;
  thread_local std::vector<UINT64> src_offsets;
  thread_local std::vector<UINT64> sizes;
  dsts.clear();
  dst_offsets.clear();
  srcs.clear();
  src_offsets.clear();
  sizes.clear();
  dsts.reserve(regions.size());
  dst_offsets.reserve(regions.size());
  srcs.reserve(regions.size());
  src_offsets.reserve(regions.size());
  sizes.reserve(regions.size());
  for (const BufferCopyRegion& r : regions) {
    dsts.push_back(r.dst);
    dst_offsets.push_back(r.dst_offset);
    srcs.push_back(r.src);
    src_offsets.push_back(r.src_offset);
    sizes.push_back(r.bytes);
  }
  list12->CopyBufferRegions(static_cast<UINT>(regions.size()), dsts.data(), dst_offsets.data(), srcs.data(),
                            src_offsets.data(), sizes.data());
  list12->Release();
  return true;
}

std::expected<void, WinError> checked(HRESULT hr) {
  if (FAILED(hr)) return std::unexpected(error_from_hresult(static_cast<i32>(hr)));
  return {};
}

ID3D12Fence* real_copy_barrier_fence(ID3D12Device* device) {
#ifdef D3D12_FENCE_FLAG_ALLOW_COMMAND_LIST_BARRIERS
  if (device == nullptr || !perf_flags::opt_fence_barriers()) return nullptr;
  static std::mutex mu;
  static ID3D12Device* cached_dev = nullptr;
  static ID3D12Fence* cached_fence = nullptr;
  const std::lock_guard lock(mu);
  if (cached_dev == device) return cached_fence;
  if (cached_fence != nullptr) {
    cached_fence->Release();
    cached_fence = nullptr;
  }
  cached_dev = device;
  struct FenceBarriersData {
    UINT node_index = 0;
    D3D12_COMMAND_LIST_TYPE list_type = D3D12_COMMAND_LIST_TYPE_COPY;
    u32 tier = 0;
    u32 flags = 0;
  } fb{};
  const HRESULT feat_hr = device->CheckFeatureSupport(static_cast<D3D12_FEATURE>(59), &fb, sizeof fb);
  ID3D12Fence* created = nullptr;
  HRESULT create_hr = E_FAIL;
  if (SUCCEEDED(feat_hr) && fb.tier >= 1) {
    create_hr = device->CreateFence(0, D3D12_FENCE_FLAG_ALLOW_COMMAND_LIST_BARRIERS, IID_PPV_ARGS(&created));
    if (SUCCEEDED(create_hr)) cached_fence = created;
  }
  log_text(Level::Info, "larp_gpu::host",
           std::format("fence barriers (ID3D12GraphicsCommandList11, COPY): enabled={} tier={} hr={}",
                       cached_fence != nullptr, fb.tier, hresult_text(static_cast<i32>(create_hr))));
  return cached_fence;
#else
  (void)device;
  return nullptr;
#endif
}

bool real_signal_copy_barrier(ID3D12GraphicsCommandList* list, ID3D12Fence* scoped_fence, u64 value) {
#ifdef __ID3D12GraphicsCommandList11_INTERFACE_DEFINED__
  if (list == nullptr || scoped_fence == nullptr) return false;
  ID3D12GraphicsCommandList11* list11 = nullptr;
  if (FAILED(list->QueryInterface(__uuidof(ID3D12GraphicsCommandList11), reinterpret_cast<void**>(&list11))) ||
      list11 == nullptr) {
    return false;
  }
  D3D12_GLOBAL_BARRIER global{};
  global.SyncBefore = D3D12_BARRIER_SYNC_COPY;
  global.SyncAfter = D3D12_BARRIER_SYNC_NONE;
  global.AccessBefore = D3D12_BARRIER_ACCESS_COPY_DEST;
  global.AccessAfter = D3D12_BARRIER_ACCESS_NO_ACCESS;
  D3D12_BARRIER_GROUP group{};
  group.Type = D3D12_BARRIER_TYPE_GLOBAL;
  group.NumBarriers = 1;
  group.pGlobalBarriers = &global;
  list11->SignalBarrier(1, &group, scoped_fence, value);
  list11->Release();
  return true;
#else
  (void)list;
  (void)scoped_fence;
  (void)value;
  return false;
#endif
}

bool real_wait_copy_barrier(ID3D12GraphicsCommandList* list, ID3D12Fence* scoped_fence, u64 value) {
#ifdef __ID3D12GraphicsCommandList11_INTERFACE_DEFINED__
  if (list == nullptr || scoped_fence == nullptr) return false;
  ID3D12GraphicsCommandList11* list11 = nullptr;
  if (FAILED(list->QueryInterface(__uuidof(ID3D12GraphicsCommandList11), reinterpret_cast<void**>(&list11))) ||
      list11 == nullptr) {
    return false;
  }
  D3D12_GLOBAL_BARRIER global{};
  global.SyncBefore = D3D12_BARRIER_SYNC_NONE;
  global.SyncAfter = D3D12_BARRIER_SYNC_COPY;
  global.AccessBefore = D3D12_BARRIER_ACCESS_NO_ACCESS;
  global.AccessAfter = D3D12_BARRIER_ACCESS_COPY_DEST;
  D3D12_BARRIER_GROUP group{};
  group.Type = D3D12_BARRIER_TYPE_GLOBAL;
  group.NumBarriers = 1;
  group.pGlobalBarriers = &global;
  list11->WaitBarrier(1, &group, 1, &scoped_fence, &value);
  list11->Release();
  return true;
#else
  (void)list;
  (void)scoped_fence;
  (void)value;
  return false;
#endif
}

}  // namespace

SendCalls real_send_calls() noexcept {
  SendCalls c;
  c.pieces_take = [] { return pieces::take(); };
  c.pieces_sent = [](std::span<const pieces::CopyUp> copies) { pieces::sent(copies); };
  c.owned_sends_waiting = [] { return shadow::owned_sends_waiting(); };
  c.owned_sends = [](u64 number) { return shadow::owned_sends(number); };
  c.copy_readback = [](const SendRef& copy) { return copy->readback; };
  c.copy_uploaded = [](const SendRef& copy) { return copy->is_uploaded(); };
  c.copy_buffer = [](const SendRef& copy) { return static_cast<ID3D12Resource*>(copy->buffer.get()); };
  c.heap_queued = [] { return heapfeed::queued(); };
  c.heap_take = [](u64 number) { return heapfeed::take_for_send(number); };
  c.sparse_send = [] { sparse::send(); };
  c.copies_behind_tiles = [](Host&) {};
  c.graphics_send = [](Host&, usize, const std::function<bool(const Touch&)>&) {};
  c.opt_copy_batch = [] { return perf_flags::opt_copy_batch(); };
  c.opt_early_copy_signal = &perf_flags::opt_early_copy_signal;
  c.retire_kept = [](SendKept object) { retire(std::move(object)); };
  c.retire_copy = [](SendRef copy) { retire(std::move(copy)); };
  c.retire_ref = [](pieces::HostRef object) { retire(std::move(object)); };
  c.retire_pieces = [](std::vector<pieces::CopyUp> copies) { retire(std::move(copies)); };
  c.release_ups = [](usize bytes, std::vector<SendKept> ups) { retire_release(bytes, std::move(ups)); };
  c.release_sent = [](usize bytes, std::vector<pieces::CopyUp> p, std::vector<SendKept> ups,
                      std::vector<SendRef> copies) {
    retire_release(bytes, std::tuple{std::move(p), std::move(ups), std::move(copies)});
  };
  c.uav_barrier = [](ID3D12GraphicsCommandList* list) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    list->ResourceBarrier(1, &barrier);
  };
  c.copy_region = [](ID3D12GraphicsCommandList* list, ID3D12Resource* to, u64 at, ID3D12Resource* from, u64 offset,
                     u64 len) { list->CopyBufferRegion(to, at, from, offset, len); };
  c.copy_regions_async = &real_copy_regions_async;
  c.copy_barrier = [](ID3D12GraphicsCommandList7* list) {
    D3D12_GLOBAL_BARRIER global{};
    global.SyncBefore = D3D12_BARRIER_SYNC_COPY;
    global.SyncAfter = D3D12_BARRIER_SYNC_COPY;
    global.AccessBefore = D3D12_BARRIER_ACCESS_COPY_DEST;
    global.AccessAfter = D3D12_BARRIER_ACCESS_COPY_DEST;
    D3D12_BARRIER_GROUP group{};
    group.Type = D3D12_BARRIER_TYPE_GLOBAL;
    group.NumBarriers = 1;
    group.pGlobalBarriers = &global;
    list->Barrier(1, &group);
  };
  c.copy_barrier_fence = &real_copy_barrier_fence;
  c.signal_copy_barrier = &real_signal_copy_barrier;
  c.wait_copy_barrier = &real_wait_copy_barrier;
  c.execute = [](void* queue, ID3D12CommandList* list) {
    ID3D12CommandList* const lists[] = {list};
    const auto guard = lock_if_graphics(queue);
    static_cast<ID3D12CommandQueue*>(queue)->ExecuteCommandLists(1, lists);
  };
  c.signal = [](void* queue, void* fence, u64 value) {
    auto* const q = static_cast<ID3D12CommandQueue*>(queue);
    auto* const f = static_cast<ID3D12Fence*>(fence);
    return checked_queue_call(queue, [&] { return q->Signal(f, value); }, checked);
  };
  c.wait = [](void* queue, void* fence, u64 value) {
    auto* const q = static_cast<ID3D12CommandQueue*>(queue);
    auto* const f = static_cast<ID3D12Fence*>(fence);
    return checked_queue_call(queue, [&] { return q->Wait(f, value); }, checked);
  };
  c.completed = [](void* fence) -> u64 { return static_cast<ID3D12Fence*>(fence)->GetCompletedValue(); };
  c.behind = [](usize queue, u8 what) { cardzones::behind(queue, what); };
  c.now = [] { return now_us(); };
  c.fail = [](std::string what) { fail(std::move(what)); };
  c.heap_take_most = [](u64 number, usize most) { return heapfeed::take_for_send(number, most); };
  c.started = [] { return started(); };
  c.release_at = [](u64 number, usize bytes, std::vector<SendKept> ups) {
    std::vector<ReleaseEntry> entries;
    entries.push_back({number, bytes, Retired(std::move(ups))});
    retirement().stamp_ready_retirements(number, {}, std::move(entries));
  };
  return c;
}

}  // namespace larp::gpu::host
