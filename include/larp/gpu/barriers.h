// The title's barrier groups and the layer's own waits on host lists (port
// of larp-gpu barriers.rs).
//
// The title records its orderings as barrier groups only (BarrierX, list's
// barrier_groups): PC D3D12_BARRIER_GROUPs of buffer and texture barriers,
// the values PC sync, access and layout constants. Each call goes to the
// host as one Barrier call: its buffer entries as global barriers, one per
// entry with its four values unchanged (those that order nothing on the
// host, SyncBefore or SyncAfter NONE, are dropped), and its texture entries
// as texture barriers on the host textures (Read::texture). A buffer
// barrier's resource has no host counterpart: a title buffer's bytes are
// served by whichever host buffer holds their address (its host copy, the
// graphics heap's one buffer, a piece's buffer), so no one host resource
// stands for it. The layer's own waits become global barriers that name
// what follows them (Wait).
//
// Textures. A title texture's host texture is in the layout the title's
// records state, subresource by subresource, at every point of the order in
// which the lists are submitted. The title makes that true by itself: it
// creates the texture with its initial layout (the host texture is made in
// it, resource's `hosted`, at its first use or at the first barrier that
// names it, so that none is recorded without it), records a barrier wherever
// a use needs another layout, and states a list's first use of a texture in
// a list of its own that it submits ahead. The layer changes no title
// texture's layout for a use that mirrors a title command (a draw's targets,
// a table's views, a copy, a clear, a resolve): the title recorded the
// layout each needs. A host texture named by enhanced barriers is named by
// no legacy ResourceBarrier (the specification allows the two on one texture
// only through the common state): a legacy transition of the title's is
// recorded as the texture barrier it stands for (title_transition), its
// other legacy barriers of a texture name no resource. The layer's own
// textures (a depth texture's twins, an object at a loaded handle,
// HostTexture::rest) keep legacy states, and an entry of the title's that
// names one is not passed.
//
// An entry is translated by itself, so the layout before one entry is the
// layout after the entry before it without the layer keeping any (side, in
// layouts.h):
// - SHADER_RESOURCE becomes GENERIC_READ, and an access SHADER_RESOURCE in a
//   read layout also has COPY_SOURCE, its sync COPY: a texture the title's
//   shaders read is one the layer's copies read too, with no barrier of the
//   layer's. A list cannot bracket such a read: it does not know the layout
//   a texture has at its start.
// - Layout 31, the back buffer handed to the display (state 22), becomes the
//   common layout with any access: the layer reads the frame from it there.
// - UNORDERED_ACCESS on a depth texture becomes the common layout with any
//   access. The host gives a depth texture no unordered access: the shaders
//   write its colour twin (resource::Twin), and the common layout holds the
//   reads and writes of the copies between the two, which stand at these
//   entries: behind one that enters the layout the depth texture is copied
//   to the twin, ahead of one that leaves it the twin to the depth texture
//   (Read::twins). The entry's sync and access are also passed as a global
//   barrier, which orders the twin's writes and reads: the texture barrier
//   does not name the twin.
// - Everything else, the subresource range and the flags, is the title's.
//
// What the layer records of its own on a title texture outside these: at a
// submission, ahead of or behind its lists (uploads, the copy back of
// written textures, the capture, the present), bracketed from and to the
// layout each subresource has there (bracket), which each list's entries are
// applied to when the list is submitted.
//
// An indirect record is ordered before its fetch by the title's barriers
// alone, passed through, wherever they stand on the one host queue, and by
// its waits for memory values, which need no barrier. The layer orders only
// what it writes itself, the clamp's scratch (Wait::ClampAfter).
//
// The host list's own state (HostList) and host::fail go through
// BarriersHooks until host.rs is ported; `install()` fills the four barrier
// entries of ListHooks. Not ported: the `diagnostics`-feature parts (the ops
// lines, Marks, the report's counts).
#pragma once

#include <array>
#include <span>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include "larp/core/base.h"
#include "larp/gpu/layouts.h"
#include "larp/gpu/list.h"
#include "larp/gpu/resource.h"

struct ID3D12GraphicsCommandList;
struct ID3D12GraphicsCommandList7;
struct ID3D12Resource;

