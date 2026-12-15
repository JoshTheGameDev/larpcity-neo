// The title's barrier groups and the layer's waits: what an entry becomes
// (barriers.rs's tests and the rules its notes give), title calls read with
// no host, and, where the host has a device with enhanced barriers, calls
// recorded into a real command list through the host's System32 d3d12.dll.
#include <windows.h>
#include <d3d12.h>

#include <array>
#include <bit>
#include <cstdio>
#include <memory>
#include <vector>

#include "check.h"
#include "larp/gpu/barriers.h"
#include "larp/gpu/device.h"
#include "larp/gpu/list.h"
#include "larp/gpu/resource.h"
#include "larp/gpu/texevents.h"

using namespace larp;
namespace ob = larp::gpu::object;
namespace rs = larp::gpu::resource;
namespace fm = larp::gpu::formats;
namespace br = larp::gpu::barriers;
namespace ls = larp::gpu::list;
using br::detail::BufferRecord;
using br::detail::Group;
using br::detail::TextureRecord;

namespace {
constexpr u32 kSyncNone = br::kSyncNone, kSyncAll = br::kSyncAll, kSyncCopy = br::kSyncCopy;
constexpr u32 kNoAccess = br::kAccessNoAccess;

const u8* bytes_of(const void* p) { return static_cast<const u8*>(p); }
Group buffers(const std::vector<BufferRecord>& records) {
  return {br::detail::kGroupBuffer, static_cast<u32>(records.size()), bytes_of(records.data())};
}
BufferRecord entry(u32 sync_before, u32 sync_after, u32 access_before, u32 access_after) {
  return {{sync_before, sync_after}, {access_before, access_after}, 0x1000, 0, ~u64{0}};
}
}  // namespace

TEST(gpu_barriers_exposure_tracks_vendor_platform_and_overrides) {
  using Mode = br::detail::ExposureMode;
  for (const bool intel : {false, true}) {
    for (const bool wine : {false, true}) {
      const auto mode = !intel ? Mode::None : (wine ? Mode::Histogram : Mode::Full);
      CHECK(br::detail::exposure_mode(intel, wine, "") == mode);
      CHECK(br::detail::exposure_mode(intel, wine, "invalid") == mode);
      CHECK(br::detail::exposure_mode(intel, wine, "  0") == Mode::None);
      CHECK(br::detail::exposure_mode(intel, wine, "1\t") == Mode::Full);
    }
  }
  const br::Global full{{D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COMPUTE_SHADING},
                        {D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_ACCESS_COMMON}};
  const br::Global histogram{{D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_SYNC_COMPUTE_SHADING},
                             {D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS}};
  CHECK(br::detail::kMeterWait == full);
  CHECK(br::detail::kHistogramWait == histogram);
}

TEST(gpu_barriers_sync_none_is_kept_only_with_no_access) {
  struct Case {
    u32 layout, access;
    bool depth_unordered;
  };
  for (const Case c : {Case{br::kLayoutShaderResource, br::kAccessShaderResource, false},
                       Case{br::kLayoutUnorderedAccess, br::kAccessUnorderedAccess, true},
                       Case{br::kLayoutCopyDest, br::kAccessCopyDest, false},
                       Case{br::kLayoutRenderTarget, br::kAccessCommon, false}}) {
    const br::Side s = br::side(c.layout, c.access, kSyncNone, c.depth_unordered);
    CHECK(s.access != kNoAccess);
    CHECK(s.sync == kSyncAll);
  }
  CHECK((br::side(br::kLayoutShaderResource, kNoAccess, kSyncNone, false) ==
         br::Side{br::kLayoutGenericRead, kNoAccess, kSyncNone}));
  CHECK((br::side(br::kLayoutUndefined, kNoAccess, kSyncNone, false) ==
         br::Side{br::kLayoutUndefined, kNoAccess, kSyncNone}));
  // ALL is never combined with other scopes.
  CHECK(br::side(br::kLayoutShaderResource, br::kAccessShaderResource, kSyncAll | kSyncCopy, false).sync == kSyncAll);
}

