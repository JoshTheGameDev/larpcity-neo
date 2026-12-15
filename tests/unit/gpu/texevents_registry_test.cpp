// texevents.rs's registry on the host's device: placed textures and their
// uploads, what a slot shows, the holds, the releases, and a mip handle's
// entries.
#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

#include "check.h"
#include "larp/gpu/descriptor_host.h"
#include "larp/gpu/device.h"
#include "larp/gpu/formats.h"
#include "larp/gpu/frame.h"
#include "larp/gpu/texevents.h"

using namespace larp;
namespace tx = larp::gpu::texevents;
namespace rs = larp::gpu::resource;
namespace ds = larp::gpu::descriptor;
namespace fr = larp::gpu::frame;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

ID3D12Device* g_device = nullptr;
u64 g_finished = 0, g_started = 0;
u32 g_retired = 0;
// The upload buffers handed out, with their mappings.
std::map<ID3D12Resource*, u8*> g_uploads;

bool host_device() {
  if (g_device != nullptr) return true;
  const HMODULE module = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (module == nullptr) return false;
  using Create = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
  const auto create = reinterpret_cast<Create>(reinterpret_cast<void*>(GetProcAddress(module, "D3D12CreateDevice")));
  if (create == nullptr) return false;
  return SUCCEEDED(create(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&g_device))) &&
         g_device != nullptr;
}

bool upload_buffer(u64 bytes, ID3D12Resource** buffer, u8** data) {
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  d.Width = bytes;
  d.Height = 1;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.SampleDesc.Count = 1;
  d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ID3D12Resource* made = nullptr;
  if (FAILED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                               __uuidof(ID3D12Resource), reinterpret_cast<void**>(&made))))
    return false;
  void* at = nullptr;
  if (FAILED(made->Map(0, nullptr, &at))) {
    made->Release();
    return false;
  }
  g_uploads[made] = static_cast<u8*>(at);
  *buffer = made;
  *data = static_cast<u8*>(at);
  return true;
}

// The hooks of a host with the device; false: this machine has none.
bool with_host() {
  if (!host_device()) return false;
  tx::detail::reset();
  g_finished = g_started = 0;
  g_retired = 0;
  rs::ResourceHooks resource;
  resource.host_device = [] { return g_device; };
  // (texheap's place: a committed texture of its own.)
  resource.texheap_texture = [](const rs::ResourceDesc* desc, u32 state) -> ID3D12Resource* {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    ID3D12Resource* made = nullptr;
    const HRESULT hr = g_device->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc),
        static_cast<D3D12_RESOURCE_STATES>(state), nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&made));
    return SUCCEEDED(hr) ? made : nullptr;
  };
  rs::set_resource_hooks(resource);
  tx::TexeventsHooks hooks;
  hooks.host_device = [] { return g_device; };
  hooks.host_retire = [](ID3D12Resource* texture) {
    ++g_retired;
    texture->Release();
  };
  hooks.host_finished = [] { return g_finished; };
  hooks.host_started = [] { return g_started; };
  hooks.host_upload_buffer = &upload_buffer;
  hooks.host_read_title = [](const u8* from, u8* to, usize len) {
    std::memcpy(to, from, len);
    return true;
  };
  tx::set_texevents_hooks(hooks);
  return true;
}

void without_host() {
  tx::detail::reset();
  tx::set_texevents_hooks({});
  rs::set_resource_hooks({});
}

rs::Words tex2d(u64 width, u32 height, u32 format, u16 mips) {
  rs::ResourceDesc d{};
  d.dimension = gpu::formats::kTexture2d;
  d.width = width;
  d.height = height;
  d.depth_or_array_size = 1;
  d.mip_levels = mips;
  d.format = format;
  d.sample_count = 1;
  rs::Words w;
  std::memcpy(w.data(), &d, sizeof d);
  return w;
}

// A 2D shader view of the texture `key` at `address`, from level `first`.
ds::View view_of(const rs::Words& key, u64 address, u32 first = 0) {
  ds::Placed p;
  p.resource = key;
  p.desc[0] = key[8];
  p.desc[1] = 4;
  p.desc[4] = first;
  p.desc[5] = ~u32{0};
  p.desc[10] = static_cast<u32>(address);
  p.desc[11] = static_cast<u32>(address >> 32);
  return ds::View{p};
}

// Title memory for a texture of `key`, filled with a pattern.
std::vector<u8> title_memory(const rs::Words& key, u8 salt) {
  const auto layout = rs::placed_layout(key);
  std::vector<u8> bytes(layout ? static_cast<usize>(layout->size) : 0);
  for (usize i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<u8>((i * 31) ^ (i >> 8) ^ salt);
  return bytes;
}

u64 at(const std::vector<u8>& memory) { return reinterpret_cast<u64>(memory.data()); }

void frames(u32 n) {
  u64 token = 0;
  for (u32 i = 0; i < n; ++i) (void)fr::wait(nullptr, fr::kOrigin, 1000, nullptr, 0, &token);
}

}  // namespace

