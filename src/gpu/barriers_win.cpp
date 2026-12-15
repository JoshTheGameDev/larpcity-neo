#include "larp/gpu/barriers.h"

#include <windows.h>
#include <d3d12.h>

#include <cstdlib>
#include <format>
#include <string>

#include "larp/core/log.h"
#include "larp/core/platform.h"
#include "larp/core/switch.h"
#include "larp/gpu/texevents.h"
#include "larp/shader/emit/emit.h"

namespace larp::gpu::barriers {
namespace {

static_assert(sizeof(Global) == sizeof(D3D12_GLOBAL_BARRIER));
static_assert(sizeof(Texture) == sizeof(D3D12_TEXTURE_BARRIER));
static_assert(sizeof(Texture) == sizeof(detail::TextureRecord));
static_assert(offsetof(Texture, resource) == offsetof(D3D12_TEXTURE_BARRIER, pResource));
static_assert(offsetof(Texture, sub) == offsetof(D3D12_TEXTURE_BARRIER, Subresources));
static_assert(offsetof(Texture, flags) == offsetof(D3D12_TEXTURE_BARRIER, Flags));

BarriersHooks g_hooks;

[[noreturn]] void fail(const std::string& what) {
  if (g_hooks.host_fail != nullptr) g_hooks.host_fail(what);
  log_text(Level::Error, "larp_gpu::barriers", what);
  std::abort();
}

ID3D12GraphicsCommandList7* list7_of(const list::HostList* host_list) {
  return g_hooks.host_list7 != nullptr ? g_hooks.host_list7(host_list) : nullptr;
}

void noted_barrier(const list::HostList* host_list) {
  if (g_hooks.host_list_noted_barrier != nullptr) g_hooks.host_list_noted_barrier(host_list);
}

// One Barrier call of the global barriers `globals` and the texture barriers
// `textures` (not both empty), a group of each kind there is.
void record(ID3D12GraphicsCommandList7* list7, std::span<const Global> globals, std::span<const Texture> textures) {
  D3D12_BARRIER_GROUP groups[2] = {};
  u32 count = 0;
  if (!globals.empty()) {
    groups[count].Type = D3D12_BARRIER_TYPE_GLOBAL;
    groups[count].NumBarriers = static_cast<u32>(globals.size());
    groups[count].pGlobalBarriers = reinterpret_cast<const D3D12_GLOBAL_BARRIER*>(globals.data());
    ++count;
  }
  if (!textures.empty()) {
    groups[count].Type = D3D12_BARRIER_TYPE_TEXTURE;
    groups[count].NumBarriers = static_cast<u32>(textures.size());
    groups[count].pTextureBarriers = reinterpret_cast<const D3D12_TEXTURE_BARRIER*>(textures.data());
    ++count;
  }
  // An open list; Global has D3D12_GLOBAL_BARRIER's layout and Texture
  // D3D12_TEXTURE_BARRIER's, the barriers outlive the call, and the textures
  // they borrow are held by the caller.
  if (list7 != nullptr) list7->Barrier(count, groups);
}

}  // namespace

void set_barriers_hooks(const BarriersHooks& hooks) noexcept { g_hooks = hooks; }
BarriersHooks barriers_hooks() noexcept { return g_hooks; }

std::pair<std::vector<Texture>, std::vector<Texture>> bracket(const resource::HostTexture& texture, u32 access) {
  std::vector<Texture> there;
  std::vector<Texture> back;
  for (const auto& [sub, layout] : texture.layouts()) {
    if (detail::holds(layout, access)) continue;
    const auto [to, from] = around(texture.texture, sub, layout, access);
    there.push_back(to);
    back.push_back(from);
  }
  return {std::move(there), std::move(back)};
}

std::pair<std::vector<Texture>, std::vector<Texture>> bracket_copy_dest(const resource::HostTexture& texture) {
  std::vector<Texture> there;
  std::vector<Texture> back;
  for (const auto& [sub, layout] : texture.layouts()) {
    const auto [to, from] = detail::around_copy_dest(texture.texture, sub, layout);
    there.push_back(to);
    back.push_back(from);
    if (layout == kLayoutUndefined) {
      // Leaving UNDEFINED to COMMON preserves uploaded texels; HostTexture is
      // heap-allocated and mutex-protected, so update its tracked layout now.
      const_cast<resource::HostTexture&>(texture).stated(sub, kLayoutCommon);
    }
  }
  return {std::move(there), std::move(back)};
}

std::array<Texture, 2> around(ID3D12Resource* texture, const std::array<u32, 6>& sub, u32 layout,
                              u32 access) noexcept {
  u32 to = kLayoutCopySource, used = kSyncCopy;
  if (access == kAccessCopyDest) {
    to = kLayoutCopyDest;
    used = kSyncCopy;
  } else if (access == kAccessShaderResource) {
    to = kLayoutShaderResource;
    used = kSyncAllShading;
  }
  // (UNDEFINED holds no access, and is left and entered with no sync.)
  const u32 sync = layout == kLayoutUndefined ? kSyncNone : kSyncAll;
  const u32 held = layout == kLayoutUndefined ? kAccessNoAccess : kAccessCommon;
  return {Texture{{sync, used}, {held, access}, {layout, to}, texture, sub, 0},
          Texture{{used, sync}, {access, held}, {to, layout}, texture, sub, 0}};
}

void record_textures(ID3D12GraphicsCommandList* list, std::span<const Texture> barriers) {
  if (barriers.empty()) return;
  ID3D12GraphicsCommandList7* list7 = nullptr;
  const HRESULT cast = list->QueryInterface(__uuidof(ID3D12GraphicsCommandList7), reinterpret_cast<void**>(&list7));
  if (FAILED(cast) || list7 == nullptr)
    fail(std::format("a host list is no ID3D12GraphicsCommandList7 ({:#010x})", static_cast<u32>(cast)));
  record(list7, {}, barriers);
  list7->Release();
}

void record_copy_barrier(ID3D12GraphicsCommandList* list) {
  if (list == nullptr) return;
  ID3D12GraphicsCommandList7* list7 = nullptr;
  const HRESULT cast = list->QueryInterface(__uuidof(ID3D12GraphicsCommandList7), reinterpret_cast<void**>(&list7));
  if (FAILED(cast) || list7 == nullptr)
    fail(std::format("a host list is no ID3D12GraphicsCommandList7 ({:#010x})", static_cast<u32>(cast)));
  const Global copy{{kSyncCopy, kSyncCopy}, {kAccessCopyDest, kAccessCopyDest}};
  record(list7, {&copy, 1}, {});
  list7->Release();
}

std::array<Texture, 2> depth_written(const resource::HostTexture& texture) noexcept {
  void* const resource = texture.texture;
  const u32 common = kLayoutCommon, write = kLayoutDepthStencilWrite;
  return {Texture{{kSyncAll, kSyncDepthStencil}, {kAccessCommon, kAccessDepthStencilWrite}, {common, write}, resource,
                  kWhole, 0},
          Texture{{kSyncDepthStencil, kSyncAll}, {kAccessDepthStencilWrite, kAccessCommon}, {write, common}, resource,
                  kWhole, 0}};
}

namespace detail {

std::array<Texture, 2> around_copy_dest(ID3D12Resource* texture, const std::array<u32, 6>& sub, u32 layout) noexcept {
  if (layout == kLayoutUndefined) {
    // Transitioning back to UNDEFINED after uploading texels allows D3D12 to
    // discard contents; leave the subresource in COMMON with full post-copy sync.
    return {Texture{{kSyncNone, kSyncCopy}, {kAccessNoAccess, kAccessCopyDest}, {kLayoutUndefined, kLayoutCopyDest},
                    texture, sub, 0},
            Texture{{kSyncCopy, kSyncAll}, {kAccessCopyDest, kAccessCommon}, {kLayoutCopyDest, kLayoutCommon},
                    texture, sub, 0}};
  }
  if (!detail::holds(layout, kAccessCopyDest)) return around(texture, sub, layout, kAccessCopyDest);
  if (layout == kLayoutCommon || layout == 18) {
    return {Texture{{kSyncAll, kSyncCopy}, {kAccessCommon, kAccessCopyDest}, {layout, layout}, texture, sub, 0},
            Texture{{kSyncCopy, kSyncAll}, {kAccessCopyDest, kAccessCommon}, {layout, layout}, texture, sub, 0}};
  }
  return {Texture{{kSyncCopy, kSyncCopy}, {kAccessCopyDest, kAccessCopyDest}, {layout, layout}, texture, sub, 0},
          Texture{{kSyncCopy, kSyncCopy}, {kAccessCopyDest, kAccessCopyDest}, {layout, layout}, texture, sub, 0}};
}

void read(u32 count, const u8* groups, Read& read) {
  read.kept.clear();
  read.dropped = {0, 0};
  read.orders_indirect = false;
  read.widened = 0;
  read.any_access = 0;
  read.textures.clear();
  read.copies.clear();
  read.says.clear();
  read.twins.clear();
  read.refused = 0;
  if (groups == nullptr || count > kMostGroups) {
    read.keep(kFull);
    return;
  }
  // The title passes `count` groups.
  const Group* const all = reinterpret_cast<const Group*>(groups);
  for (u32 g = 0; g < count; ++g) {
    const Group& group = all[g];
    if (group.records == nullptr || group.count == 0 || group.count > kMostRecords) {
      read.keep(kFull);
      continue;
    }
    switch (group.kind) {
      case kGroupBuffer: {
        // The group holds `count` buffer barriers.
        const BufferRecord* const records = reinterpret_cast<const BufferRecord*>(group.records);
        for (u32 i = 0; i < group.count; ++i) read.take(Global{records[i].sync, records[i].access});
        break;
      }
      case kGroupTexture: {
        // The group holds `count` texture barriers.
        const TextureRecord* const records = reinterpret_cast<const TextureRecord*>(group.records);
        for (u32 i = 0; i < group.count; ++i) read.texture(records[i]);
        break;
      }
      default: read.keep(kFull); break;
    }
  }
}

void Read::widen() noexcept {
  for (Global& g : kept) {
    const Global before = g;
    if ((g.sync[1] & kSyncExecuteIndirect) != 0) g.sync[1] |= kSyncComputeShading;
    if ((g.access[1] & kAccessIndirectArgument) != 0) g.access[1] |= kAccessShaderResource;
    widened += g != before ? 1u : 0u;
  }
}

void Read::host_access() noexcept {
  for (Global& g : kept)
    if (!g.global_takes()) {
      g.access = {kAccessCommon, kAccessCommon};
      any_access += 1;
    }
}

void Read::texture(const TextureRecord& r) {
  const object::This resource = reinterpret_cast<object::This>(r.resource);
  resource::Made made;
  if (resource != nullptr) made = resource::host_side(resource);
  if (!made) {
    refused += 1;
    return;
  }
  const std::shared_ptr<resource::HostTexture>& copy = made.host;
  // A texture of the layer's own (an object at a loaded handle,
  // HostTexture::rest): its uses move it.
  if (copy->rest().has_value()) return;
  const bool depth_unordered = resource::depth_and_unordered(resource) && !resource::native_depth_uav(resource);
  Side before = side(r.layout[0], r.access[0], r.sync[0], depth_unordered);
  const Side after = side(r.layout[1], r.access[1], r.sync[1], depth_unordered);
  const bool read_after = after.layout == kLayoutCommon || after.layout == kLayoutGenericRead ||
                          after.layout == kLayoutShaderResource || after.layout == kLayoutCopySource ||
                          after.layout == kLayoutDirectGenericRead;
  u32 flags = r.flags;
  if (read_after && copy->filled() && texevents::object_told(resource)) {
    // Preserve CPU-uploaded texels when the title leaves UNDEFINED or sets DISCARD
    // (valid on console UMA, destructive on discrete PC D3D12).
    if (before.layout == kLayoutUndefined) {
      before = Side{kLayoutCommon, kAccessCommon, kSyncAll};
    }
    flags &= ~u32{1};  // clear D3D12_TEXTURE_BARRIER_FLAG_DISCARD
  }
  usize at = 0;
  while (at < copies.size() && copies[at] != copy) ++at;
  if (at == copies.size()) copies.push_back(copy);
  if (made.twin != nullptr) {
    // The shaders' unordered access is the twin's, a texture the entry does
    // not name: its sync and access also as a global barrier, which orders
    // the twin's writes and reads as the entry orders the depth texture's.
    take(Global{r.sync, r.access});
    const u32 from = r.layout[0], to = r.layout[1];
    const auto unordered_or_none = [](u32 l) { return l == kLayoutUnorderedAccess || l == kLayoutUndefined; };
    if (to == kLayoutUnorderedAccess && !unordered_or_none(from))
      twins.push_back(TwinEntry{true, at, made.twin, r.sub});
    else if (from == kLayoutUnorderedAccess && !unordered_or_none(to))
      twins.push_back(TwinEntry{false, at, made.twin, r.sub});
  }
  textures.push_back(Texture{{before.sync, after.sync},
                             {before.access, after.access},
                             {before.layout, after.layout},
                             copy->texture,
                             r.sub,
                             flags});
  says.emplace_back(at, written_layout(r.layout[1]));
}

void Read::keep(Global g) {
  orders_indirect = orders_indirect || g.orders_indirect();
  kept.push_back(g);
}

void Read::take(Global g) {
  if (!g.known())
    keep(kFull);
  else if (g.sync[0] == kSyncNone)
    dropped[0] += 1;
  else if (g.sync[1] == kSyncNone)
    dropped[1] += 1;
  else
    keep(g);
}

}  // namespace detail

detail::ExposureMode detail::exposure_mode(bool intel, bool wine, std::string_view setting) noexcept {
  setting = switches::detail::trimmed(setting);
  if (setting == "0") return ExposureMode::None;
  if (setting == "1") return ExposureMode::Full;
  if (!intel) return ExposureMode::None;
  return wine ? ExposureMode::Histogram : ExposureMode::Full;
}

// LarpCity cbbd4f196 and 8c870864e, including MaxiMaster3557's wider wait.
void detail::exposure_wait(const list::HostList* host_list, ExposureMode mode, std::string_view hash) {
  if (mode == ExposureMode::None || hash.size() != 16) return;
  const auto matches = [hash](std::string_view id) {
    for (usize i = 0; i < id.size(); ++i) {
      const char c = hash[i];
      if ((c >= 'A' && c <= 'F' ? c + ('a' - 'A') : c) != id[i]) return false;
    }
    return true;
  };
  const bool sums = matches("214cae4f6e1ef745");
  const bool meter = mode == ExposureMode::Full && (sums || matches("e622b718b6d9b057"));
  if (!sums && !meter) return;
  auto* const commands = list7_of(host_list);
  const auto emit = [&](const Global& global) {
    noted_barrier(host_list);
    record(commands, {&global, 1}, {});
  };
  if (meter) emit(kMeterWait);
  if (sums) emit(kHistogramWait);
}

void exposure_wait(const list::HostList* host_list, std::string_view hash) {
  static const std::string setting = [] {
    const char* const v = std::getenv("LARP_EXPOSURE_WAIT");
    return std::string(v ? v : "");
  }();
  const bool intel = shader::emit::host_vendor() == shader::emit::HostVendor::Intel;
  if (!intel && setting.empty()) return;
  detail::exposure_wait(host_list, detail::exposure_mode(intel, thread::under_wine(), setting), hash);
}

void wait(const list::HostList* host_list, list::Wait wait) {
  noted_barrier(host_list);
  const Global global = detail::wait_global(wait);
  record(list7_of(host_list), {&global, 1}, {});
}

bool title_groups(const list::HostList* host_list, u32 count, const u8* groups) {
  thread_local detail::Read read;
  detail::read(count, groups, read);
  read.widen();
  read.host_access();
  for (usize i = 0; i < read.textures.size() && i < read.says.size(); ++i) {
    const auto& [at, says] = read.says[i];
    if (g_hooks.host_list_stated != nullptr)
      g_hooks.host_list_stated(host_list, read.copies[at], read.textures[i].sub, read.textures[i].layout[1], says);
  }
  for (const auto& t : read.twins)
    if (!t.in && g_hooks.host_list_twin_out != nullptr)
      g_hooks.host_list_twin_out(host_list, read.copies[t.at], t.twin, t.sub);
  if (!(read.kept.empty() && read.textures.empty())) {
    if (!read.kept.empty()) noted_barrier(host_list);
    record(list7_of(host_list), read.kept, read.textures);
  }
  for (const auto& t : read.twins)
    if (t.in && g_hooks.host_list_twin_in != nullptr) g_hooks.host_list_twin_in(host_list, read.copies[t.at], t.twin, t.sub);
  // (The list holds the textures from here: HostList::stated.)
  read.textures.clear();
  read.copies.clear();
  read.twins.clear();
  return read.orders_indirect;
}

void title_transition(const list::HostList* host_list, usize resource, u32 subresource, u32 before, u32 after) {
  const detail::TextureRecord record{{kSyncAll, kSyncAll},
                                     {kAccessCommon, kAccessCommon},
                                     {state_layout(before), state_layout(after)},
                                     resource,
                                     {subresource, 0, 0, 0, 0, 0},
                                     0,
                                     0};
  const detail::Group group{detail::kGroupTexture, 1, reinterpret_cast<const u8*>(&record)};
  title_groups(host_list, 1, reinterpret_cast<const u8*>(&group));
}

void sync_wait(const list::HostList* host_list) {
  noted_barrier(host_list);
  record(list7_of(host_list), {&kFull, 1}, {});
}

i32 sync_on(ID3D12GraphicsCommandList* list) {
  ID3D12GraphicsCommandList7* list7 = nullptr;
  const HRESULT cast = list->QueryInterface(__uuidof(ID3D12GraphicsCommandList7), reinterpret_cast<void**>(&list7));
  if (FAILED(cast) || list7 == nullptr) return FAILED(cast) ? static_cast<i32>(cast) : static_cast<i32>(E_NOINTERFACE);
  record(list7, {&kFull, 1}, {});
  list7->Release();
  return 0;
}

void install() noexcept {
  list::ListHooks h = list::list_hooks();
  h.barriers_title_transition = &title_transition;
  h.barriers_wait = &wait;
  h.barriers_sync_wait = &sync_wait;
  h.barriers_title_groups = &title_groups;
  list::set_list_hooks(h);
}

}  // namespace larp::gpu::barriers