TEST(gpu_barriers_a_side_of_a_title_entry_on_the_host) {
  // A shader's read is also the layer's copies' read.
  CHECK((br::side(br::kLayoutShaderResource, br::kAccessShaderResource, 0x10, false) ==
         br::Side{br::kLayoutGenericRead, br::kAccessShaderResource | br::kAccessCopySource, 0x10 | kSyncCopy}));
  CHECK((br::side(br::kLayoutDirectGenericRead, 0x40, 0x20, false) == br::Side{br::kLayoutDirectGenericRead, 0x40, 0x20}));
  // The back buffer handed to the display: the common layout, any access.
  CHECK((br::side(br::kLayoutDisplayed, 0x8, 0x40, false) == br::Side{br::kLayoutCommon, br::kAccessCommon, kSyncAll}));
  // Unordered access to a depth texture is its twin's.
  CHECK((br::side(br::kLayoutUnorderedAccess, br::kAccessUnorderedAccess, 0x80, true) ==
         br::Side{br::kLayoutCommon, br::kAccessCommon, 0x80 | kSyncCopy}));
  CHECK((br::side(br::kLayoutUnorderedAccess, br::kAccessUnorderedAccess, 0x80, false) ==
         br::Side{br::kLayoutUnorderedAccess, br::kAccessUnorderedAccess, 0x80}));
  CHECK(br::made_in(br::kLayoutUndefined, false) == br::kLayoutCommon && br::made_in(6, false) == 1);
  CHECK(br::made_in(br::kLayoutUnorderedAccess, true) == br::kLayoutCommon && br::made_in(31, false) == 0);
  // Legacy states as layouts.
  CHECK(br::state_layout(0) == 0 && br::state_layout(0x4) == 2 && br::state_layout(0x8) == 3);
  CHECK(br::state_layout(0x10) == 4 && br::state_layout(0x20) == 5 && br::state_layout(0xc0) == 6);
  CHECK(br::state_layout(0x400) == 8 && br::state_layout(0x800) == 7 && br::state_layout(0x1000) == 10);
  CHECK(br::state_layout(0x2000) == 9 && br::state_layout(0x100'0000) == 11);
  CHECK(br::state_layout(0xac3) == br::kLayoutGenericRead && br::state_layout(0xe0) == br::kLayoutDirectGenericRead);
  // The accesses the layer's own uses may have with no change of layout.
  CHECK(br::detail::holds(0, br::kAccessCopyDest) && br::detail::holds(8, br::kAccessCopyDest));
  CHECK(!br::detail::holds(1, br::kAccessCopyDest) && br::detail::holds(1, br::kAccessCopySource));
  CHECK(br::detail::holds(6, br::kAccessShaderResource) && !br::detail::holds(2, br::kAccessShaderResource));
  CHECK(!br::detail::holds(0, br::kAccessCommon));
  CHECK(br::detail::written_layout(2) && br::detail::written_layout(23) && !br::detail::written_layout(1));
}

TEST(gpu_barriers_global_barriers_the_host_takes_and_the_waits) {
  using br::Global;
  // Execute-indirect is ordered by ALL or EXECUTE_INDIRECT after, with any access or the arguments'.
  CHECK(br::kFull.orders_indirect());
  CHECK((Global{{0x80, br::kSyncExecuteIndirect}, {0x10, br::kAccessIndirectArgument}}.orders_indirect()));
  CHECK(!(Global{{0x80, 0x10}, {0x10, br::kAccessIndirectArgument}}.orders_indirect()));
  CHECK(!(Global{{0x80, br::kSyncExecuteIndirect}, {0x10, 0x80}}.orders_indirect()));
  // Access pairs one layout allows; any before goes with any after alone.
  CHECK(br::kFull.global_takes());
  CHECK(!(Global{{1, 1}, {br::kAccessCommon, 0x80}}.global_takes()));
  CHECK((Global{{1, 1}, {0x80, br::kAccessCommon}}.global_takes()));
  CHECK(!(Global{{1, 1}, {kNoAccess, br::kAccessCommon}}.global_takes()));
  // To any access: from what the common layout holds and from a buffer's bits (an index buffer's), not from another
  // layout's (upstream larp #2911: a render target, depth written or read, a resolve's destination).
  CHECK((Global{{1, 1}, {0x10, br::kAccessCommon}}.global_takes()));
  CHECK((Global{{1, 1}, {0xc00, br::kAccessCommon}}.global_takes()));
  CHECK((Global{{1, 1}, {0x2, br::kAccessCommon}}.global_takes()));
  for (const u32 before : {0x8u, 0x20u, 0x40u, 0x1000u, 0x8u | 0x80u})
    CHECK(!(Global{{1, 1}, {before, br::kAccessCommon}}.global_takes()));
  {
    br::detail::Read depth;
    depth.kept.push_back(Global{{0x2, 0x1}, {0x20, br::kAccessCommon}});
    depth.host_access();
    CHECK(depth.any_access == 1 && depth.kept.size() == 1);
    CHECK((depth.kept[0] == Global{{0x2, 0x1}, {br::kAccessCommon, br::kAccessCommon}}));
  }
  CHECK(!(Global{{1, 1}, {0x80, kNoAccess}}.global_takes()));
  CHECK(!(Global{{1, 1}, {0x20, 0x80}}.global_takes()));   // depth write to shader resource: two layouts
  CHECK((Global{{1, 1}, {0x400, 0x800}}.global_takes()));   // both the common layout's
  CHECK((Global{{1, 1}, {0x10, 0x200}}.global_takes()));    // a buffer's bits have no layout
  CHECK(br::kFull.known() && (Global{{0x1000, 0x800}, {kNoAccess, 0x10000}}.known()));
  CHECK(!(Global{{0x2, 1}, {0, 0}}.known()) && !(Global{{1, 1}, {0x100, 0}}.known()));
  CHECK(!(Global{{1, 1}, {kNoAccess | 0x80, 0}}.known()));
  // The layer's own waits.
  using br::detail::wait_global;
  CHECK((wait_global(ls::Wait::ClampAfter) == Global{{0x80, 0x800}, {0x10, 0x200}}));
  CHECK((wait_global(ls::Wait::CopyBefore) == Global{{1, 0x200}, {0, 0}}));
  CHECK((wait_global(ls::Wait::CopyBetween) == Global{{0x200, 0x200}, {0x800, 0x400}}));
  CHECK((wait_global(ls::Wait::CopyAfter) == Global{{0x200, 1}, {0xc00, 0}}));
  for (const auto w : {ls::Wait::ClampAfter, ls::Wait::CopyBefore, ls::Wait::CopyBetween, ls::Wait::CopyAfter})
    CHECK(wait_global(w).global_takes() && wait_global(w).known());
  // The two barriers around a use of the layer's own.
  ID3D12Resource* const fake = reinterpret_cast<ID3D12Resource*>(usize{0x5000});
  const auto copy = br::around(fake, br::kWhole, br::kLayoutRenderTarget, br::kAccessCopySource);
  CHECK(copy[0].sync == (std::array<u32, 2>{kSyncAll, kSyncCopy}) && copy[0].access == (std::array<u32, 2>{0, 0x800}));
  CHECK(copy[0].layout == (std::array<u32, 2>{2, 7}) && copy[0].resource == fake && copy[0].sub == br::kWhole);
  CHECK(copy[1].sync == (std::array<u32, 2>{kSyncCopy, kSyncAll}) && copy[1].layout == (std::array<u32, 2>{7, 2}));
  const auto undefined = br::around(fake, {2, 0, 0, 0, 0, 0}, br::kLayoutUndefined, br::kAccessShaderResource);
  CHECK(undefined[0].sync == (std::array<u32, 2>{kSyncNone, br::kSyncAllShading}));
  CHECK(undefined[0].access == (std::array<u32, 2>{kNoAccess, 0x80}) && undefined[0].layout[1] == 6);
  CHECK(undefined[1].access == (std::array<u32, 2>{0x80, kNoAccess}) && undefined[1].flags == 0);
  CHECK(br::around(fake, br::kWhole, 0, br::kAccessCopyDest)[0].layout[1] == 8);
  // Uploading into an UNDEFINED subresource must leave it in COMMON, never back to UNDEFINED.
  const auto undef_copy = br::detail::around_copy_dest(fake, br::kWhole, br::kLayoutUndefined);
  CHECK(undef_copy[0].sync == (std::array<u32, 2>{kSyncNone, kSyncCopy}));
  CHECK(undef_copy[0].access == (std::array<u32, 2>{kNoAccess, br::kAccessCopyDest}));
  CHECK(undef_copy[0].layout == (std::array<u32, 2>{br::kLayoutUndefined, br::kLayoutCopyDest}));
  CHECK(undef_copy[1].sync == (std::array<u32, 2>{kSyncCopy, kSyncAll}));
  CHECK(undef_copy[1].access == (std::array<u32, 2>{br::kAccessCopyDest, br::kAccessCommon}));
  CHECK(undef_copy[1].layout == (std::array<u32, 2>{br::kLayoutCopyDest, br::kLayoutCommon}));
}

TEST(gpu_barriers_title_calls_are_read_with_no_host) {
  br::detail::Read read;
  // Buffer entries: kept with their four values, dropped where a sync is NONE, full where a value is unknown.
  const std::vector<BufferRecord> records = {
      entry(0x80, 0x800, 0x10, 0x200),  // kept; orders execute-indirect
      entry(0, 0x80, kNoAccess, 0x10),  // SyncBefore NONE
      entry(0x80, 0, 0x10, kNoAccess),  // SyncAfter NONE
      entry(0x2, 0x80, 0x10, 0x10),     // DRAW is not in the title's mapping
      entry(0x20, 0x10, 0x20, 0x80),    // kept; a pair no global barrier takes
  };
  const Group group = buffers(records);
  br::detail::read(1, bytes_of(&group), read);
  CHECK(read.kept.size() == 3 && read.dropped == (std::array<u32, 2>{1, 1}) && read.orders_indirect);
  CHECK(read.kept[0] == (br::Global{{0x80, 0x800}, {0x10, 0x200}}) && read.kept[1] == br::kFull);
  read.widen();
  CHECK(read.widened == 1 && read.kept[0] == (br::Global{{0x80, 0x880}, {0x10, 0x280}}));
  read.host_access();
  CHECK(read.any_access == 1);  // the depth write to a shader's read: no one layout allows both
  CHECK(read.kept[0] == (br::Global{{0x80, 0x880}, {0x10, 0x280}}) && read.kept[2] == (br::Global{{0x20, 0x10}, {0, 0}}));
  // What is not read becomes a full barrier: no groups, too many, an unknown type, a count outside 1..=1024.
  br::detail::read(1, nullptr, read);
  CHECK(read.kept == std::vector<br::Global>{br::kFull} && read.dropped == (std::array<u32, 2>{0, 0}));
  br::detail::read(257, bytes_of(&group), read);
  CHECK(read.kept == std::vector<br::Global>{br::kFull});
  const std::vector<BufferRecord> one = {entry(0x10, 0x80, 0x80, 0x80)};
  const Group odd[4] = {{7, 1, bytes_of(one.data())},
                        {br::detail::kGroupBuffer, 0, bytes_of(one.data())},
                        {br::detail::kGroupBuffer, 1025, bytes_of(one.data())},
                        {br::detail::kGroupBuffer, 1, nullptr}};
  br::detail::read(4, bytes_of(odd), read);
  CHECK(read.kept == std::vector<br::Global>(4, br::kFull) && read.orders_indirect);
  // A call of nothing, and one whose only entry orders nothing.
  br::detail::read(0, bytes_of(&group), read);
  CHECK(read.kept.empty() && !read.orders_indirect);
  // A texture entry that names no object is not passed.
  const TextureRecord nameless{{1, 1}, {0, 0}, {0, 2}, 0, br::kWhole, 0, 0};
  const Group textures{br::detail::kGroupTexture, 1, bytes_of(&nameless)};
  br::detail::read(1, bytes_of(&textures), read);
  CHECK(read.refused == 1 && read.textures.empty() && read.kept.empty());
  // With no host list behind it a call is read and nothing more.
  br::set_barriers_hooks({});
  CHECK(br::title_groups(nullptr, 1, bytes_of(&group)));
  CHECK(!br::title_groups(nullptr, 1, bytes_of(&textures)));
  // install() puts the four entries into the lists' hooks.
  const ls::ListHooks before = ls::list_hooks();
  br::install();
  const ls::ListHooks now = ls::list_hooks();
  CHECK(now.barriers_title_groups == &br::title_groups && now.barriers_title_transition == &br::title_transition);
  CHECK(now.barriers_wait == &br::wait && now.barriers_sync_wait == &br::sync_wait);
  ls::set_list_hooks(before);
}

namespace {
ID3D12Device* g_device = nullptr;
ID3D12Device10* g_device10 = nullptr;
ID3D12GraphicsCommandList7* g_list7 = nullptr;

struct Stated {
  std::shared_ptr<rs::HostTexture> copy;
  std::array<u32, 6> sub;
  u32 layout;
  bool written;
};
struct Twinned {
  bool in;
  std::shared_ptr<rs::HostTexture> copy;
  std::shared_ptr<rs::Twin> twin;
  std::array<u32, 6> sub;
};
std::vector<Stated> g_stated;
std::vector<Twinned> g_twinned;
u32 g_noted = 0;
// What the Barrier calls stood between: the order of the hooks and the list's calls is the port's to keep.
std::vector<char> g_order;

bool host_device() {
  const HMODULE module = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (module == nullptr) return false;
  using Create = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
  const auto create = reinterpret_cast<Create>(reinterpret_cast<void*>(GetProcAddress(module, "D3D12CreateDevice")));
  if (create == nullptr) return false;
  if (FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&g_device))))
    return false;
  D3D12_FEATURE_DATA_D3D12_OPTIONS12 options{};
  if (FAILED(g_device->QueryInterface(__uuidof(ID3D12Device10), reinterpret_cast<void**>(&g_device10))) ||
      FAILED(g_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options, sizeof options)) ||
      !options.EnhancedBarriersSupported) {
    if (g_device10 != nullptr) g_device10->Release();
    g_device->Release();
    g_device = nullptr;
    g_device10 = nullptr;
    return false;
  }
  return true;
}