TEST(gpu_texevents_registry_without_a_host) {
  without_host();
  const rs::Words key = tex2d(64, 64, 28, 1);
  const std::vector<u8> memory = title_memory(key, 1);
  const ds::View view = view_of(key, at(memory));
  // No host: the event makes no entry.
  tx::placed(view);
  CK(tx::detail::sizes().entries == 0 && tx::detail::sizes().uploads == 0);
  CK(!tx::lookup(view).ok() && tx::lookup(view).miss == tx::Miss::NoEntry);
  CK(tx::lookup(view_of(key, 0)).miss == tx::Miss::NoMemory);
  CK(tx::lookup(view_of(key, ds::kMipHandle | 0x40)).miss == tx::Miss::Creation);
  CK(tx::lookup(ds::View{}).miss == tx::Miss::Other);
  CK(!tx::peek_ready(view).has_value());
  const tx::Hold hold = tx::hold(7, 1, view, false);
  CK(!hold.keep && !hold.making && !hold.found.ok());
  CK(!tx::take().has_value() && tx::due().empty() && tx::lingered(~u64{0}).empty());
  CK(tx::linger_over(7) && !tx::freed_held(7, nullptr, false));
  CK(!tx::upload_memory(64).has_value());
  // A written slot is a drain's to make.
  tx::slot_written(7);
  const auto drained = tx::take();
  REQUIRE(drained.has_value());
  CK(drained->mirrors == std::vector<u64>{7} && drained->uploads.empty() && drained->unbind.empty());
  without_host();
}

TEST(gpu_texevents_a_placed_texture_is_uploaded_at_the_drain) {
  if (!with_host()) return;
  const rs::Words key = tex2d(64, 64, 28, 1);
  const std::vector<u8> memory = title_memory(key, 2);
  const ds::View view = view_of(key, at(memory));
  tx::placed(view);
  CK(tx::detail::sizes().entries == 1 && tx::detail::sizes().uploads == 1);
  const tx::Found found = tx::lookup(view);
  REQUIRE(found.ok());
  CK(found.words[1] == 4 && found.words[4] == 0 && !found.hosted->ready());
  CK(tx::peek_ready(view) == std::optional<bool>(false));

  auto drained = tx::take();
  REQUIRE(drained.has_value());
  REQUIRE(drained->uploads.size() == 1);
  const tx::Upload& up = drained->uploads[0];
  CK(up.hosted == found.hosted && up.buffer() != nullptr);
  // The texture was made by the reader, with the description described.
  REQUIRE(found.hosted->made() != nullptr);
  CK(found.hosted->bytes().value_or(0) >= 64 * 64 * 4 && !found.hosted->unmade());
  const D3D12_RESOURCE_DESC made = found.hosted->made()->GetDesc();
  CK(made.Width == 64 && made.Height == 64 && made.MipLevels == 1 && made.Format == DXGI_FORMAT_R8G8B8A8_UNORM);
  // The upload holds the texture's rows, detiled.
  const auto copies = up.copies();
  REQUIRE(copies.has_value() && copies->size() == 1 && g_uploads.contains(up.buffer()));
  const auto& [sub, footprint] = (*copies)[0];
  CK(sub == 0 && footprint.width == 64 && footprint.height == 64 && footprint.row_pitch >= 256);
  const auto shape = tx::shape(rs::placed_desc_key(key), 0, false);
  REQUIRE(shape != nullptr);
  std::vector<u8> want(static_cast<usize>(footprint.row_pitch) * 64);
  REQUIRE(shape->layout.detile(memory, 0, 0, want, footprint.row_pitch, want.size()).has_value());
  const u8* const got = g_uploads[up.buffer()] + footprint.offset;
  bool same = true;
  for (usize row = 0; row < 64; ++row)
    same = same && std::memcmp(got + row * footprint.row_pitch, want.data() + row * footprint.row_pitch, 256) == 0;
  CK(same);
  // Its drain recorded, it is ready; nothing more waits.
  up.hosted->set_sent(3);
  CK(up.hosted->ready() && up.hosted->sent() == 3 && tx::peek_ready(view) == std::optional<bool>(true));
  up.hosted->set_sent(9);
  CK(up.hosted->sent() == 3);
  CK(!tx::take().has_value() && found.hosted->queued.load() == 0);

  // The same view again fills the same texture again.
  tx::placed(view);
  CK(tx::lookup(view).hosted == found.hosted && tx::detail::sizes().uploads == 1);
  // The layer's own write of its memory too.
  tx::ours(static_cast<usize>(at(memory)) + 16, 4);
  CK(tx::detail::sizes().uploads == 2 && found.hosted->queued.load() == 2);
  tx::ours(static_cast<usize>(at(memory)) + (usize{1} << 24), 4);
  CK(tx::detail::sizes().uploads == 2);
  drained = tx::take();
  REQUIRE(drained.has_value());
  CK(drained->uploads.size() == 2 && drained->uploads[1].buffer() != nullptr);

  // Released: the entry leaves, and the texture is retired with its last holder.
  tx::released(static_cast<usize>(at(memory)), memory.size());
  CK(tx::detail::sizes().entries == 0 && found.hosted->has_left());
  CK(tx::lookup(view).miss == tx::Miss::NoEntry);
  without_host();
}

