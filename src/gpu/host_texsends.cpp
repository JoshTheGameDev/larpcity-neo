// host.rs's texture sends ahead of a submission (gpu-host-15b2; host.rs 8530-8900, 8925-8940). See host_texsends.h.
#include "larp/gpu/host_texsends.h"

#include <algorithm>
#include <format>
#include <mutex>
#include <set>
#include <string>
#include <utility>

#include "larp/core/containers/flat_map.h"
#include "larp/gpu/host_lists.h"
#include "larp/gpu/host_retire.h"
#include "larp/gpu/host_sends.h"
#include "larp/gpu/queues.h"
#include "larp/gpu/shadow_lookup.h"
#include "larp/gpu/submitzones.h"

namespace larp::gpu::host {

namespace {

// D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE.
constexpr u32 kCopyDest = 0x400;
constexpr u32 kCopySource = 0x800;

TexSendCalls g_calls = real_texsend_calls();
thread_local PendingPreludeLists* t_prelude_lists = nullptr;

const TexSendCalls& t() noexcept { return g_calls; }
const SendCalls& s() noexcept { return send_calls(); }
const ListsCalls& l() noexcept { return lists_calls(); }

PendingPreludeLists* current_prelude_lists() noexcept { return t_prelude_lists; }

// The submitzones::host closure's end: `list` closed and sent to `queue`.
std::expected<void, WinError> close_and_execute(void* queue, ID3D12GraphicsCommandList* list) {
  if (auto closed = l().close(list); !closed) return std::unexpected(closed.error());
  auto cl = l().cast_command_list(list);
  if (!cl) return std::unexpected(cl.error());
  s().execute(queue, *cl);
  l().release(*cl);
  return {};
}

// The list of a send, open (the Rust's `let Some((lease, list)) = self.small_list() else { fail(..) }`); none: said.
std::optional<Small> list_for(Host& host, const char* none) {
  std::optional<Small> got = small_list(host);
  if (!got) s().fail(none);
  return got;
}

// The list's end: layer closed, closed and sent on the graphics queue (or deferred into ScopedPreludeLists).
std::expected<void, WinError> send_graphics(Host& host, ID3D12GraphicsCommandList* list) {
  l().layer_close(list);
  if (PendingPreludeLists* pending = current_prelude_lists()) {
    if (auto closed = l().close(list); !closed) return std::unexpected(closed.error());
    auto cl = l().cast_command_list(list);
    if (!cl) return std::unexpected(cl.error());
    pending->raw.push_back(*cl);
    return {};
  }
  return submitzones::host([&] { return close_and_execute(host.queues[queues::kGraphics], list); });
}

// The list kept until `number` has finished, and the card's clock told when executed immediately.
void keep_sent(Host& host, u64 number, ListRef list, std::unique_ptr<list::HeldLease> lease) {
  const bool deferred = current_prelude_lists() != nullptr;
  Small sent;
  sent.list = std::move(list);
  sent.lease = std::move(lease);
  keep_small(number, std::move(sent), {});
  if (!deferred) card_sent(host, queues::kGraphics);
}

std::mutex g_ready_mu;
std::optional<bool> g_ready;

// Elliot Mason's upload batching (#376, larp #5399). After a successful send, transfer
// one existing reference per arena into the retirement. The common single-arena case
// needs no hash entries. Duplicate references stay with their uploads until dropped.
struct UploadBatch {
  std::vector<texevents::ResourceRef> buffers;
  FlatMap<ID3D12Resource*, u8> others;
  usize bytes = 0;

  void take(texevents::ResourceRef& ref) {
    ID3D12Resource* const buffer = ref.get();
    if (!buffer) return;
    if (!buffers.empty() && (buffers.front().get() == buffer || !others.try_emplace(buffer).second)) return;
    const u64 width = t().buffer_width ? t().buffer_width(buffer) : 0;
    constexpr usize max_bytes = ~usize{0};
    bytes = width > max_bytes - bytes ? max_bytes : bytes + static_cast<usize>(width);
    buffers.push_back(std::move(ref));
  }