namespace larp::gpu::barriers {

// D3D12_BARRIER_SYNC bits (NONE, ALL and COPY are in layouts.h).
inline constexpr u32 kSyncDepthStencil = 0x20;
inline constexpr u32 kSyncComputeShading = 0x80;
inline constexpr u32 kSyncExecuteIndirect = 0x800;
inline constexpr u32 kSyncAllShading = 0x1000;
// D3D12_BARRIER_ACCESS bits.
inline constexpr u32 kAccessUnorderedAccess = 0x10;
inline constexpr u32 kAccessDepthStencilWrite = 0x20;
inline constexpr u32 kAccessIndirectArgument = 0x200;
inline constexpr u32 kAccessCopyDest = 0x400;

// A texture barrier on a host texture (D3D12_TEXTURE_BARRIER's layout): sync,
// access and layout before and after, the texture (borrowed: whoever records
// the barrier holds it), the subresource range (an index with no mip count,
// all of them for 0xffffffff; or first mip, mips, first slice, slices, first
// plane, planes) and the flags (1: discard).
struct Texture {
  std::array<u32, 2> sync;
  std::array<u32, 2> access;
  std::array<u32, 2> layout;
  void* resource;
  std::array<u32, 6> sub;
  u32 flags;
};
static_assert(sizeof(Texture) == 64);

// A global barrier: sync before and after, access before and after
// (D3D12_GLOBAL_BARRIER's layout).
struct Global {
  std::array<u32, 2> sync;
  std::array<u32, 2> access;
  friend constexpr bool operator==(const Global&, const Global&) = default;