TEST(gpu_texevents_levels_of_a_placed_texture) {
  if (!with_host()) return;
  const rs::Words key = tex2d(256, 256, 28, 9);
  const std::vector<u8> memory = title_memory(key, 3);
  const auto whole = tx::shape(rs::placed_desc_key(key), 0, false);
  const auto from2 = tx::shape(rs::placed_desc_key(key), 2, false);
  REQUIRE(whole != nullptr && from2 != nullptr);
  // The view shows the levels from 2 on.
  tx::placed(view_of(key, at(memory), 2));
  const tx::Found low = tx::lookup(view_of(key, at(memory), 2));
  REQUIRE(low.ok());
  // (Where the layout puts those levels at the start, the host texture is of them alone.)
  CK(low.words[4] == 2 - from2->base);
  CK(low.hosted->desc().mip_levels == 9 - from2->base);
  auto drained = tx::take();
  REQUIRE(drained.has_value() && drained->uploads.size() == 1);
  const auto copies = drained->uploads[0].copies();
  REQUIRE(copies.has_value());
  CK(copies->size() == 9 - from2->held && copies->front().first == from2->held - from2->base);
  // The view written again with every level: another host texture at the address.
  tx::placed(view_of(key, at(memory), 0));
  const tx::Found all = tx::lookup(view_of(key, at(memory), 0));
  REQUIRE(all.ok());
  if (from2->held != 0) {
    CK(all.hosted != low.hosted && low.hosted->has_left() && !all.hosted->has_left());
    CK(all.hosted->desc().mip_levels == 9);
  }
  // A view of a level before the first one filled is clamped to it.
  drained = tx::take();
  REQUIRE(drained.has_value() && drained->uploads.size() == 1);
  const auto every = drained->uploads[0].copies();
  CK(every.has_value() && every->size() == 9);
  // Another description at the address is another texture's.
  CK(tx::lookup(view_of(tex2d(128, 128, 28, 1), at(memory))).miss == tx::Miss::Other);
  tx::unmapped(static_cast<usize>(at(memory)), memory.size());
  CK(tx::detail::sizes().entries == 0);
  without_host();
}

TEST(gpu_texevents_a_slot_is_held_until_its_textures_copy_is_ahead) {
  if (!with_host()) return;
  const rs::Words key = tex2d(64, 64, 28, 1);
  const std::vector<u8> memory = title_memory(key, 4);
  const u64 address = at(memory);
  const ds::View view = view_of(key, address);
  const u64 slot = 0x9000, record = 0x77;
  // A submission runs (4 and 5 sent, 3 finished) when the title writes the view.
  g_started = 5;
  g_finished = 3;
  tx::placed(view);
  tx::slot_writing(slot, record);
  tx::slot_written(slot);
  // The slot showed nothing; a list sent before the copy could read it: held as it is.
  tx::Hold hold = tx::hold(slot, record, view, false);
  CK(hold.keep && tx::detail::sizes().held == 1 && tx::detail::sizes().shown == 0);
  CK(tx::hold(slot, record, view, true).keep && tx::due().empty());
  CK(!tx::linger_over(slot));
  // The drain sends the copy ahead of submission 6; while 4 runs it still waits.
  auto drained = tx::take();
  REQUIRE(drained.has_value() && drained->uploads.size() == 1);
  CK(drained->mirrors == std::vector<u64>{slot});
  const std::shared_ptr<tx::Hosted> hosted = drained->uploads[0].hosted;
  hosted->set_sent(6);
  g_started = 6;
  g_finished = 4;
  CK(tx::due().empty() && tx::hold(slot, record, view, false).keep);
  // Every submission before it finished: the slot is due and made.
  g_finished = 5;
  CK(tx::due() == std::vector<u64>{slot});
  hold = tx::hold(slot, record, view, false);
  CK(!hold.keep && hold.found.hosted == hosted);
  REQUIRE(hold.making.has_value());
  CK(hold.making->showed == tx::kShowedNothing && !hold.making->early.has_value());
  tx::slot_made(*hold.making);
  CK(tx::detail::sizes().held == 0 && tx::detail::sizes().shown == 1);
  CK(tx::slots_showing(address) == std::vector<u64>{slot});
  // Made again of the same texture: nothing to wait for.
  hold = tx::hold(slot, record, view, false);
  CK(!hold.keep && hold.making.has_value() && hold.making->showed == tx::kShowedSame);

  // The title releases the memory: the slot keeps showing the texture, and a
  // record with no texture leaves it so.
  tx::released(static_cast<usize>(address), memory.size());
  CK(tx::detail::sizes().entries == 0 && tx::detail::sizes().shown == 0 && tx::detail::sizes().lingering == 1);
  CK(tx::slots_showing(address).empty());
  drained = tx::take();
  REQUIRE(drained.has_value() && drained->unbind.size() == 1);
  CK(drained->unbind[0].first == slot && drained->unbind[0].second == hosted);
  CK(tx::hold(slot, record, view, false).keep);
  // It lingers until its submission has finished and two frames have passed.
  tx::linger(slot, hosted, 7);
  frames(2);
  CK(tx::lingered(6).empty());
  const auto over = tx::lingered(7);
  REQUIRE(over.size() == 1);
  CK(over[0].first == slot && over[0].second == hosted && tx::detail::sizes().lingering == 0);
  CK(tx::linger_over(slot) && tx::lingered(7).empty());
  // Now a record with no texture makes it null.
  hold = tx::hold(slot, record, view, false);
  CK(!hold.keep && !hold.making && hold.found.miss == tx::Miss::NoEntry);
  without_host();
}

