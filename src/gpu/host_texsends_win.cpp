// The real TexSendCalls (gpu-host-15b2; host_texsends.h): texevents', mips', descriptor's and slotfree's calls, a
// registry texture's and a texture object's host copy's, barriers' bracket and record, the D3D12 list commands,
// retire, and gpu-host-16a's make_card_work.
#include "larp/gpu/host_texsends.h"

#include <windows.h>
#include <d3d12.h>

#include <array>
#include <atomic>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "larp/core/log.h"
#include "larp/gpu/cardmem.h"
#include "larp/gpu/descriptor.h"
#include "larp/gpu/host_device.h"
#include "larp/gpu/host_relay.h"
#include "larp/gpu/host_retire.h"
#include "larp/gpu/perf_flags.h"
#include "larp/gpu/slotfree.h"
#include "larp/gpu/texevents_slots.h"

namespace larp::gpu::host {

namespace {

static_assert(sizeof(Footprint) == sizeof(D3D12_PLACED_SUBRESOURCE_FOOTPRINT));

D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint_of(const Footprint& f) noexcept {
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT d{};
  d.Offset = f.offset;
  d.Footprint.Format = static_cast<DXGI_FORMAT>(f.format);
  d.Footprint.Width = f.width;
  d.Footprint.Height = f.height;
  d.Footprint.Depth = f.depth;
  d.Footprint.RowPitch = f.row_pitch;
  return d;
}

bool async_texture_copy_supported(ID3D12GraphicsCommandList* list) {
#ifdef __ID3D12GraphicsCommandList12_INTERFACE_DEFINED__
  if (list == nullptr || !perf_flags::opt_async_tex_copy_batch()) return false;
  static std::atomic<u8> cached_state{0};
  const u8 state = cached_state.load(std::memory_order_acquire);
  if (state != 0) return state == 2;
  const u32 impl = cached_agility_caps().async_commands_impl;
  bool has_list12 = false;
  if (impl == 2) {
    ID3D12GraphicsCommandList12* list12 = nullptr;
    const HRESULT qi_hr = list->QueryInterface(__uuidof(ID3D12GraphicsCommandList12), reinterpret_cast<void**>(&list12));
    has_list12 = SUCCEEDED(qi_hr) && list12 != nullptr;
    if (list12 != nullptr) list12->Release();
  }
  const bool supported = impl == 2 && has_list12;
  u8 expected = 0;
  if (cached_state.compare_exchange_strong(expected, supported ? u8{2} : u8{1}, std::memory_order_acq_rel)) {
    log_text(Level::Info, "larp_gpu::host",
             std::format("async texture copy batch (ID3D12GraphicsCommandList12::CopyTextureRegions): enabled={} "
                         "impl={} list12={}",
                         supported, impl, has_list12));
  }
  return cached_state.load(std::memory_order_acquire) == 2;
#else
  (void)list;
  return false;
#endif
}

std::string format_copy_formats(std::span<const TextureBufferCopy> copies) {
  std::string out;
  const usize limit = copies.size() < 8 ? copies.size() : 8;
  for (usize i = 0; i < limit; ++i) {
    if (i > 0) out += ',';
    out += std::format("{}", copies[i].src_footprint.format);
  }
  if (copies.size() > limit) out += ",...";
  return out;
}

void log_async_copy_diag(std::span<const TextureBufferCopy> copies, std::string_view fallback_reason) {
  if (!perf_flags::ui_tex_diag()) return;
  static std::atomic<u32> diag_count{0};
  const u32 n = diag_count.fetch_add(1, std::memory_order_relaxed);
  if (n >= 32) return;
  if (fallback_reason.empty()) {
    log_text(Level::Info, "larp_gpu::host",
             std::format("async texture copy diag #{}: CopyTextureRegions count={} formats=[{}]", n + 1,
                         copies.size(), format_copy_formats(copies)));
  } else {
    log_text(Level::Info, "larp_gpu::host",
             std::format("async texture copy diag #{}: fallback count={} formats=[{}] reason={}", n + 1,
                         copies.size(), format_copy_formats(copies), fallback_reason));
  }
}

bool real_copy_textures_async(ID3D12GraphicsCommandList* list, std::span<const TextureBufferCopy> copies) {
#ifdef __ID3D12GraphicsCommandList12_INTERFACE_DEFINED__
  if (list == nullptr || copies.size() <= 1 || copies.size() > 0xffff'ffffu ||
      !async_texture_copy_supported(list)) {
    return false;
  }
  if (const std::string_view reason = detail::async_texture_copy_reject_reason(copies, cardmem::share_pool());
      !reason.empty()) {
    log_async_copy_diag(copies, reason);
    return false;
  }
  ID3D12GraphicsCommandList12* list12 = nullptr;
  const HRESULT qi = list->QueryInterface(__uuidof(ID3D12GraphicsCommandList12), reinterpret_cast<void**>(&list12));
  if (FAILED(qi) || list12 == nullptr) {
    log_async_copy_diag(copies, "qi_list12_failed");
    return false;
  }
  thread_local std::vector<D3D12_BOX> boxes;
  thread_local std::vector<D3D12_TEXTURE_COPY_REGION> regions;
  thread_local std::vector<D3D12_TEXTURE_COPY_DESC> descs;
  boxes.clear();
  regions.clear();
  descs.clear();
  // Reserve all three vectors up front so element addresses remain stable during population.
  boxes.reserve(copies.size());
  regions.reserve(copies.size());
  descs.reserve(copies.size());
  for (usize i = 0; i < copies.size(); ++i) {
    const TextureBufferCopy& copy = copies[i];
    boxes.push_back(D3D12_BOX{0, 0, 0, copy.src_footprint.width, copy.src_footprint.height, copy.src_footprint.depth});
    regions.push_back(D3D12_TEXTURE_COPY_REGION{0, 0, 0, &boxes[i]});
    D3D12_TEXTURE_COPY_DESC desc{};
    desc.Type = D3D12_TEXTURE_COPY_DESC_TYPE_BUFFER_TO_TEXTURE;
    desc.NumRegions = 1;
    desc.pCopyRegions = &regions[i];
    desc.BufferTextureCopy.pBuffer = copy.src_buffer;
    desc.BufferTextureCopy.pTexture = copy.dst_texture;
    desc.BufferTextureCopy.SubresourceIndex = copy.dst_subresource;
    desc.BufferTextureCopy.PlacedFootprint = footprint_of(copy.src_footprint);
    descs.push_back(desc);
  }
  list12->CopyTextureRegions(static_cast<UINT>(descs.size()), descs.data());
  static std::atomic<bool> logged_once{false};
  if (!logged_once.exchange(true, std::memory_order_relaxed)) {
    log_text(Level::Info, "larp_gpu::host",
             std::format("async texture copy batch: first CopyTextureRegions executed (count={})", descs.size()));
  }
  log_async_copy_diag(copies, {});
  list12->Release();
  return true;
#else
  (void)list;
  (void)copies;
  return false;
#endif
}

}  // namespace

namespace detail {

std::string_view async_texture_copy_reject_reason(std::span<const TextureBufferCopy> copies,
                                                  bool share_pool_active) noexcept {
  if (share_pool_active) {
    return "poolheap_alias_active";
  }
  for (usize i = 0; i < copies.size(); ++i) {
    const TextureBufferCopy& copy = copies[i];
    if (copy.dst_texture == nullptr || copy.src_buffer == nullptr) {
      return "null_resource";
    }
    if (copy.src_footprint.width == 0 || copy.src_footprint.height == 0 || copy.src_footprint.depth == 0) {
      return "zero_extent";
    }
    if (copy.src_footprint.format == static_cast<u32>(DXGI_FORMAT_A8_UNORM)) {
      return "a8_unorm_format";
    }
    for (usize j = 0; j < i; ++j) {
      if (copies[j].dst_texture == copy.dst_texture) {
        return "shared_dst_texture";
      }
      if (copies[j].src_buffer == copy.src_buffer) {
        return "shared_src_buffer";
      }
    }
  }
  return {};
}

}  // namespace detail

TexSendCalls real_texsend_calls() noexcept {
  TexSendCalls c;
  c.tex_take = [] { return texevents::take(); };
  c.tex_due = [] { return texevents::due(); };
  c.tex_tried = [](u64 handle) { texevents::tried(handle); };
  c.flips_took = [](u64 us) { texevents::flips_took(us); };
  c.lingered = [](u64 finished) { return texevents::lingered(finished); };
  c.linger = [](u64 handle, HostedRef hosted, u64 number) { texevents::linger(handle, std::move(hosted), number); };
  c.tex_nulled = [] { texevents::nulled(); };
  c.shader_read = []() -> u32 { return texevents::shader_read(); };
  c.take_objects = [] { return texevents::take_objects(); };
  c.handle_sent = [](u64 handle, const HostedRef& hosted) { texevents::handle_sent(handle, hosted); };
  c.slots_showing = [](u64 handle) { return texevents::slots_showing(handle); };
  c.slots_showing_batch = [](std::span<const u64> handles) { return texevents::slots_showing_batch(handles); };
  c.hosted_texture = [](const HostedRef& h) { return h->texture(texevents::Maker::Drain); };
  c.hosted_made = [](const HostedRef& h) { return h->made(); };
  c.hosted_ready = [](const HostedRef& h) { return h->ready(); };
  c.hosted_rest = [](const HostedRef& h) { return h->rest(); };
  c.hosted_drained = [](const HostedRef& h) { h->drained(); };
  c.hosted_set_sent = [](const HostedRef& h, u64 number) { h->set_sent(number); };
  c.upload_copies = [](const texevents::Upload& upload) { return upload.copies(); };
  c.mips_submission = [] { mips::submission(); };
  c.mips_take = [] { return mips::take(); };
  c.mips_sent = [](u64 handle) { mips::sent(handle); };
  c.mips_remade = [](u64 n) { mips::remade(n); };
  c.mirror_now = [](u64 handle) { descriptor::mirror_now(handle); };
  c.unmake_shown = [](u64 handle, ID3D12Resource* texture) { return descriptor::unmake_shown(handle, texture); };
  c.remake = [](u64 slot) { descriptor::remake(slot, descriptor::host::By::Drain); };
  c.slot_nulled = [](u64 handle) {
    (void)slotfree::nulled(
        handle, false, [] { return std::string("a released texture of the registry"); },
        [] { return std::string("by the end of a linger"); });
  };
  c.host_texture = [](const resource::HostTexture& host) { return host.texture; };
  c.bracket = [](const resource::HostTexture& host) { return barriers::bracket_copy_dest(host); };
  c.record_textures = [](ID3D12GraphicsCommandList* list, std::span<const barriers::Texture> b) {
    barriers::record_textures(list, b);
  };
  c.transitions = [](ID3D12GraphicsCommandList* list, std::span<const Transition> barriers) {
    // A single mip copy can transition both its source and destination.
    if (barriers.size() <= 2) {
      std::array<D3D12_RESOURCE_BARRIER, 2> local;
      for (usize i = 0; i < barriers.size(); ++i) local[i] = transition(barriers[i]);
      list->ResourceBarrier(static_cast<UINT>(barriers.size()), local.data());
      return;
    }
    std::vector<D3D12_RESOURCE_BARRIER> b;
    b.reserve(barriers.size());
    for (const Transition& t : barriers) b.push_back(transition(t));
    list->ResourceBarrier(static_cast<UINT>(b.size()), b.data());
  };
  c.copy_from_buffer = [](ID3D12GraphicsCommandList* list, ID3D12Resource* texture, u32 sub, ID3D12Resource* buffer,
                          const Footprint& footprint) {
    D3D12_TEXTURE_COPY_LOCATION to{};
    to.pResource = texture;
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.SubresourceIndex = sub;
    D3D12_TEXTURE_COPY_LOCATION from{};
    from.pResource = buffer;
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint = footprint_of(footprint);
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
  };
  c.copy_textures_async = &real_copy_textures_async;
  c.copy_textures_async_enabled = &async_texture_copy_supported;
  c.copy_barrier = [](ID3D12GraphicsCommandList* list) { barriers::record_copy_barrier(list); };
  c.copy_texture = [](ID3D12GraphicsCommandList* list, ID3D12Resource* to_texture, u32 to_sub,
                      ID3D12Resource* from_texture, u32 from_sub) {
    D3D12_TEXTURE_COPY_LOCATION to{};
    to.pResource = to_texture;
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.SubresourceIndex = to_sub;
    D3D12_TEXTURE_COPY_LOCATION from{};
    from.pResource = from_texture;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    from.SubresourceIndex = from_sub;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
  };
  c.retire_buffer = [](texevents::ResourceRef buffer) { retire(std::move(buffer)); };
  c.retire_buffers = [](std::vector<texevents::ResourceRef> unique, usize bytes) {
    retire_release(bytes, std::move(unique));
  };
  c.buffer_width = [](ID3D12Resource* buffer) -> u64 { return buffer ? buffer->GetDesc().Width : 0; };
  c.retire_host = [](std::shared_ptr<resource::HostTexture> host) { retire(std::move(host)); };
  c.make_card_work = [](Host& host) { return make_card_work(host); };
  return c;
}

}  // namespace larp::gpu::host