  // Whether what follows it reads indirect arguments behind it: SyncAfter
  // covers execute-indirect and AccessAfter names indirect arguments or any
  // access.
  [[nodiscard]] constexpr bool orders_indirect() const noexcept {
    return (sync[1] & (kSyncAll | kSyncExecuteIndirect)) != 0 &&
           (access[1] == kAccessCommon || (access[1] & kAccessIndirectArgument) != 0);
  }
  // Whether D3D12 takes its access pair in a global barrier. A global barrier
  // changes no texture's layout, so it "may not be used in transitions that
  // otherwise would require a layout change": the accesses a texture can be
  // given, before and after together, must be ones a single layout allows.
  // Any access before (COMMON) goes with any after alone, and NO_ACCESS is no
  // global barrier's.
  [[nodiscard]] constexpr bool global_takes() const noexcept;
  // Whether its values are in the image of the title's mappings.
  [[nodiscard]] constexpr bool known() const noexcept;
};
static_assert(sizeof(Global) == 16);

// What a group of an unknown type or an entry with a value outside the
// title's mappings becomes: everything before, everything after.
inline constexpr Global kFull = {{kSyncAll, kSyncAll}, {kAccessCommon, kAccessCommon}};

namespace detail {

// The meter reads the exposure buffer. The sum also follows unordered
// writes that clear the two histograms. Keep both waits in command order.
enum class ExposureMode : u8 { None, Histogram, Full };
inline constexpr Global kMeterWait = {{kSyncAll, kSyncComputeShading}, {kAccessCommon, kAccessCommon}};
inline constexpr Global kHistogramWait = {{kSyncComputeShading, kSyncComputeShading},
                                         {kAccessUnorderedAccess, kAccessUnorderedAccess}};
[[nodiscard]] ExposureMode exposure_mode(bool intel, bool wine, std::string_view setting) noexcept;
void exposure_wait(const list::HostList* host_list, ExposureMode mode, std::string_view hash);

// The sync bits the title's sync mapping gives: ALL, INDEX_INPUT,
// VERTEX_SHADING, PIXEL_SHADING, DEPTH_STENCIL, RENDER_TARGET,
// COMPUTE_SHADING, COPY, RESOLVE, EXECUTE_INDIRECT, ALL_SHADING.
inline constexpr u32 kSyncImage = 0x1 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40 | 0x80 | 0x200 | 0x400 | 0x800 | 0x1000;
// The access bits its access mapping gives; NO_ACCESS only alone.
inline constexpr u32 kAccessImage =
    0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40 | 0x80 | 0x200 | 0x400 | 0x800 | 0x1000 | 0x2000 | 0x10000;

// The accesses each texture layout allows, for the layouts no other contains
// (the specification's "Layout Access Compatibility", a direct queue's):
// COMMON, GENERIC_READ, RENDER_TARGET, DEPTH_STENCIL_WRITE (with
// DEPTH_STENCIL_READ), RESOLVE_DEST. The other access bits are a buffer's,
// which has no layout.
inline constexpr std::array<u32, 5> kLayouts = {0x80 | 0x400 | 0x800 | 0x10, 0x80 | 0x800 | 0x40 | 0x2000 | 0x10000,
                                                0x8, 0x20 | 0x40, 0x1000};

// The most groups a title call has (its batch holds 256), and records of one
// kind (1,024).
inline constexpr u32 kMostGroups = 256;
inline constexpr u32 kMostRecords = 1024;
inline constexpr u32 kGroupTexture = 1;
inline constexpr u32 kGroupBuffer = 2;

// D3D12_BARRIER_GROUP as the title builds it.
struct Group {
  u32 kind;
  u32 count;
  const u8* records;
};
// D3D12_BUFFER_BARRIER.
struct BufferRecord {
  std::array<u32, 2> sync;
  std::array<u32, 2> access;
  usize resource;
  u64 offset;
  u64 size;
};
// D3D12_TEXTURE_BARRIER, with its D3D12_BARRIER_SUBRESOURCE_RANGE (first
// mip, mips, first slice, slices, first plane, planes).
struct TextureRecord {
  std::array<u32, 2> sync;
  std::array<u32, 2> access;
  std::array<u32, 2> layout;
  usize resource;
  std::array<u32, 6> sub;
  u32 flags;
  u32 pad;
};
static_assert(sizeof(Group) == 16 && sizeof(BufferRecord) == 40 && sizeof(TextureRecord) == 64);

// The title layouts in which the title writes a texture (target, unordered
// access, depth write, copy and resolve destination, the direct queue's of
// these): a list whose entry takes a texture to one names it as written for
// the order between the host queues.
[[nodiscard]] constexpr bool written_layout(u32 layout) noexcept {
  return layout == 2 || layout == 3 || layout == 4 || layout == 8 || layout == 10 || layout == 20 || layout == 23;
}

// Whether a texture in host layout `layout` may be used with `access` (one of
// COPY_SOURCE, COPY_DEST, SHADER_RESOURCE) with no change of layout, by the
// specification's table of the accesses each layout is compatible with.
[[nodiscard]] constexpr bool holds(u32 layout, u32 access) noexcept {
  switch (access) {
    case kAccessShaderResource:
      return layout == 0 || layout == 1 || layout == 6 || layout == 18 || layout == 19 || layout == 21;
    case kAccessCopySource:
      return layout == 0 || layout == 1 || layout == 7 || layout == 18 || layout == 19 || layout == 22;
    case kAccessCopyDest: return layout == 0 || layout == 8 || layout == 18 || layout == 23;
    default: return false;
  }
}

// What a title call states, read.
class Read {
 public:
  // An entry that takes a depth texture with a colour twin into
  // UNORDERED_ACCESS (`in`) or out of it: the texture's place in `copies`,
  // its twin and the entry's subresource range. The twin is given what the
  // depth texture holds behind the first kind, the depth texture what the
  // twin holds ahead of the second (not where the other layout is UNDEFINED:
  // nothing is held).
  struct TwinEntry {
    bool in;
    usize at;
    std::shared_ptr<resource::Twin> twin;
    std::array<u32, 6> sub;
  };

  // Entries kept, as global barriers, in the title's order.
  std::vector<Global> kept;
  // Entries dropped: SyncBefore NONE; SyncAfter NONE (SyncBefore not).
  std::array<u32, 2> dropped{};
  // Whether a kept entry orders execute-indirect after it.
  bool orders_indirect = false;
  // Kept entries given the clamp's read (widen).
  u32 widened = 0;
  // Kept entries given any access (host_access).
  u32 any_access = 0;
  // The call's texture entries as barriers on the host textures, in the
  // title's order, and the host textures they borrow.
  std::vector<Texture> textures;
  std::vector<std::shared_ptr<resource::HostTexture>> copies;
  // What each of `textures` says of its texture to the list
  // (HostList::stated): its place in `copies`, and whether the entry goes to
  // a layout the title writes it in.
  std::vector<std::pair<usize, bool>> says;
  std::vector<TwinEntry> twins;
  // Texture entries whose texture has no host texture (the host refused
  // it): not passed.
  u32 refused = 0;