TEST(gpu_texevents_a_level_swap_holds_the_slot_and_a_copied_record_does_not) {
  if (!with_host()) return;
  const rs::Words key = tex2d(256, 256, 28, 9);
  const std::vector<u8> memory = title_memory(key, 5);
  const u64 address = at(memory);
  const auto from2 = tx::shape(rs::placed_desc_key(key), 2, false);
  REQUIRE(from2 != nullptr);
  if (from2->held == 0) {
    // (This layout keeps every level in one texture: no swap makes another.)
    without_host();
    return;
  }
  const u64 slot = 0x9100, other = 0x9200;
  // The slot shows the levels from 2 on, made with nothing running.
  tx::placed(view_of(key, address, 2));
  tx::slot_writing(slot, 1);
  auto drained = tx::take();
  REQUIRE(drained.has_value());
  drained->uploads[0].hosted->set_sent(1);
  tx::Hold hold = tx::hold(slot, 1, view_of(key, address, 2), false);
  REQUIRE(!hold.keep && hold.making.has_value());
  const std::shared_ptr<tx::Hosted> low = hold.found.hosted;
  // Another slot got the record by a copy.
  hold = tx::hold(other, 1, view_of(key, address, 2), false);
  CK(!hold.keep && tx::slots_showing(address) == (std::vector<u64>{slot, other}));

  // The title loads every level and writes the view again, with a submission running.
  g_started = 3;
  g_finished = 1;
  tx::placed(view_of(key, address, 0));
  tx::slot_writing(slot, 2);
  // Its own slot shows the same texture at other levels: held on them.
  hold = tx::hold(slot, 2, view_of(key, address, 0), false);
  CK(hold.keep && tx::detail::sizes().held == 1);
  CK(tx::slots_showing(address) == (std::vector<u64>{slot, other}));
  // The copied record is another slot's: made at once, exposed or not.
  hold = tx::hold(other, 2, view_of(key, address, 0), false);
  REQUIRE(!hold.keep && hold.making.has_value());
  CK(hold.making->showed == tx::kShowedCopied && hold.making->early == std::optional<bool>(false));
  CK(hold.found.hosted != low);
  // The held slot is made once the copy is ahead of every reader.
  drained = tx::take();
  REQUIRE(drained.has_value() && drained->uploads.size() == 1);
  drained->uploads[0].hosted->set_sent(4);
  g_finished = 3;
  CK(tx::due() == std::vector<u64>{slot});
  hold = tx::hold(slot, 2, view_of(key, address, 0), false);
  REQUIRE(!hold.keep && hold.making.has_value());
  CK(hold.making->showed == tx::kShowedInPlace && tx::detail::sizes().held == 0);

  // A due slot whose making failed is given up; one not held is not.
  g_started = 9;
  tx::placed(view_of(key, address, 2));
  tx::slot_writing(slot, 3);
  CK(tx::hold(slot, 3, view_of(key, address, 2), false).keep);
  tx::tried(slot);
  CK(tx::detail::sizes().held == 1);
  tx::record_as_made(slot);
  CK(tx::detail::sizes().held == 0);
  tx::not_shown(slot);
  tx::unshown(other);
  CK(tx::detail::sizes().shown == 0);
  (void)tx::take();
  without_host();
}