ID3D12Resource* uav_buffer(u64 bytes) {
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  desc.Width = bytes == 0 ? 1 : bytes;
  desc.Height = 1;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  ID3D12Resource* buffer = nullptr;
  g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                    __uuidof(ID3D12Resource), reinterpret_cast<void**>(&buffer));
  return buffer;
}

rs::ResourceDesc tex2d(u64 width, u32 height, u32 format, u16 mips, u32 flags) {
  rs::ResourceDesc d{};
  d.dimension = fm::kTexture2d;
  d.width = width;
  d.height = height;
  d.depth_or_array_size = 1;
  d.mip_levels = mips;
  d.format = format;
  d.sample_count = 1;
  d.flags = flags;
  return d;
}

using CreateCommitted3 = ob::Hresult (*)(ob::This, const rs::HeapProperties*, u32, const rs::ResourceDesc1*, u32,
                                         const void*, ob::This, u32, const u32*, const ob::Iid*, ob::This*);
using Release = u32 (*)(ob::This);
constexpr rs::HeapProperties kDefault = {1, 0, 0, 1, 1};

// A title texture made in barrier layout `layout`.
ob::This title_texture(const rs::ResourceDesc& desc, u32 layout) {
  const ob::This dev = gpu::device::device();
  const rs::ResourceDesc1 d1 = rs::ResourceDesc1::from_desc(desc);
  ob::This out = nullptr;
  const auto create = std::bit_cast<CreateCommitted3>(dev->table()[127]);
  create(dev, &kDefault, 0, &d1, layout, nullptr, nullptr, 0, nullptr, &rs::kResourceIids[0], &out);
  return out;
}
u32 drop(ob::This o) { return std::bit_cast<Release>(o->table()[2])(o); }