  // The kept entries that order execute-indirect after them also order the
  // clamp's read of the record, a compute shader's that stands between them
  // and the fetch: SyncAfter EXECUTE_INDIRECT gets COMPUTE_SHADING,
  // AccessAfter INDIRECT_ARGUMENT gets SHADER_RESOURCE.
  void widen() noexcept;
  // The kept entries whose access pair D3D12 refuses in a global barrier
  // keep their syncs, which order, and name any access before and after.
  void host_access() noexcept;
  // One texture entry of a group, as a barrier on the texture's host texture
  // (made now if it is not), with what it says to the list and to the
  // texture's twin.
  void texture(const TextureRecord& r);
  void keep(Global g);
  // One entry of a group: kept, dropped, or made kFull.
  void take(Global g);
};

// The groups of a title call (count, groups), read into `read` (emptied
// first). A group of an unknown type or with a record count outside 1..=1024,
// a call of more than 256 groups, and an entry with a value outside the
// title's mappings, become kFull.
void read(u32 count, const u8* groups, Read& read);

// The global barrier a wait of the layer's own is: from the accesses that
// may have written what follows reads, to the access that follows.
[[nodiscard]] constexpr Global wait_global(list::Wait wait) noexcept {
  switch (wait) {
    case list::Wait::ClampAfter:
      return {{kSyncComputeShading, kSyncExecuteIndirect}, {kAccessUnorderedAccess, kAccessIndirectArgument}};
    case list::Wait::CopyBefore: return {{kSyncAll, kSyncCopy}, {kAccessCommon, kAccessCommon}};
    case list::Wait::CopyBetween: return {{kSyncCopy, kSyncCopy}, {kAccessCopySource, kAccessCopyDest}};
    case list::Wait::CopyAfter: break;
  }
  return {{kSyncCopy, kSyncAll}, {kAccessCopySource | kAccessCopyDest, kAccessCommon}};
}

// The two barriers taking subresources `sub` of `texture` in `layout` to
// COPY_DEST and back, including same-layout sync/cache-flush barriers when
// `layout` already holds COPY_DEST (COMMON, DIRECT_QUEUE_COMMON, COPY_DEST,
// DIRECT_QUEUE_COPY_DEST). A subresource in UNDEFINED transitions to COPY_DEST
// and exits to COMMON so uploaded texels are never discarded.
[[nodiscard]] std::array<Texture, 2> around_copy_dest(ID3D12Resource* texture, const std::array<u32, 6>& sub,
                                                      u32 layout) noexcept;

}  // namespace detail

constexpr bool Global::global_takes() const noexcept {
  const u32 before = access[0], after = access[1];
  if (before == kAccessNoAccess || after == kAccessNoAccess) return false;
  if (before == kAccessCommon) return after == kAccessCommon;
  u32 all = 0;
  for (const u32 l : detail::kLayouts) all |= l;
  // To any access from texture accesses the common layout holds only: the debug layer refuses the others
  // (id 1331; upstream larp #2911).
  if (after == kAccessCommon) return (before & all & ~detail::kLayouts[0]) == 0;
  const u32 textures = (before | after) & all;
  for (const u32 l : detail::kLayouts)
    if ((textures & ~l) == 0) return true;
  return false;
}

constexpr bool Global::known() const noexcept {
  const auto access_known = [](u32 a) { return a == kAccessNoAccess || (a & ~detail::kAccessImage) == 0; };
  return (sync[0] & ~detail::kSyncImage) == 0 && (sync[1] & ~detail::kSyncImage) == 0 && access_known(access[0]) &&
         access_known(access[1]);
}

// The texture barriers that take host texture `texture` of a title texture,
// at a submission (ahead of or behind its lists: the layouts it has are those
// of the lists submitted, HostTexture::layouts), to a layout in which a list
// of the layer's may use it with `access` (COPY_SOURCE, COPY_DEST or, for a
// shader of the layer's that reads it, SHADER_RESOURCE), and those that take
// it back: none for a subresource whose layout holds the access. One in no
// layout (the title's last barrier left it UNDEFINED) is taken from and back
// to UNDEFINED with no access, as the specification asks.
[[nodiscard]] std::pair<std::vector<Texture>, std::vector<Texture>> bracket(const resource::HostTexture& texture,
                                                                           u32 access);

// Like bracket(texture, kAccessCopyDest), but emits same-layout sync/cache-flush
// barriers for subresources already in COMMON or COPY_DEST layouts so deferred
// prelude uploads synchronize with commands in the same ExecuteCommandLists batch,
// and updates any UNDEFINED subresource to COMMON after leaving UNDEFINED.
[[nodiscard]] std::pair<std::vector<Texture>, std::vector<Texture>> bracket_copy_dest(
    const resource::HostTexture& texture);

// The two barriers that take the subresources `sub` of `texture` from
// `layout` to the layout of `access` (COPY_SOURCE, COPY_DEST or
// SHADER_RESOURCE) and back.
[[nodiscard]] std::array<Texture, 2> around(ID3D12Resource* texture, const std::array<u32, 6>& sub, u32 layout,
                                            u32 access) noexcept;

// One Barrier call of the texture barriers `barriers` into `list`, a list of
// the layer's own (nothing for none).
void record_textures(ID3D12GraphicsCommandList* list, std::span<const Texture> barriers);

// Records a global COPY -> COPY (COPY_DEST -> COPY_DEST) enhanced barrier into
// `list` to order split async texture copy batches targeting the same resource.
void record_copy_barrier(ID3D12GraphicsCommandList* list);

// The barriers that take the whole of a depth texture from the common layout
// to DEPTH_STENCIL_WRITE and back: around the pass that draws a depth plane's
// twin into the plane, where an entry takes the whole texture out of
// UNORDERED_ACCESS.
[[nodiscard]] std::array<Texture, 2> depth_written(const resource::HostTexture& texture) noexcept;

// Records the wait `wait` of the layer's own into `list`: its global barrier.
void wait(const list::HostList* host_list, list::Wait wait);
// Before a direct compute dispatch, once per program even when split.
void exposure_wait(const list::HostList* host_list, std::string_view hash);

// A title call (count, groups) on `list`: read, and recorded as one Barrier
// call of its buffer entries as global barriers (those ordering
// execute-indirect widened for the clamp's read) and its texture entries as
// texture barriers (nothing when no entry is left), with the copies of depth
// textures' twins ahead of and behind it. The list is told what the entries
// say of each texture (HostList::stated). Whether an entry orders
// execute-indirect after it.
bool title_groups(const list::HostList* host_list, u32 count, const u8* groups);

// A legacy transition of the title's (ResourceBarrier) of title texture
// `resource` from state `before` to `after`, of one subresource or all
// (0xffffffff): the texture barrier between the layouts the specification
// gives the two states, with every access either holds, recorded as a title
// entry is. A title texture is driven by enhanced barriers alone.
void title_transition(const list::HostList* host_list, usize resource, u32 subresource, u32 before, u32 after);

// The title's wait for earlier work (pipeline sync 0x420) on `list`: a global
// barrier ALL / COMMON to ALL / COMMON.
void sync_wait(const list::HostList* host_list);

// The title's wait for earlier work as sync_wait records it, into `list`, a
// list of ours; the HRESULT of its query for ID3D12GraphicsCommandList7 if
// that fails (0: recorded).
i32 sync_on(ID3D12GraphicsCommandList* list);

// What the barriers ask of host.rs.
struct BarriersHooks {
  // HostList::list7 (borrowed).
  ID3D12GraphicsCommandList7* (*host_list7)(const list::HostList* host_list) = nullptr;
  // HostList::noted_barrier.
  void (*host_list_noted_barrier)(const list::HostList* host_list) = nullptr;
  // HostList::stated: an entry leaves the subresources `sub` of `copy` in
  // `layout`; `written`: a layout the title writes it in.
  void (*host_list_stated)(const list::HostList* host_list, const std::shared_ptr<resource::HostTexture>& copy,
                           const std::array<u32, 6>& sub, u32 layout, bool written) = nullptr;
  // HostList::twin_out / twin_in.
  void (*host_list_twin_out)(const list::HostList* host_list, const std::shared_ptr<resource::HostTexture>& copy,
                             const std::shared_ptr<resource::Twin>& twin, const std::array<u32, 6>& sub) = nullptr;
  void (*host_list_twin_in)(const list::HostList* host_list, const std::shared_ptr<resource::HostTexture>& copy,
                            const std::shared_ptr<resource::Twin>& twin, const std::array<u32, 6>& sub) = nullptr;
  // host::fail: ends the run on a host GPU failure (does not return).
  void (*host_fail)(std::string_view what) = nullptr;
};
void set_barriers_hooks(const BarriersHooks& hooks) noexcept;
[[nodiscard]] BarriersHooks barriers_hooks() noexcept;

// Puts title_transition, wait, sync_wait and title_groups into ListHooks.
void install() noexcept;

}  // namespace larp::gpu::barriers