TEST(gpu_texevents_a_freed_slot_keeps_its_texture) {
  if (!with_host()) return;
  const rs::Words key = tex2d(64, 64, 28, 1);
  const std::vector<u8> memory = title_memory(key, 6);
  const ds::View view = view_of(key, at(memory));
  const u64 slot = 0x9300;
  tx::placed(view);
  auto drained = tx::take();
  REQUIRE(drained.has_value());
  drained->uploads[0].hosted->set_sent(1);
  tx::slot_writing(slot, 5);
  REQUIRE(!tx::hold(slot, 5, view, false).keep);
  CK(tx::detail::sizes().shown == 1);
  // Freed: it shows nothing of the registry, and its host slot is kept.
  tx::slot_freed(slot);
  CK(tx::detail::sizes().shown == 0 && tx::detail::sizes().freed == 1);
  drained = tx::take();
  REQUIRE(drained.has_value() && drained->unbind.size() == 1);
  CK(drained->unbind[0].first == slot);
  CK(tx::freed_held(slot, nullptr, false) && tx::freed_held(slot, nullptr, true) && !tx::linger_over(slot));
  // A record written there ends it.
  CK(!tx::freed_held(slot, &view, false) && tx::detail::sizes().freed == 0 && tx::linger_over(slot));
  // A slot that showed nothing is not kept.
  tx::slot_freed(0x9400);
  CK(tx::detail::sizes().freed == 0);
  without_host();
}

TEST(gpu_texevents_a_matching_texture_can_hold_a_slot_even_when_its_view_cannot_be_mapped) {
  if (!with_host()) return;
  const rs::Words key = rs::placed_desc_key(tex2d(256, 256, 28, 9));
  const u64 address = ds::kMipHandle | 0x40;
  const u64 slot = 7;
  const auto low = tx::handle_shape(key, 4);
  REQUIRE(low != nullptr && low->held == 4);
  const auto hosted = tx::Hosted::for_handle(*low);
  REQUIRE(hosted != nullptr);
  tx::handle_shows(address, key, 4, low, hosted);

  // The address alone does not match the texture.
  const auto other = tx::hold(slot, 1, view_of(tex2d(128, 128, 28, 8), address), false);
  CK(!other.keep && !other.making && !other.found.ok() && other.found.miss == tx::Miss::Other);
  CK(tx::detail::sizes().held == 0);

  // The texture matches, but this view dimension has no mip levels to move.
  ds::View view = view_of(key, address);
  std::get<ds::Placed>(view).desc[1] = 6;
  CK(!tx::lookup(view).ok());
  CK(tx::hold(slot, 2, view, false).keep && tx::detail::sizes().held == 1);
  hosted->set_sent(1);
  CK(tx::due() == std::vector<u64>{slot});
  const auto due = tx::hold(slot, 2, view, false);
  CK(!due.keep && due.making && !due.found.ok() && due.found.miss == tx::Miss::Other);
  CK(tx::detail::sizes().held == 0 && tx::detail::sizes().shown == 0);
  const auto valid = tx::hold(slot, 3, view_of(key, address), false);
  CK(!valid.keep && valid.found.hosted == hosted && valid.found.words[4] == low->held - low->base);
  without_host();
}

TEST(gpu_texevents_same_address_replacement_preserves_slot_drain_order_and_ownership) {
  if (!with_host()) return;
  const rs::Words key = rs::placed_desc_key(tex2d(256, 256, 28, 9));
  const u64 address = ds::kMipHandle | 0x80;
  const auto shape = tx::handle_shape(key, 0);
  REQUIRE(shape != nullptr);
  const auto old = tx::Hosted::for_handle(*shape);
  const auto next = tx::Hosted::for_handle(*shape);
  REQUIRE(old && next);
  old->set_sent(1);
  tx::handle_shows(address, key, 0, shape, old);
  const auto view = view_of(key, address);
  for (const u64 slot : {11, 12, 13}) {
    CK(tx::hold(slot, 1, view, false).found.hosted == old);
  }
  const std::vector<u64> original{11, 12, 13};
  CK(tx::slots_showing(address) == original);
  next->set_sent(1);
  tx::handle_shows(address, key, 0, shape, next);
  CK(tx::hold(12, 2, view, false).found.hosted == next);
  CK(tx::hold(12, 3, view, false).found.hosted == next);
  const std::vector<u64> updated{11, 13, 12};
  CK(tx::slots_showing(address) == updated);
  tx::handle_released(address);
  auto drained = tx::take();
  REQUIRE(drained && drained->unbind.size() == 3);
  for (usize i = 0; i < updated.size(); ++i) {
    CK(drained->unbind[i].first == updated[i]);
    CK(drained->unbind[i].second == (updated[i] == 12 ? next : old));
  }
  CK(tx::slots_showing(address).empty());
  without_host();
}