// The stand-in host list: the one real list.
const ls::HostList* const kList = reinterpret_cast<const ls::HostList*>(usize{0x11});
}  // namespace

TEST(gpu_barriers_title_calls_recorded_by_the_host) {
  if (!host_device()) {
    std::printf("  (no host D3D12 device with enhanced barriers: barrier calls not recorded)\n");
    return;
  }
  rs::ResourceHooks hooks;
  hooks.host_device = [] { return g_device; };
  hooks.host_device10 = [] { return g_device10; };
  hooks.host_uav_buffer = &uav_buffer;
  hooks.host_retire = [](std::shared_ptr<void> object) { object.reset(); };
  rs::set_resource_hooks(hooks);

  ID3D12CommandQueue* queue = nullptr;
  D3D12_COMMAND_QUEUE_DESC queue_desc{};
  queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  REQUIRE(SUCCEEDED(g_device->CreateCommandQueue(&queue_desc, __uuidof(ID3D12CommandQueue),
                                                 reinterpret_cast<void**>(&queue))));
  ID3D12CommandAllocator* allocator = nullptr;
  REQUIRE(SUCCEEDED(g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                                     reinterpret_cast<void**>(&allocator))));
  ID3D12GraphicsCommandList* plain = nullptr;
  REQUIRE(SUCCEEDED(g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr,
                                                __uuidof(ID3D12GraphicsCommandList),
                                                reinterpret_cast<void**>(&plain))));
  REQUIRE(SUCCEEDED(plain->QueryInterface(__uuidof(ID3D12GraphicsCommandList7), reinterpret_cast<void**>(&g_list7))));

  br::BarriersHooks bh;
  bh.host_list7 = [](const ls::HostList* list) { return list == kList ? g_list7 : nullptr; };
  bh.host_list_noted_barrier = [](const ls::HostList*) {
    ++g_noted;
    g_order.push_back('n');
  };
  bh.host_list_stated = [](const ls::HostList*, const std::shared_ptr<rs::HostTexture>& copy,
                           const std::array<u32, 6>& sub, u32 layout, bool written) {
    g_stated.push_back({copy, sub, layout, written});
    g_order.push_back('s');
  };
  bh.host_list_twin_out = [](const ls::HostList*, const std::shared_ptr<rs::HostTexture>& copy,
                             const std::shared_ptr<rs::Twin>& twin, const std::array<u32, 6>& sub) {
    g_twinned.push_back({false, copy, twin, sub});
    g_order.push_back('o');
  };
  bh.host_list_twin_in = [](const ls::HostList*, const std::shared_ptr<rs::HostTexture>& copy,
                            const std::shared_ptr<rs::Twin>& twin, const std::array<u32, 6>& sub) {
    g_twinned.push_back({true, copy, twin, sub});
    g_order.push_back('i');
  };
  br::set_barriers_hooks(bh);
  g_stated.clear();
  g_twinned.clear();
  g_order.clear();
  g_noted = 0;

  // A target the title made as a copy's destination: no host copy until the first barrier names it.
  const ob::This target = title_texture(tex2d(64, 64, 28, 2, 1), br::kLayoutCopyDest);
  REQUIRE(target != nullptr);
  CHECK(rs::host_copy_made(target) == nullptr);
  // One call: the texture to a shader's read, and a buffer entry ordering execute-indirect.
  const TextureRecord to_read{{kSyncCopy, 0x10},
                              {br::kAccessCopyDest, br::kAccessShaderResource},
                              {br::kLayoutCopyDest, br::kLayoutShaderResource},
                              reinterpret_cast<usize>(target),
                              br::kWhole,
                              0,
                              0};
  const std::vector<BufferRecord> buffer_entries = {entry(0x80, 0x800, 0x10, 0x200)};
  const Group call[2] = {{br::detail::kGroupTexture, 1, bytes_of(&to_read)}, buffers(buffer_entries)};
  CHECK(br::title_groups(kList, 2, bytes_of(call)));
  const auto host = rs::host_copy_made(target);
  REQUIRE(host != nullptr);
  REQUIRE(g_stated.size() == 1);
  CHECK(g_stated[0].copy == host && g_stated[0].sub == br::kWhole && g_stated[0].layout == br::kLayoutGenericRead);
  CHECK(!g_stated[0].written && g_noted == 1 && g_order == (std::vector<char>{'s', 'n'}));
  host->stated(g_stated[0].sub, g_stated[0].layout);  // as the list does at its submission
  // A legacy transition of its second mip to a target: the texture barrier it stands for.
  br::title_transition(kList, reinterpret_cast<usize>(target), 1, 0x80, 0x4);
  REQUIRE(g_stated.size() == 2);
  CHECK(g_stated[1].sub == (std::array<u32, 6>{1, 0, 0, 0, 0, 0}) && g_stated[1].layout == br::kLayoutRenderTarget);
  CHECK(g_stated[1].written && g_noted == 1);  // no global barrier in it: nothing noted
  host->stated(g_stated[1].sub, g_stated[1].layout);
  // The layer's own read of it at a submission: only the mip in the target layout is bracketed.
  const auto [there, back] = br::bracket(*host, br::kAccessCopySource);
  REQUIRE(there.size() == 1 && back.size() == 1);
  CHECK(there[0].sub == (std::array<u32, 6>{1, 0, 0, 0, 0, 0}) && there[0].layout == (std::array<u32, 2>{2, 7}));
  CHECK(back[0].layout == (std::array<u32, 2>{7, 2}) && there[0].resource == host->texture);
  CHECK(br::bracket(*host, br::kAccessCopyDest).first.size() == 2);
  br::record_textures(plain, there);
  br::record_textures(plain, back);
  br::record_textures(plain, {});
  // The layer's waits and the title's sync.
  for (const auto w : {ls::Wait::ClampAfter, ls::Wait::CopyBefore, ls::Wait::CopyBetween, ls::Wait::CopyAfter})
    br::wait(kList, w);
  br::sync_wait(kList);
  CHECK(g_noted == 6 && br::sync_on(plain) == 0);

  // A depth texture shaders also write: entering UNORDERED_ACCESS the twin is given the depth behind the
  // barrier, leaving it the depth texture is given the twin's ahead of it; the entry's sync and access
  // also go as a global barrier, and the depth texture is taken to the common layout.
  const ob::This depth = title_texture(tex2d(128, 64, 40, 1, 2 | 4), br::kLayoutDepthStencilWrite);
  REQUIRE(depth != nullptr);
  g_order.clear();
  g_stated.clear();
  const u32 noted = g_noted;
  const TextureRecord enter{{0x20, 0x80},
                            {br::kAccessDepthStencilWrite, br::kAccessUnorderedAccess},
                            {br::kLayoutDepthStencilWrite, br::kLayoutUnorderedAccess},
                            reinterpret_cast<usize>(depth),
                            br::kWhole,
                            0,
                            0};
  const Group enters{br::detail::kGroupTexture, 1, bytes_of(&enter)};
  CHECK(!br::title_groups(kList, 1, bytes_of(&enters)));
  const rs::Made side = rs::host_side(depth);
  REQUIRE(side && side.twin != nullptr && g_stated.size() == 1 && g_twinned.size() == 1);
  CHECK(g_stated[0].copy == side.host && g_stated[0].layout == br::kLayoutCommon && g_stated[0].written);
  CHECK(g_twinned[0].in && g_twinned[0].copy == side.host && g_twinned[0].twin == side.twin);
  CHECK(g_twinned[0].sub == br::kWhole && g_noted == noted + 1);
  CHECK(g_order == (std::vector<char>{'s', 'n', 'i'}));
  side.host->stated(g_stated[0].sub, g_stated[0].layout);
  {
    const auto [cthere, cback] = br::bracket_copy_dest(*side.host);
    REQUIRE(cthere.size() == 1 && cback.size() == 1);
    CHECK(cthere[0].layout == (std::array<u32, 2>{br::kLayoutCommon, br::kLayoutCommon}));
    CHECK(cthere[0].sync == (std::array<u32, 2>{kSyncAll, kSyncCopy}));
    CHECK(cthere[0].access == (std::array<u32, 2>{br::kAccessCommon, br::kAccessCopyDest}));
    CHECK(cback[0].layout == (std::array<u32, 2>{br::kLayoutCommon, br::kLayoutCommon}));
    CHECK(cback[0].sync == (std::array<u32, 2>{kSyncCopy, kSyncAll}));
    CHECK(cback[0].access == (std::array<u32, 2>{br::kAccessCopyDest, br::kAccessCommon}));
    br::record_textures(plain, cthere);
    br::record_textures(plain, cback);
  }
  {
    const ob::This copy_tex = title_texture(tex2d(32, 32, 28, 1, 0), br::kLayoutCopyDest);
    REQUIRE(copy_tex != nullptr);
    const rs::Made copy_side = rs::host_side(copy_tex);
    REQUIRE(copy_side);
    const auto [dthere, dback] = br::bracket_copy_dest(*copy_side.host);
    REQUIRE(dthere.size() == 1 && dback.size() == 1);
    CHECK(dthere[0].layout == (std::array<u32, 2>{br::kLayoutCopyDest, br::kLayoutCopyDest}));
    CHECK(dthere[0].sync == (std::array<u32, 2>{kSyncCopy, kSyncCopy}));
    CHECK(dthere[0].access == (std::array<u32, 2>{br::kAccessCopyDest, br::kAccessCopyDest}));
    CHECK(dback[0].layout == (std::array<u32, 2>{br::kLayoutCopyDest, br::kLayoutCopyDest}));
    br::record_textures(plain, dthere);
    br::record_copy_barrier(plain);
    br::record_textures(plain, dback);
    CHECK(drop(copy_tex) == 0);
  }
  {
    // A texture tracked as UNDEFINED leaves UNDEFINED to COPY_DEST -> COMMON and updates tracked layout to COMMON.
    const ob::This undef_tex = title_texture(tex2d(32, 32, 28, 1, 0), br::kLayoutUndefined);
    REQUIRE(undef_tex != nullptr);
    const rs::Made undef_side = rs::host_side(undef_tex);
    REQUIRE(undef_side);
    undef_side.host->stated(br::kWhole, br::kLayoutUndefined);
    const auto [uthere, uback] = br::bracket_copy_dest(*undef_side.host);
    REQUIRE(uthere.size() == 1 && uback.size() == 1);
    CHECK(uthere[0].layout == (std::array<u32, 2>{br::kLayoutUndefined, br::kLayoutCopyDest}));
    CHECK(uback[0].layout == (std::array<u32, 2>{br::kLayoutCopyDest, br::kLayoutCommon}));
    const auto tracked = undef_side.host->layouts();
    REQUIRE(tracked.size() == 1);
    CHECK(tracked[0].second == br::kLayoutCommon);
    br::record_textures(plain, uthere);
    br::record_textures(plain, uback);
    const auto [cthere2, cback2] = br::bracket_copy_dest(*undef_side.host);
    REQUIRE(cthere2.size() == 1 && cback2.size() == 1);
    CHECK(cthere2[0].layout == (std::array<u32, 2>{br::kLayoutCommon, br::kLayoutCommon}));
    CHECK(cback2[0].layout == (std::array<u32, 2>{br::kLayoutCommon, br::kLayoutCommon}));
    br::record_textures(plain, cthere2);
    br::record_textures(plain, cback2);
    CHECK(drop(undef_tex) == 0);
  }
  const auto pass = br::depth_written(*side.host);
  CHECK(pass[0].layout == (std::array<u32, 2>{0, 4}) && pass[1].layout == (std::array<u32, 2>{4, 0}));
  CHECK(pass[0].resource == side.host->texture && pass[0].sub == br::kWhole);
  br::record_textures(plain, {&pass[0], 1});
  br::record_textures(plain, {&pass[1], 1});
  g_order.clear();
  const TextureRecord leave{{0x80, 0x20},
                            {br::kAccessUnorderedAccess, br::kAccessDepthStencilWrite},
                            {br::kLayoutUnorderedAccess, br::kLayoutDepthStencilWrite},
                            reinterpret_cast<usize>(depth),
                            br::kWhole,
                            0,
                            0};
  const Group leaves{br::detail::kGroupTexture, 1, bytes_of(&leave)};
  CHECK(!br::title_groups(kList, 1, bytes_of(&leaves)));
  REQUIRE(g_twinned.size() == 2 && g_stated.size() == 2);
  CHECK(!g_twinned[1].in && g_stated[1].layout == br::kLayoutDepthStencilWrite && g_stated[1].written);
  CHECK(g_order == (std::vector<char>{'s', 'o', 'n'}));
  // Within UNORDERED_ACCESS, or from no layout, nothing is held to hand over.
  const TextureRecord within{{0x80, 0x80},
                             {br::kAccessUnorderedAccess, br::kAccessUnorderedAccess},
                             {br::kLayoutUnorderedAccess, br::kLayoutUnorderedAccess},
                             reinterpret_cast<usize>(depth),
                             br::kWhole,
                             0,
                             0};
  const Group withins{br::detail::kGroupTexture, 1, bytes_of(&within)};
  // (Not recorded on the list: the depth texture is not in the common layout now.)
  br::detail::Read read;
  br::detail::read(1, bytes_of(&withins), read);
  CHECK(read.twins.empty() && read.textures.size() == 1 && read.kept.size() == 1 && read.copies.size() == 1);
  CHECK(read.textures[0].layout == (std::array<u32, 2>{0, 0}) && read.textures[0].access == (std::array<u32, 2>{0, 0}));
  read = {};

  // The host takes every call: the list closes, runs, and the device is still there.
  using Mode = br::detail::ExposureMode;
  const auto exposure = [](Mode mode, std::string_view id, u32 expected) {
    const auto before = g_noted;
    br::detail::exposure_wait(kList, mode, id);
    CHECK(g_noted == before + expected);
  };
  exposure(Mode::None, "214cae4f6e1ef745", 0);
  exposure(Mode::Histogram, "214cae4f6e1ef745", 1);
  exposure(Mode::Histogram, "e622b718b6d9b057", 0);
  exposure(Mode::Full, "214CAE4F6E1EF745", 2);
  exposure(Mode::Full, "e622b718b6d9b057", 1);
  exposure(Mode::Full, "d511f57ab09c0a90", 0);
  exposure(Mode::Full, "214cae4f6e1ef745a", 0);
  {
    // CPU-uploaded textures (filled && object_told) rewrite UNDEFINED/DISCARD barriers to COMMON without DISCARD,
    // while untold and render-target textures preserve UNDEFINED and DISCARD.
    namespace tx = larp::gpu::texevents;
    tx::detail::reset_objects();
    const ob::This cpu_tex = title_texture(tex2d(32, 32, 28, 1, 0), br::kLayoutUndefined);
    const ob::This untold_tex = title_texture(tex2d(32, 32, 28, 1, 0), br::kLayoutUndefined);
    const ob::This rt_tex = title_texture(tex2d(32, 32, 28, 1, 1), br::kLayoutUndefined);
    REQUIRE(cpu_tex != nullptr && untold_tex != nullptr && rt_tex != nullptr);

    tx::object_mapped(cpu_tex);
    tx::object_unmapped(cpu_tex);
    CHECK(tx::object_told(cpu_tex));

    tx::object_mapped(rt_tex);
    tx::unlocking(u8{2});
    tx::object_unmapped(rt_tex);
    tx::unlocking(std::nullopt);
    CHECK(tx::object_told(rt_tex));

    const auto read_undef_discard = [](ob::This tex) {
      const TextureRecord rec{{kSyncNone, 0x10},
                              {kNoAccess, br::kAccessShaderResource},
                              {br::kLayoutUndefined, br::kLayoutShaderResource},
                              reinterpret_cast<usize>(tex),
                              br::kWhole,
                              1,
                              0};
      const Group g{br::detail::kGroupTexture, 1, bytes_of(&rec)};
      br::detail::Read r;
      br::detail::read(1, bytes_of(&g), r);
      return r;
    };

    const br::detail::Read cpu_read = read_undef_discard(cpu_tex);
    REQUIRE(cpu_read.textures.size() == 1);
    CHECK(cpu_read.textures[0].layout == (std::array<u32, 2>{br::kLayoutCommon, br::kLayoutGenericRead}));
    CHECK(cpu_read.textures[0].access ==
          (std::array<u32, 2>{br::kAccessCommon, br::kAccessShaderResource | br::kAccessCopySource}));
    CHECK(cpu_read.textures[0].sync == (std::array<u32, 2>{kSyncAll, 0x10 | kSyncCopy}));
    CHECK(cpu_read.textures[0].flags == 0);

    for (const ob::This preserved : {untold_tex, rt_tex}) {
      const br::detail::Read r = read_undef_discard(preserved);
      REQUIRE(r.textures.size() == 1);
      CHECK(r.textures[0].layout == (std::array<u32, 2>{br::kLayoutUndefined, br::kLayoutGenericRead}));
      CHECK(r.textures[0].access ==
            (std::array<u32, 2>{kNoAccess, br::kAccessShaderResource | br::kAccessCopySource}));
      CHECK(r.textures[0].sync == (std::array<u32, 2>{kSyncNone, 0x10 | kSyncCopy}));
      CHECK(r.textures[0].flags == 1);
    }

    CHECK(drop(rt_tex) == 0 && drop(untold_tex) == 0 && drop(cpu_tex) == 0);
    tx::detail::reset_objects();
  }
  CHECK(SUCCEEDED(plain->Close()));
  ID3D12CommandList* const lists[1] = {plain};
  queue->ExecuteCommandLists(1, lists);
  ID3D12Fence* fence = nullptr;
  REQUIRE(SUCCEEDED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
                                          reinterpret_cast<void**>(&fence))));
  CHECK(SUCCEEDED(queue->Signal(fence, 1)));
  const HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  CHECK(SUCCEEDED(fence->SetEventOnCompletion(1, done)));
  CHECK(WaitForSingleObject(done, 10'000) == WAIT_OBJECT_0);
  CloseHandle(done);
  CHECK(g_device->GetDeviceRemovedReason() == S_OK);

  g_stated.clear();
  g_twinned.clear();
  CHECK(drop(depth) == 0 && drop(target) == 0);
  fence->Release();
  g_list7->Release();
  plain->Release();
  allocator->Release();
  queue->Release();
  br::set_barriers_hooks({});
  rs::set_resource_hooks({});
  g_device10->Release();
  g_device->Release();
  g_device = nullptr;
  g_device10 = nullptr;
  g_list7 = nullptr;
}