  void retire() {
    if (!buffers.empty()) t().retire_buffers(std::move(buffers), bytes);
  }
};

struct MipsSeen {
  HostedRef hosted;
  ID3D12Resource* texture;
  u32 state;
};

bool flush_texture_copy_batch(ID3D12GraphicsCommandList* list, std::vector<TextureBufferCopy>& batch) {
  if (batch.empty()) return false;
  const auto async_fn = t().copy_textures_async;
  if (batch.size() > 1 && async_fn != nullptr && async_fn(list, batch)) {
    batch.clear();
    return true;
  }
  for (const TextureBufferCopy& copy : batch) {
    t().copy_from_buffer(list, copy.dst_texture, copy.dst_subresource, copy.src_buffer, copy.src_footprint);
  }
  batch.clear();
  return false;
}

struct SubresourceKey {
  ID3D12Resource* dst_texture;
  u32 subresource;
  friend constexpr bool operator==(const SubresourceKey&, const SubresourceKey&) = default;
};

struct SubresourceKeyHash {
  u64 operator()(const SubresourceKey& k) const noexcept {
    return mix64(reinterpret_cast<uptr>(k.dst_texture) ^
                 (static_cast<u64>(k.subresource) * 0x9e37'79b9'7f4a'7c15u));
  }
};

void push_texture_copy(ID3D12GraphicsCommandList* list, std::vector<TextureBufferCopy>& batch,
                       const TextureBufferCopy& copy, bool async_enabled) {
  if (!async_enabled || t().copy_textures_async == nullptr) {
    t().copy_from_buffer(list, copy.dst_texture, copy.dst_subresource, copy.src_buffer, copy.src_footprint);
    return;
  }
  for (const TextureBufferCopy& prev : batch) {
    // CopyTextureRegions forbids repeating a destination resource within one call
    // (D3D12_MESSAGE_ID_COPYTEXTUREREGIONS_REPEATED_DEST_RESOURCE), mip tails can share tiles,
    // and consecutive ObjectUpload cuts can share one upload arena buffer (src_buffer).
    if (prev.dst_texture == copy.dst_texture || prev.src_buffer == copy.src_buffer) {
      (void)flush_texture_copy_batch(list, batch);
      // Emit copy_barrier unconditionally even after a size-1 legacy flush, because
      // the next batch may execute asynchronously via CopyTextureRegions.
      if (t().copy_barrier != nullptr) {
        t().copy_barrier(list);
      }
      break;
    }
  }
  batch.push_back(copy);
}

void record_mips_ops(ID3D12GraphicsCommandList* list, std::span<const mips::Op> ops, std::vector<MipsSeen>& seen,
                     std::vector<std::pair<u64, HostedRef>>& shows, std::vector<texevents::ResourceRef>& buffers) {
  using Kind = mips::Op::Kind;
  // Keep first-use order for the final barriers and drained callbacks. Large
  // submissions otherwise rescan every prior texture for each end of a copy.
  constexpr usize kLinearLimit = 32;
  FlatMap<const texevents::Hosted*, usize> positions;
  // (A texture the host had no memory for has no copy and no state.)
  auto find = [&](const HostedRef& hosted) -> std::optional<usize> {
    if (!hosted) return std::nullopt;
    if (positions.empty()) {
      for (usize i = 0; i < seen.size(); ++i) {
        if (seen[i].hosted.get() == hosted.get()) return i;
      }
    } else if (const auto* index = positions.find(hosted.get())) {
      return *index;
    }
    ID3D12Resource* const texture = t().hosted_texture(hosted);
    if (texture == nullptr) return std::nullopt;
    const u32 state = t().hosted_ready(hosted) ? t().hosted_rest(hosted) : kCopyDest;
    if (seen.size() == kLinearLimit) {
      positions.reserve(std::clamp<usize>(ops.size(), kLinearLimit + 1, 512));
      for (usize i = 0; i < seen.size(); ++i) positions.try_emplace(seen[i].hosted.get(), i);
    }
    if (!positions.empty()) positions.try_emplace(hosted.get(), seen.size());
    seen.push_back(MipsSeen{hosted, texture, state});
    return seen.size() - 1;
  };
  auto move_to = [&seen](usize i, u32 state, std::vector<Transition>& barriers) {
    if (seen[i].state != state) {
      barriers.push_back(Transition{seen[i].texture, seen[i].state, state});
      seen[i].state = state;
    }
  };
  std::vector<Transition> barriers;
  auto flush = [&] {
    if (!barriers.empty()) {
      t().transitions(list, std::exchange(barriers, {}));
    }
  };
  for (const mips::Op& op : ops) {
    switch (op.kind) {
      case Kind::Upload: {
        if (!t().retire_buffers) buffers.push_back(op.buffer);
        if (!op.buffer) continue;
        const std::optional<usize> i = find(op.into);
        if (!i) continue;
        move_to(*i, kCopyDest, barriers);
        flush();
        for (const auto& [subresource, footprint] : op.copies) {
          t().copy_from_buffer(list, seen[*i].texture, subresource, op.buffer.get(), footprint);
        }
        break;
      }
      case Kind::Copy: {
        const std::optional<usize> f = find(op.from);
        const std::optional<usize> i = find(op.into);
        if (!f || !i) continue;
        move_to(*f, kCopySource, barriers);
        move_to(*i, kCopyDest, barriers);
        flush();
        for (const auto& [source, destination] : op.subresources) {
          t().copy_texture(list, seen[*i].texture, destination, seen[*f].texture, source);
        }
        break;
      }
      case Kind::Shows: {
        if (!op.into) continue;
        (void)find(op.into);
        shows.emplace_back(op.handle, op.into);
        break;
      }
    }
  }
  for (usize i = 0; i < seen.size(); ++i) move_to(i, t().hosted_rest(seen[i].hosted), barriers);
  if (!barriers.empty()) t().transitions(list, barriers);
}

void mark_mips_sent(u64 number, const std::vector<MipsSeen>& seen,
                    const std::vector<std::pair<u64, HostedRef>>& shows) {
  for (const MipsSeen& each : seen) t().hosted_drained(each.hosted);
  for (const auto& [handle, hosted] : shows) {
    t().hosted_set_sent(hosted, number);
    // One exchanged with no drain's copies behind it waited behind the handle's entry: it is the entry from here on,
    // before the handle's slots are made again below.
    t().handle_sent(handle, hosted);
    // A loaded handle's upload is on the queue ahead of anything sent from here on (mips::level_image).
    t().mips_sent(handle);
  }
}

void retire_mips_ops(std::vector<mips::Op>& ops, std::vector<MipsSeen>& seen,
                     std::vector<texevents::ResourceRef>& buffers) {
  using Kind = mips::Op::Kind;
  // Until this submission has finished (it is counted started).
  if (t().retire_buffers) {
    UploadBatch batch;
    for (mips::Op& op : ops)
      if (op.kind == Kind::Upload) batch.take(op.buffer);
    batch.retire();
  } else {
    for (texevents::ResourceRef& buffer : buffers) t().retire_buffer(std::move(buffer));
    buffers.clear();
  }
  // drop(seen), drop(ops): in order, each its fields in the Rust's order.
  for (MipsSeen& each : seen) each.hosted.reset();
  seen.clear();
  for (mips::Op& op : ops) {
    switch (op.kind) {
      case Kind::Upload:
        op.into.reset();
        op.buffer = texevents::ResourceRef();
        break;
      case Kind::Copy:
        op.from.reset();
        op.into.reset();
        break;
      case Kind::Shows:
        op.into.reset();
        break;
    }
  }
  ops.clear();
}

void remake_mips_shows(std::vector<std::pair<u64, HostedRef>>& shows) {
  if (!t().slots_showing_batch) {
    for (auto& each : shows) {
      auto [handle, hosted] = std::move(each);
      const std::vector<u64> slots = t().slots_showing(handle);
      t().mips_remade(slots.size());
      for (const u64 slot : slots) t().remake(slot);
    }
    return;
  }
  if (shows.empty()) return;
  // Keep every shown texture alive until the last descriptor has been remade.
  std::vector<u64> handles;
  handles.reserve(shows.size());
  for (const auto& each : shows) handles.push_back(each.first);
  const std::vector<u64> slots = t().slots_showing_batch(handles);
  t().mips_remade(slots.size());
  for (const u64 slot : slots) t().remake(slot);
}

void mips_send_ops(Host& host, u64 number, std::vector<mips::Op> ops) {
  if (ops.empty()) return;
  s().graphics_send(host, queues::kSendMipHandles, [](const Touch&) { return false; });
  std::optional<Small> got = list_for(host, "no host list for the mip handles' copies");
  if (!got) return;
  std::unique_ptr<list::HeldLease> lease = std::move(got->lease);
  ListRef list = std::move(got->list);
  got.reset();
  l().layer(list.get(), current_prelude_lists() == nullptr, "layer: mip handles' copies");
  std::vector<MipsSeen> seen;
  std::vector<std::pair<u64, HostedRef>> shows;
  std::vector<texevents::ResourceRef> buffers;
  // The list's last submission finished; live textures and upload buffers (retired below, held until then),
  // footprints and subresources inside them.
  auto sent = [&]() -> std::expected<void, WinError> {
    record_mips_ops(list.get(), ops, seen, shows, buffers);
    return send_graphics(host, list.get());
  }();
  if (!sent) {
    s().fail(std::format("the mip handles' copies could not be sent ({})", error_text(sent.error())));
    return;
  }
  // Keep list lifetime/retirement identical to mips_send: keep_sent before retiring buffers and dropping ops,
  // then remake slots.
  mark_mips_sent(number, seen, shows);
  keep_sent(host, number, std::move(list), std::move(lease));
  retire_mips_ops(ops, seen, buffers);
  remake_mips_shows(shows);
}

void mips_and_tex_send(Host& host, u64 number, std::vector<mips::Op> ops, texevents::Drained drained) {
  for (auto& each : drained.unbind) {
    auto [handle, hosted] = std::move(each);
    t().linger(handle, std::move(hosted), number);
  }
  drained.unbind.clear();
  s().graphics_send(host, queues::kSendMipHandles, [](const Touch&) { return false; });
  std::optional<Small> got = list_for(host, "no host list for the mip handles' copies and texture uploads");
  if (!got) return;
  std::unique_ptr<list::HeldLease> lease = std::move(got->lease);
  ListRef list = std::move(got->list);
  got.reset();
  l().layer(list.get(), current_prelude_lists() == nullptr, "layer: mip handles' copies and texture uploads");

  std::vector<MipsSeen> seen;
  std::vector<std::pair<u64, HostedRef>> shows;
  std::vector<texevents::ResourceRef> buffers;
  std::vector<std::pair<const HostedRef*, ID3D12Resource*>> textures;

  auto sent = [&]() -> std::expected<void, WinError> {
    record_mips_ops(list.get(), ops, seen, shows, buffers);

    std::set<const texevents::Hosted*> mips_seen;
    for (const MipsSeen& each : seen) mips_seen.insert(each.hosted.get());

    const u32 read = t().shader_read();
    std::set<const texevents::Hosted*> tex_seen;
    for (const texevents::Upload& u : drained.uploads) {
      if (!u.hosted || !tex_seen.insert(u.hosted.get()).second) continue;
      if (ID3D12Resource* const texture = t().hosted_texture(u.hosted)) textures.emplace_back(&u.hosted, texture);
    }
    std::vector<Transition> to_copy;
    std::vector<Transition> to_read;
    to_read.reserve(textures.size());
    for (const auto& [h, texture] : textures) {
      if (mips_seen.contains(h->get())) {
        const u32 rest = t().hosted_rest(*h);
        if (rest != kCopyDest) {
          to_copy.push_back(Transition{texture, rest, kCopyDest});
          to_read.push_back(Transition{texture, kCopyDest, rest});
        }
      } else {
        if (t().hosted_ready(*h)) to_copy.push_back(Transition{texture, read, kCopyDest});
        to_read.push_back(Transition{texture, kCopyDest, read});
      }
    }
    if (!to_copy.empty()) t().transitions(list.get(), to_copy);
    for (const texevents::Upload& upload : drained.uploads) {
      if (!upload.hosted) continue;
      std::optional<std::vector<std::pair<u32, Footprint>>> copies = t().upload_copies(upload);
      if (!copies || !upload.buffer()) continue;
      ID3D12Resource* const texture = t().hosted_made(upload.hosted);
      if (texture == nullptr) continue;
      for (const auto& [subresource, footprint] : *copies) {
        t().copy_from_buffer(list.get(), texture, subresource, upload.buffer(), footprint);
      }
    }
    if (!to_read.empty()) t().transitions(list.get(), to_read);
    return send_graphics(host, list.get());
  }();
  if (!sent) {
    s().fail(std::format("the mip handles' copies and texture uploads could not be sent ({})",
                         error_text(sent.error())));
    return;
  }

  mark_mips_sent(number, seen, shows);
  for (const auto& [h, texture] : textures) t().hosted_set_sent(*h, number);
  keep_sent(host, number, std::move(list), std::move(lease));
  retire_mips_ops(ops, seen, buffers);

  UploadBatch tex_batch;
  for (texevents::Upload& each : drained.uploads) {
    texevents::Upload upload = std::move(each);
    if (t().retire_buffers) tex_batch.take(upload.from);
    else if (ID3D12Resource* const buffer = upload.buffer()) t().retire_buffer(texevents::ResourceRef::share(buffer));
    upload.hosted.reset();
    upload.from = texevents::ResourceRef();
  }
  drained.uploads.clear();
  tex_batch.retire();

  remake_mips_shows(shows);
  for (const u64 handle : drained.mirrors) t().mirror_now(handle);
}

}  // namespace

const TexSendCalls& texsend_calls() noexcept { return g_calls; }

void set_texsend_calls(const TexSendCalls& calls) noexcept {
  const TexSendCalls real = real_texsend_calls();
  // A legacy override must also work when the caller started with a copy of the real table.
  const bool own_slots = calls.slots_showing && calls.slots_showing != real.slots_showing;
  const bool own_retire = calls.retire_buffer && calls.retire_buffer != real.retire_buffer;
  g_calls = calls;
  auto fill = [](auto& entry, auto real_entry) {
    if (entry == nullptr) entry = real_entry;
  };
  fill(g_calls.tex_take, real.tex_take);
  fill(g_calls.tex_due, real.tex_due);
  fill(g_calls.tex_tried, real.tex_tried);
  fill(g_calls.flips_took, real.flips_took);
  fill(g_calls.lingered, real.lingered);
  fill(g_calls.linger, real.linger);
  fill(g_calls.tex_nulled, real.tex_nulled);
  fill(g_calls.shader_read, real.shader_read);
  fill(g_calls.take_objects, real.take_objects);
  fill(g_calls.handle_sent, real.handle_sent);
  fill(g_calls.slots_showing, real.slots_showing);
  fill(g_calls.hosted_texture, real.hosted_texture);
  fill(g_calls.hosted_made, real.hosted_made);
  fill(g_calls.hosted_ready, real.hosted_ready);
  fill(g_calls.hosted_rest, real.hosted_rest);
  fill(g_calls.hosted_drained, real.hosted_drained);
  fill(g_calls.hosted_set_sent, real.hosted_set_sent);
  fill(g_calls.upload_copies, real.upload_copies);
  fill(g_calls.mips_submission, real.mips_submission);
  fill(g_calls.mips_take, real.mips_take);
  fill(g_calls.mips_sent, real.mips_sent);
  fill(g_calls.mips_remade, real.mips_remade);
  fill(g_calls.mirror_now, real.mirror_now);
  fill(g_calls.unmake_shown, real.unmake_shown);
  fill(g_calls.remake, real.remake);
  fill(g_calls.slot_nulled, real.slot_nulled);
  fill(g_calls.host_texture, real.host_texture);
  fill(g_calls.bracket, real.bracket);
  fill(g_calls.record_textures, real.record_textures);
  fill(g_calls.transitions, real.transitions);
  fill(g_calls.copy_from_buffer, real.copy_from_buffer);
  if (calls.copy_textures_async == nullptr && calls.copy_from_buffer == nullptr) {
    g_calls.copy_textures_async = real.copy_textures_async;
  }
  if (calls.copy_textures_async_enabled == nullptr && calls.copy_textures_async == nullptr &&
      calls.copy_from_buffer == nullptr) {
    g_calls.copy_textures_async_enabled = real.copy_textures_async_enabled;
  }
  if (calls.copy_barrier == nullptr && calls.copy_textures_async == nullptr && calls.copy_from_buffer == nullptr) {
    g_calls.copy_barrier = real.copy_barrier;
  }
  fill(g_calls.copy_texture, real.copy_texture);
  fill(g_calls.retire_buffer, real.retire_buffer);
  fill(g_calls.retire_host, real.retire_host);
  fill(g_calls.make_card_work, real.make_card_work);
  if (!own_slots) fill(g_calls.slots_showing_batch, real.slots_showing_batch);
  else if (g_calls.slots_showing_batch == real.slots_showing_batch) g_calls.slots_showing_batch = nullptr;
  if (!own_retire) fill(g_calls.retire_buffers, real.retire_buffers);
  else if (g_calls.retire_buffers == real.retire_buffers) g_calls.retire_buffers = nullptr;
  if (g_calls.retire_buffers == real.retire_buffers) fill(g_calls.buffer_width, real.buffer_width);
}

void texture_send(Host& host, u64 number) {
  // The mip handles' first: a handle's slots are made again after its texture's copies, under the same holds.
  if (current_prelude_lists() != nullptr) {
    t().mips_submission();
    std::vector<mips::Op> ops = t().mips_take();
    std::optional<texevents::Drained> drained = t().tex_take();
    if (!ops.empty() && drained && !drained->uploads.empty()) {
      mips_and_tex_send(host, number, std::move(ops), std::move(*drained));
    } else {
      if (!ops.empty()) mips_send_ops(host, number, std::move(ops));
      if (drained) texture_drain(host, number, std::move(*drained));
    }
  } else {
    mips_send(host, number);
    if (std::optional<texevents::Drained> drained = t().tex_take()) texture_drain(host, number, std::move(*drained));
  }
  const std::vector<u64> due = t().tex_due();
  if (!due.empty()) {
    const u64 began = s().now();
    for (const u64 handle : due) {
      t().mirror_now(handle);
      t().tex_tried(handle);
    }
    const u64 now = s().now();
    t().flips_took(now > began ? now - began : 0);
  }
  // Last, so that a slot held on a released texture is flipped first: the slots whose released texture no list reads
  // any more.
  std::vector<std::pair<u64, HostedRef>> lingered = t().lingered(finished());
  for (auto& each : lingered) {
    auto [handle, hosted] = std::move(each);
    // (A slot shows only a texture that was made.)
    ID3D12Resource* const texture = t().hosted_made(hosted);
    if (texture != nullptr && t().unmake_shown(handle, texture)) {
      t().slot_nulled(handle);
      t().tex_nulled();
    }
  }
}

void texture_drain(Host& host, u64 number, texevents::Drained drained) {
  // Slots showing a texture whose memory was released keep it for the lists that may still read them.
  for (auto& each : drained.unbind) {
    auto [handle, hosted] = std::move(each);
    t().linger(handle, std::move(hosted), number);
  }
  drained.unbind.clear();
  if (!drained.uploads.empty()) {
    // (Its textures are the title's streamed ones, named by views in heaps: not tracked per flight.)
    s().graphics_send(host, queues::kSendEventTextures, [](const Touch&) { return false; });
    const u32 read = t().shader_read();
    std::optional<Small> got = list_for(host, "no host list for the texture events' uploads");
    if (!got) return;
    std::unique_ptr<list::HeldLease> lease = std::move(got->lease);
    ListRef list = std::move(got->list);
    got.reset();
    l().layer(list.get(), current_prelude_lists() == nullptr, "layer: texture uploads");
    // Each texture moves once to the copy state and once out of it, however many uploads of it the drain has. (Each
    // with its texture, made here if neither the texture thread nor a slot needed it yet; one the host had no memory
    // for has no copy and no state.)
    std::set<const texevents::Hosted*> seen;
    std::vector<std::pair<const HostedRef*, ID3D12Resource*>> textures;
    for (const texevents::Upload& u : drained.uploads) {
      if (!u.hosted || !seen.insert(u.hosted.get()).second) continue;
      if (ID3D12Resource* const texture = t().hosted_texture(u.hosted)) textures.emplace_back(&u.hosted, texture);
    }
    std::vector<Transition> to_copy;
    for (const auto& [h, texture] : textures) {
      if (t().hosted_ready(*h)) to_copy.push_back(Transition{texture, read, kCopyDest});
    }
    std::vector<Transition> to_read;
    to_read.reserve(textures.size());
    for (const auto& [h, texture] : textures) to_read.push_back(Transition{texture, kCopyDest, read});
    // The list's last submission finished; live textures and upload buffers (retired below, held by the drain until
    // then), footprints inside them.
    auto sent = [&]() -> std::expected<void, WinError> {
      if (!to_copy.empty()) t().transitions(list.get(), to_copy);
      for (const texevents::Upload& upload : drained.uploads) {
        if (!upload.hosted) continue;
        std::optional<std::vector<std::pair<u32, Footprint>>> copies = t().upload_copies(upload);
        if (!copies || !upload.buffer()) continue;
        ID3D12Resource* const texture = t().hosted_made(upload.hosted);
        if (texture == nullptr) continue;
        for (const auto& [subresource, footprint] : *copies) {
          t().copy_from_buffer(list.get(), texture, subresource, upload.buffer(), footprint);
        }
      }
      if (!to_read.empty()) t().transitions(list.get(), to_read);
      return send_graphics(host, list.get());
    }();
    if (!sent) {
      s().fail(std::format("the texture events' uploads could not be sent ({})", error_text(sent.error())));
      return;
    }
    for (const auto& [h, texture] : textures) t().hosted_set_sent(*h, number);
    keep_sent(host, number, std::move(list), std::move(lease));
  }
  // Until this submission has finished (it is counted started). The Rust's Upload: the texture, then the buffer.
  UploadBatch batch;
  for (texevents::Upload& each : drained.uploads) {
    texevents::Upload upload = std::move(each);
    if (t().retire_buffers) batch.take(upload.from);
    else if (ID3D12Resource* const buffer = upload.buffer()) t().retire_buffer(texevents::ResourceRef::share(buffer));
    upload.hosted.reset();
    upload.from = texevents::ResourceRef();
  }
  drained.uploads.clear();
  batch.retire();
  for (const u64 handle : drained.mirrors) t().mirror_now(handle);
}

void mips_send(Host& host, u64 number) {
  // The kept textures' look at the card's memory, once a submission.
  t().mips_submission();
  mips_send_ops(host, number, t().mips_take());
}

void object_send(Host& host, u64 number) {
  std::vector<texevents::ObjectUpload> uploads = t().take_objects();
  if (uploads.empty()) return;
  s().graphics_send(host, queues::kSendObjectTextures, [&uploads](const Touch& touch) {
    for (const texevents::ObjectUpload& u : uploads) {
      if (touch.textures.contains(reinterpret_cast<usize>(u.host.get()))) return true;
    }
    return false;
  });
  // Each texture is taken once to the copy layout and once out of it.
  std::set<usize> seen;
  std::vector<barriers::Texture> to_copy;
  std::vector<barriers::Texture> back;
  for (const texevents::ObjectUpload& u : uploads) {
    if (!seen.insert(reinterpret_cast<usize>(t().host_texture(*u.host))).second) continue;
    auto [there, from] = t().bracket(*u.host);
    to_copy.insert(to_copy.end(), there.begin(), there.end());
    back.insert(back.end(), from.begin(), from.end());
  }
  std::optional<Small> got = list_for(host, "no host list for the texture events' uploads into texture objects");
  if (!got) return;
  std::unique_ptr<list::HeldLease> lease = std::move(got->lease);
  ListRef list = std::move(got->list);
  got.reset();
  l().layer(list.get(), current_prelude_lists() == nullptr, "layer: uploads into texture objects");
  // Coalesce repeated full-subresource uploads to the same (dst_texture, subresource)
  // so superseded snapshots are never replayed (while still retiring every buffer below).
  FlatMap<SubresourceKey, std::pair<usize, usize>, SubresourceKeyHash> latest_copy;
  for (usize ui = 0; ui < uploads.size(); ++ui) {
    ID3D12Resource* const dst = t().host_texture(*uploads[ui].host);
    for (usize ci = 0; ci < uploads[ui].copies.size(); ++ci) {
      latest_copy[SubresourceKey{dst, uploads[ui].copies[ci].first}] = {ui, ci};
    }
  }
  // The list's last submission finished; live textures and upload buffers (retired below, held until then),
  // footprints inside them.
  auto sent = [&]() -> std::expected<void, WinError> {
    t().record_textures(list.get(), to_copy);
    const bool async_enabled =
        t().copy_textures_async != nullptr &&
        (t().copy_textures_async_enabled == nullptr || t().copy_textures_async_enabled(list.get()));
    std::vector<TextureBufferCopy> upload_batch;
    for (usize ui = 0; ui < uploads.size(); ++ui) {
      const texevents::ObjectUpload& u = uploads[ui];
      ID3D12Resource* const dst = t().host_texture(*u.host);
      for (usize ci = 0; ci < u.copies.size(); ++ci) {
        const auto& [subresource, footprint] = u.copies[ci];
        const auto* const win = latest_copy.find(SubresourceKey{dst, subresource});
        if (win != nullptr && (win->first != ui || win->second != ci)) continue;
        push_texture_copy(list.get(), upload_batch,
                          TextureBufferCopy{dst, subresource, u.buffer.get(), footprint}, async_enabled);
      }
    }
    if (async_enabled) flush_texture_copy_batch(list.get(), upload_batch);
    t().record_textures(list.get(), back);
    return send_graphics(host, list.get());
  }();
  if (!sent) {
    s().fail(std::format("the texture events' uploads into texture objects could not be sent ({})",
                         error_text(sent.error())));
    return;
  }
  keep_sent(host, number, std::move(list), std::move(lease));
  // Until this submission has finished (it is counted started).
  for (texevents::ObjectUpload& each : uploads) {
    texevents::ObjectUpload u = std::move(each);
    t().retire_buffer(std::move(u.buffer));
    t().retire_host(std::move(u.host));
  }
}

PendingPreludeLists::~PendingPreludeLists() {
  for (ID3D12CommandList* cl : raw) {
    if (cl != nullptr) l().release(cl);
  }
}

ScopedPreludeLists::ScopedPreludeLists(PendingPreludeLists* pending) noexcept
    : prev_(std::exchange(t_prelude_lists, pending)) {}

ScopedPreludeLists::~ScopedPreludeLists() { t_prelude_lists = prev_; }

bool card_ready(Host& host) {
  std::lock_guard lock(g_ready_mu);
  if (g_ready) return *g_ready;
  std::expected<CardWork, WinError> made = t().make_card_work(host);
  if (made) {
    CardWorkSlot& slot = card_work();
    std::lock_guard work_lock(slot.mu);
    slot.work = std::move(*made);
    g_ready = true;
  } else {
    l().log(Level::Warn, std::format("copies in the card's memory: off; the compare pass could not be made error={}",
                                     error_text(made.error())));
    g_ready = false;
  }
  return *g_ready;
}

void fill_texsends_hooks() {
  shadow::LookupHooks lookup = shadow::lookup_hooks();
  lookup.card_ready = [] {
    Host* const h = host();
    return h != nullptr && card_ready(*h);
  };
  shadow::set_lookup_hooks(lookup);
}

namespace detail {
void reset_card_ready() noexcept {
  std::lock_guard lock(g_ready_mu);
  g_ready.reset();
}
}  // namespace detail

}  // namespace larp::gpu::host