TEST(gpu_texevents_a_mip_handles_entries_wait_for_their_drain) {
  if (!with_host()) return;
  const rs::Words key = rs::placed_desc_key(tex2d(256, 256, 28, 9));
  const u64 handle = ds::kMipHandle | 0x40;
  const auto low = tx::handle_shape(key, 4);
  const auto all = tx::handle_shape(key, 0);
  REQUIRE(low != nullptr && all != nullptr);
  CK(low->held == 4);
  const auto first = tx::Hosted::for_handle(*low);
  const auto second = tx::Hosted::for_handle(*all);
  const auto third = tx::Hosted::for_loaded(*all);
  REQUIRE(first != nullptr && second != nullptr && third != nullptr);
  CK(first->rest() == tx::kShaderRead && third->rest() == (tx::kShaderRead | 0x800));
  const ds::View view = view_of(key, handle);
  // The first texture is the handle's entry at once.
  tx::handle_shows(handle, key, 4, low, first);
  CK(tx::lookup(view).hosted == first && tx::detail::sizes().entries == 1);
  // Later ones wait behind it until a drain has sent them.
  tx::handle_shows(handle, key, 0, all, second);
  tx::handle_shows(handle, key, 0, all, third);
  CK(tx::lookup(view).hosted == first && tx::detail::sizes().waiting == 2);
  // The last sent passes the one before it.
  tx::handle_sent(handle, third);
  CK(tx::lookup(view).hosted == third && tx::detail::sizes().waiting == 0);
  CK(first->has_left() && second->has_left() && !third->has_left());
  tx::handle_sent(handle, second);
  CK(tx::lookup(view).hosted == third);
  // One already sent replaces the entry at once.
  first->set_sent(2);
  tx::handle_shows(handle, key, 4, low, first);
  CK(tx::lookup(view).hosted == first && third->has_left() && !first->has_left());
  tx::handle_released(handle);
  CK(tx::detail::sizes().entries == 0 && first->has_left());
  CK(tx::lookup(view).miss == tx::Miss::Creation);
  without_host();
}

TEST(gpu_texevents_cancelled_last_upload_does_not_request_a_texture_at_drain) {
  const tx::TexeventsHooks old_events = tx::texevents_hooks();
  const rs::ResourceHooks old_resources = rs::resource_hooks();
  if (!with_host()) return;
  struct Restore {
    tx::TexeventsHooks events;
    rs::ResourceHooks resources;
    ~Restore() {
      tx::detail::reset();
      tx::set_texevents_hooks(events);
      rs::set_resource_hooks(resources);
    }
  } restore{old_events, old_resources};
  const rs::Words key = rs::placed_desc_key(tex2d(64, 64, 28, 1));
  const auto shape = tx::handle_shape(key, 0);
  REQUIRE(shape != nullptr);
  const std::vector<u8> memory = title_memory(key, 9);
  REQUIRE(!memory.empty());
  const u64 address = at(memory);
  // Use a layer write so only the drain can read these bytes. No race
  // with the texture thread and no allocation before cancellation.
  auto first = tx::Hosted::for_handle(*shape);
  REQUIRE(first != nullptr);
  const std::weak_ptr<tx::Hosted> cancelled = first;
  tx::handle_shows(address, key, 0, shape, std::move(first));
  tx::ours(address, 1);
  CK(tx::detail::sizes().uploads == 1);
  tx::released(address, memory.size());
  CK(!cancelled.expired());
  tx::slot_written(7);
  auto drained = tx::take();
  REQUIRE(drained.has_value());
  CK(drained->uploads.empty() && cancelled.expired());
  CK(drained->mirrors == std::vector<u64>{7} && drained->unbind.empty());

  // Reuse the address. With another owner even a cancelled upload still
  // reaches the drain for its transition and its queued count balances.
  auto held = tx::Hosted::for_handle(*shape);
  REQUIRE(held != nullptr);
  tx::handle_shows(address, key, 0, shape, held);
  tx::ours(address, 1);
  tx::unmapped(address, memory.size());
  CK(held->queued.load() == 1 && held->has_left());
  drained = tx::take();
  REQUIRE(drained.has_value() && drained->uploads.size() == 1);
  CK(drained->uploads[0].hosted == held && drained->uploads[0].buffer() == nullptr);
  CK(held->queued.load() == 0 && !tx::take());

  // Even without another owner, keep the ordinary barrier path once
  // the resource exists.
  auto made = tx::Hosted::for_handle(*shape);
  REQUIRE(made != nullptr && made->texture(tx::Maker::Slot) != nullptr);
  tx::handle_shows(address, key, 0, shape, std::move(made));
  tx::ours(address, 1);
  tx::released(address, memory.size());
  drained = tx::take();
  REQUIRE(drained.has_value() && drained->uploads.size() == 1);
  CK(drained->uploads[0].hosted->made() != nullptr && drained->uploads[0].buffer() == nullptr);
}

TEST(gpu_texevents_upload_memory_is_cut_from_arenas) {
  if (!with_host()) return;
  const auto a = tx::upload_memory(1000);
  const auto b = tx::upload_memory(100);
  REQUIRE(a.has_value() && b.has_value());
  // (Cuts are on the placement alignment.)
  CK(a->offset == 0 && b->offset == 1024 && a->buffer.get() == b->buffer.get() && b->data == a->data + 1024);
  // A large request gets a buffer of its own.
  const auto own = tx::upload_memory(tx::kOwnUpload + 1);
  REQUIRE(own.has_value());
  CK(own->offset == 0 && own->buffer.get() != a->buffer.get());
  // A full arena is followed by another.
  const auto most = tx::upload_memory(tx::kOwnUpload);
  const auto more = tx::upload_memory(tx::kOwnUpload);
  const auto next = tx::upload_memory(tx::kOwnUpload);
  const auto last = tx::upload_memory(tx::kOwnUpload);
  REQUIRE(most.has_value() && more.has_value() && next.has_value() && last.has_value());
  CK(most->buffer.get() == a->buffer.get() && next->buffer.get() == a->buffer.get());
  CK(last->buffer.get() != a->buffer.get() && last->offset == 0);
  without_host();
}

// ---- Texture objects the title fills ----

namespace {

namespace ob = larp::gpu::object;

template <class F>
F slot_of(ob::This o, usize slot) {
  return reinterpret_cast<F>(o->table()[slot]);
}
using CreateCommitted = ob::Hresult (*)(ob::This, const rs::HeapProperties*, u32, const rs::ResourceDesc*, u32,
                                        const void*, const ob::Iid*, ob::This*);
using ReleaseFn = u32 (*)(ob::This);
constexpr rs::HeapProperties kDefaultHeap = {1, 0, 0, 1, 1};

ID3D12Device10* g_device10 = nullptr;

// The title locks the texture, writes, and unlocks it in `mode`.
void lock_cycle(ob::This texture, std::optional<u8> mode) {
  tx::object_mapped(texture);
  tx::unlocking(mode);
  tx::object_unmapped(texture);
  tx::unlocking(std::nullopt);
}

}  // namespace

TEST(gpu_texevents_a_texture_object_goes_up_at_the_titles_statements) {
  if (!with_host()) return;
  if (g_device10 == nullptr &&
      FAILED(g_device->QueryInterface(__uuidof(ID3D12Device10), reinterpret_cast<void**>(&g_device10)))) {
    std::printf("  (no ID3D12Device10: texture objects not tested)\n");
    without_host();
    return;
  }
  const ds::DescriptorHooks descriptor_before = ds::descriptor_hooks();
  const ds::host::HostHooks slots_before = ds::host::host_hooks();
  rs::ResourceHooks resource = rs::resource_hooks();
  resource.host_device10 = [] { return g_device10; };
  // (A slot waits for the texture: its host copy is made at the title's statement.)
  resource.descriptor_waits = [](usize) { return true; };
  rs::set_resource_hooks(resource);
  tx::install();
  CK(rs::resource_hooks().texevents_object_made != nullptr && ds::descriptor_hooks().texevents_placed != nullptr);
  CK(ds::host::host_hooks().texevents_hold != nullptr && ds::host::host_hooks().texevents_lookup != nullptr);

  const ob::This dev = gpu::device::device();
  rs::ResourceDesc d{};
  d.dimension = gpu::formats::kTexture2d;
  d.width = 64;
  d.height = 64;
  d.depth_or_array_size = 1;
  d.mip_levels = 3;
  d.format = 28;
  d.sample_count = 1;
  ob::This texture = nullptr;
  REQUIRE(slot_of<CreateCommitted>(dev, 27)(dev, &kDefaultHeap, 0, &d, 0x400, nullptr, &rs::kResourceIids[0], &texture) ==
          ob::kOk);
  REQUIRE(texture != nullptr);
  const auto memory = rs::texture_memory(texture);
  REQUIRE(memory.has_value() && memory->first != nullptr);
  const auto layout = rs::texture_layout(memory->second);
  REQUIRE(layout.has_value() && !layout->planes.empty());
  const tex::Layout& plane = layout->planes.front().layout;
  u8* const bytes = const_cast<u8*>(memory->first);
  for (usize i = 0; i < plane.size; ++i) bytes[i] = static_cast<u8>((i * 13) ^ (i >> 7));
  CK(!tx::object_told(texture) && !rs::host_copy_made(texture) && tx::take_objects().empty());

  // A read lock states nothing.
  lock_cycle(texture, u8{1});
  CK(!tx::object_told(texture) && tx::take_objects().empty() && tx::detail::object_sizes().open == 0);
  // A lock that may write: the title stated its memory, its host copy is made and filled.
  lock_cycle(texture, u8{2});
  CK(tx::object_told(texture));
  const auto host = rs::host_copy_made(texture);
  REQUIRE(host != nullptr);
  std::vector<tx::ObjectUpload> uploads = tx::take_objects();
  REQUIRE(uploads.size() == 1);
  CK(uploads[0].host == host && uploads[0].buffer && uploads[0].copies.size() == 3 && host->fed());
  REQUIRE(g_uploads.contains(uploads[0].buffer.get()));
  // Every level's rows, detiled.
  bool same = true;
  for (u32 level = 0; level < 3; ++level) {
    const auto& [sub, footprint] = uploads[0].copies[level];
    same = same && sub == level && footprint.width == (64u >> level);
    std::vector<u8> want(static_cast<usize>(footprint.row_pitch) * footprint.height);
    same = same && plane.detile(std::span<const u8>(bytes, plane.size), level, 0, want, footprint.row_pitch, want.size())
                       .has_value();
    const u8* const got = g_uploads[uploads[0].buffer.get()] + footprint.offset;
    for (usize row = 0; row < footprint.height; ++row)
      same = same && std::memcmp(got + row * footprint.row_pitch, want.data() + row * footprint.row_pitch,
                                 usize{footprint.width} * 4) == 0;
  }
  CK(same);
  CK(tx::detail::object_sizes().filled == 1 && tx::detail::object_sizes().fed == 1);
  // Each later one uploads it again; an unmap with no lock mode too.
  lock_cycle(texture, u8{2});
  lock_cycle(texture, std::nullopt);
  uploads = tx::take_objects();
  CK(uploads.size() == 2 && uploads[0].host == host && uploads[1].copies.size() == 3);
  // Mapped twice with unstated inner unmaps: debounced until submission (take_objects), coalescing into one upload.
  tx::object_mapped(texture);
  tx::object_mapped(texture);
  tx::unlocking(std::nullopt);
  tx::object_unmapped(texture);
  tx::object_mapped(texture);
  tx::object_unmapped(texture);
  CK(tx::take_objects().size() == 1 && tx::detail::object_sizes().open == 1);
  CK(tx::take_objects().empty() && tx::detail::object_sizes().open == 1);
  tx::unlocking(u8{1});
  tx::object_unmapped(texture);
  tx::unlocking(std::nullopt);
  CK(tx::take_objects().empty() && tx::detail::object_sizes().open == 0);
  // Mapped twice with an explicit write lock: flushes immediately without duplicating on outer read unmap.
  tx::object_mapped(texture);
  tx::object_mapped(texture);
  tx::unlocking(u8{2});
  tx::object_unmapped(texture);
  CK(tx::take_objects().size() == 1 && tx::detail::object_sizes().open == 1);
  tx::unlocking(u8{1});
  tx::object_unmapped(texture);
  tx::unlocking(std::nullopt);
  CK(tx::take_objects().empty() && tx::detail::object_sizes().open == 0);
  // 1-mip 64x64 2D dynamic atlas: nested map + unstated unmap flushes immediately.
  rs::ResourceDesc atlas_desc = d;
  atlas_desc.mip_levels = 1;
  ob::This atlas = nullptr;
  REQUIRE(slot_of<CreateCommitted>(dev, 27)(dev, &kDefaultHeap, 0, &atlas_desc, 0x400, nullptr,
                                            &rs::kResourceIids[0], &atlas) == ob::kOk);
  REQUIRE(atlas != nullptr);
  const auto atlas_mem = rs::texture_memory(atlas);
  REQUIRE(atlas_mem.has_value() && atlas_mem->first != nullptr);
  const auto atlas_layout = rs::texture_layout(atlas_mem->second);
  REQUIRE(atlas_layout.has_value() && !atlas_layout->planes.empty());
  u8* const atlas_bytes = const_cast<u8*>(atlas_mem->first);
  for (usize i = 0; i < atlas_layout->planes.front().layout.size; ++i)
    atlas_bytes[i] = static_cast<u8>((i * 7) ^ 0x5a);
  lock_cycle(atlas, u8{2});
  CK(tx::take_objects().size() == 1);
  tx::object_mapped(atlas);
  tx::object_mapped(atlas);
  tx::unlocking(std::nullopt);
  tx::object_unmapped(atlas);
  CK(tx::take_objects().size() == 1 && tx::detail::object_sizes().open == 1);
  tx::unlocking(u8{1});
  tx::object_unmapped(atlas);
  tx::unlocking(std::nullopt);
  CK(tx::take_objects().empty() && tx::detail::object_sizes().open == 0);
  CK(slot_of<ReleaseFn>(atlas, 2)(atlas) == 0);
  // Released: nothing is kept of the object.
  uploads.clear();
  CK(slot_of<ReleaseFn>(texture, 2)(texture) == 0);
  CK(tx::detail::object_sizes().fed == 0);

  ds::set_descriptor_hooks(descriptor_before);
  ds::host::set_host_hooks(slots_before);
  without_host();
}
