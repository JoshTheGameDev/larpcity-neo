#include "larp/gpu/hostmem.h"

#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <mutex>

#include "larp/core/log.h"
#include "larp/gpu/cardmem.h"
#include "larp/gpu/heaps.h"
#include "larp/gpu/mips.h"
#include "larp/gpu/ownedslab.h"
#include "larp/gpu/resource.h"
#include "larp/gpu/system_pressure.h"
#include "larp/gpu/texheap.h"

namespace larp::gpu::hostmem {
namespace {

constexpr std::string_view kModule = "larp_gpu::hostmem";

HostmemHooks g_hooks;

// Bytes alive by pool and place: committed resources, heaps used whole,
// pieces of gpu/heaps.h's heaps (not texheap's, read at now()).
std::atomic<u64> g_bytes[kPools][2];
// gpu/heaps.h's heaps by place, and the bytes of their pieces taken.
std::atomic<u64> g_heaps[2];
std::atomic<u64> g_in_heaps[2];
// Objects that took no private data, so are not counted (said once).
std::atomic<u64> g_untagged{0};

void add(Pool pool, Place place, u64 bytes) noexcept {
  g_bytes[static_cast<usize>(pool)][static_cast<usize>(place)].fetch_add(bytes, std::memory_order_relaxed);
}

void sub(Pool pool, Place place, u64 bytes) noexcept {
  g_bytes[static_cast<usize>(pool)][static_cast<usize>(place)].fetch_sub(bytes, std::memory_order_relaxed);
}

// The key of a Tag in an object's private data.
constexpr GUID kKey = {0x2b7e41c9, 0xd305, 0x4a86, {0xb1, 0xf2, 0x6c, 0x0e, 0x93, 0xa5, 0xd7, 0x1b}};

// A counted object's pool, place and bytes: private data of the object, a
// minimal COM object whose last release takes the bytes out.
class Tag final : public IUnknown {
 public:
  Tag(Pool pool, Place place, u64 bytes) noexcept : pool_(pool), place_(place), bytes_(bytes) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
    if (out == nullptr) return E_POINTER;
    if (IsEqualGUID(iid, __uuidof(IUnknown))) {
      AddRef();
      *out = this;
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1, std::memory_order_relaxed) + 1; }
  ULONG STDMETHODCALLTYPE Release() override {
    const u32 left = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (left == 0) {
      sub(pool_, place_, bytes_);
      delete this;
    }
    return left;
  }

 private:
  ~Tag() = default;

  std::atomic<u32> refs_{1};
  Pool pool_;
  Place place_;
  u64 bytes_;
};

// Counts `bytes` at `place` into `pool` until the host destroys `object`.
void tag(ID3D12Object* object, Pool pool, Place place, u64 bytes) {
  Tag* const made = new Tag(pool, place, bytes);
  // Counted first: the host may release the tag at once on a refusal.
  add(pool, place, bytes);
  // The host takes a reference of its own and releases it when it destroys
  // the object.
  const HRESULT set = object->SetPrivateDataInterface(kKey, made);
  if (FAILED(set) && g_untagged.fetch_add(1, std::memory_order_relaxed) == 0)
    log_text(Level::Warn, kModule,
             std::format("memory account: a host object takes no private data and is not counted (said once; "
                         "counted) error={:#010x} pool={} bytes={}",
                         static_cast<u32>(set), name(pool), bytes));
  // Ours goes here; after a refusal it takes the bytes out again.
  made->Release();
}

// The title's write-combined heap's allocator object, 0 until named.
std::atomic<u64> g_title_wc_heap{0};

// The title's write-combined heap as its allocator counts it: bytes handed
// out, the heap's size, and the largest allocation made so far.
std::optional<std::array<u64, 3>> title_wc_heap_use() noexcept {
  const usize allocator = static_cast<usize>(g_title_wc_heap.load(std::memory_order_relaxed));
  if (allocator == 0) return std::nullopt;
  // A static object of the title's image: three aligned u64 fields the title
  // writes under its own lock, read here as figures for a log line.
  std::array<u64, 3> out{};
  constexpr usize kAt[3] = {88, 48, 128};
  for (usize i = 0; i < 3; ++i) out[i] = *reinterpret_cast<const volatile u64*>(allocator + kAt[i]);
  return out;
}

// How often the line is written, in milliseconds.
constexpr u64 kEvery = 30'000;

std::once_flag g_started;
std::chrono::steady_clock::time_point g_start;
// When the line was last written, in milliseconds from the start; whether
// the card's use was above its budget at the last look.
std::atomic<u64> g_written{0};
std::atomic<bool> g_over{false};

constexpr u64 mb(u64 b) noexcept { return b >> 20; }

}  // namespace

void set_hostmem_hooks(const HostmemHooks& hooks) noexcept { g_hooks = hooks; }
const HostmemHooks& hostmem_hooks() noexcept { return g_hooks; }

std::string_view name(Pool pool) noexcept {
  std::string_view key, fallback;
  switch (pool) {
    case Pool::Streamed: key = "pool.streamed", fallback = "streamed textures"; break;
    case Pool::Textures: key = "pool.textures", fallback = "texture objects"; break;
    case Pool::Copies: key = "pool.copies", fallback = "title memory copies"; break;
    case Pool::FedHeap: key = "pool.fed_heap", fallback = "fed graphics heap"; break;
    case Pool::Geometry: key = "pool.geometry", fallback = "geometry pieces"; break;
    case Pool::RayTracing: key = "pool.ray_tracing", fallback = "ray tracing"; break;
    case Pool::Bind: key = "pool.bind", fallback = "bind scratch, tables"; break;
    case Pool::FrameGen: key = "pool.frame_gen", fallback = "frame generation"; break;
    case Pool::Sharpen: key = "pool.sharpen", fallback = "sharpening"; break;
    case Pool::Upload: key = "pool.upload", fallback = "upload, staging"; break;
    case Pool::ReadBack: key = "pool.read_back", fallback = "read-backs"; break;
    case Pool::Diagnostics: key = "pool.diagnostics", fallback = "diagnostics"; break;
    case Pool::AliasPool: key = "pool.alias_pool", fallback = "alias pool, shared"; break;
  }
  if (g_hooks.i18n_lookup != nullptr)
    if (const std::string_view found = g_hooks.i18n_lookup(key); !found.empty()) return found;
  return fallback;
}

Place place_of(const D3D12_HEAP_PROPERTIES& heap) noexcept {
  return place_of(static_cast<i32>(heap.Type), static_cast<i32>(heap.MemoryPoolPreference));
}

void committed(Pool pool, const D3D12_HEAP_PROPERTIES& heap, ID3D12Resource* resource) {
  const D3D12_RESOURCE_DESC desc = resource->GetDesc();
  u64 bytes;
  if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
    constexpr u64 kStep = u64{64} << 10;
    const u64 rest = desc.Width % kStep;
    bytes = rest == 0 ? desc.Width : desc.Width + (kStep - rest);
  } else {
    ID3D12Device* const device = g_hooks.host_device != nullptr ? g_hooks.host_device() : nullptr;
    if (device == nullptr) return;
    bytes = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
  }
  tag(resource, pool, place_of(heap), bytes);
}

void heap(Pool pool, ID3D12Heap* heap) {
  const D3D12_HEAP_DESC desc = heap->GetDesc();
  tag(heap, pool, place_of(desc.Properties), desc.SizeInBytes);
}

void heap_of_pieces(Place place, u64 bytes) noexcept {
  g_heaps[static_cast<usize>(place)].fetch_add(bytes, std::memory_order_relaxed);
}

void heap_of_pieces_gone(Place place, u64 bytes) noexcept {
  g_heaps[static_cast<usize>(place)].fetch_sub(bytes, std::memory_order_relaxed);
}

void piece(Pool pool, Place place, u64 bytes) noexcept {
  add(pool, place, bytes);
  g_in_heaps[static_cast<usize>(place)].fetch_add(bytes, std::memory_order_relaxed);
}

void piece_back(Pool pool, Place place, u64 bytes) noexcept {
  sub(pool, place, bytes);
  g_in_heaps[static_cast<usize>(place)].fetch_sub(bytes, std::memory_order_relaxed);
}

u64 Account::total(Place place) const noexcept {
  u64 sum = 0;
  for (const auto& p : pools) sum += p[static_cast<usize>(place)];
  return sum + free[static_cast<usize>(place)];
}

std::vector<std::pair<Pool, u64>> Account::largest(Place place) const {
  std::vector<std::pair<Pool, u64>> out;
  for (const Pool p : kAll)
    if (const u64 b = pools[static_cast<usize>(p)][static_cast<usize>(place)]; b > 0) out.emplace_back(p, b);
  std::stable_sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
  return out;
}

namespace {
Account account(const std::array<u64, 2>* sampled) {
  Account a;
  for (usize p = 0; p < kPools; ++p)
    for (usize i = 0; i < 2; ++i) a.pools[p][i] = g_bytes[p][i].load(std::memory_order_relaxed);
  for (usize i = 0; i < 2; ++i) {
    const u64 heaps = g_heaps[i].load(std::memory_order_relaxed);
    const u64 in = g_in_heaps[i].load(std::memory_order_relaxed);
    a.free[i] = heaps > in ? heaps - in : 0;
  }
  const auto streamed = sampled ? *sampled : texheap::bytes().value_or(std::array<u64, 2>{});
  a.streamed_free = streamed[0] > streamed[1] ? streamed[0] - streamed[1] : 0;
  a.pools[static_cast<usize>(Pool::Streamed)][static_cast<usize>(Place::Card)] += streamed[1];
  a.free[static_cast<usize>(Place::Card)] += a.streamed_free;
  return a;
}

}  // namespace

Account now() { return account(nullptr); }

void title_wc_heap(usize allocator) noexcept { g_title_wc_heap.store(allocator, std::memory_order_relaxed); }

namespace detail {

u64 untagged() noexcept { return g_untagged.load(std::memory_order_relaxed); }

std::string line_text(const Account& a, std::optional<u64> kept, const std::optional<Groups>& groups, bool passed,
                      const std::optional<std::array<u64, 3>>& wc_heap, const std::optional<WcDemand>& wc_demand,
                      u64 untagged, std::string_view card_line) {
  const auto list = [&](Place place) {
    std::string out;
    for (const auto& [p, b] : a.largest(place)) {
      if (!out.empty()) out += ", ";
      if (p == Pool::Streamed && kept)
        out += std::format("{} {} (kept mip textures {})", name(p), mb(b), mb(*kept));
      else
        out += std::format("{} {}", name(p), mb(b));
    }
    return out;
  };
  const u64 card = a.total(Place::Card);
  std::string system = "the system reports no figures";
  if (groups) {
    const auto& own = (*groups)[0];
    const auto& shared = (*groups)[1];
    system = std::format(
        "the system's count: the card's own memory in use {} of a budget of {}, the PC's shared with the card in "
        "use {} of {}",
        mb(own[1]), mb(own[0]), mb(shared[1]), mb(shared[0]));
    if (kept) {
      system += std::format("; on the card and in no pool (the runtime's and the driver's, DLSS's, the swap chain, "
                            "pipelines, descriptor heaps): {}",
                            (static_cast<i64>(own[1]) - static_cast<i64>(card)) / (i64{1} << 20));
    } else {
      system += "; streamed heap counts sampled within the last second";
    }
  }
  std::string wc;
  if (wc_heap && (*wc_heap)[1] > 0) {
    std::string demand = ", committed whole";
    if (wc_demand) {
      const auto& c = wc_demand->counts;
      const auto& f = wc_demand->a_frame;
      demand = std::format(
          ", committed for it {} (at most {}), {} pages committed for an access outside an allocation, {} commits "
          "refused, {:.1f} commits ({:.3f} ms) and {:.1f} decommits ({:.3f} ms) a frame",
          mb(c[0]), mb(c[1]), c[2], c[3], f[0], f[1], f[2], f[3]);
    }
    wc = std::format("; the title's write-combined heap: {} of {} handed out, its largest allocation {}{}",
                     mb((*wc_heap)[0]), mb((*wc_heap)[1]), mb((*wc_heap)[2]), demand);
  }
  const std::string not_counted =
      untagged == 0 ? std::string() : std::format("; {} objects not counted (they took no private data)", untagged);
  return std::format(
      "the layer's memory on the host device, MB{}: on the card {}: {}; free in the layer's heaps there {} (of it in "
      "the streamed textures' heaps {}); in the PC's memory {}: {}; free in the layer's heaps there {}; {}{}{}{}",
      passed ? ", as the card's use passes its budget" : "", mb(card), list(Place::Card), mb(a.free[0]),
      mb(a.streamed_free), mb(a.total(Place::Pc)), list(Place::Pc), mb(a.free[1]), system, wc, not_counted,
      card_line);
}

}  // namespace detail

void report_pressure(const Groups& groups) {
  // Debug already has a fuller account. Skip the mip handles lock, title
  // memory reads and debug counter resets on the ordinary reporting path.
  if (log_cap() != Level::Info) return;
  static const auto start = std::chrono::steady_clock::now();
  static std::atomic<u64> next_ms{0};
  const u64 now_ms = static_cast<u64>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
  u64 next = next_ms.load(std::memory_order_relaxed);
  if (!detail::pressure_due(groups, now_ms, next)) return;
  const auto sampled = cardmem::sampled_streamed_bytes();
  if (!sampled || !next_ms.compare_exchange_strong(next, now_ms + 60'000, std::memory_order_relaxed)) return;
  log_text(Level::Info, kModule,
           detail::line_text(account(&*sampled), std::nullopt, groups, false, std::nullopt, std::nullopt,
                             detail::untagged(), {}));
}

void second() {
  const u64 retired = heaps::trim_spares();
  if (log_cap() < Level::Debug) return;
  // Piggyback on the normal sweep. The pool lock has already been released.
  if (const auto p = cardmem::detail::sampled_pressure(); p && (p->streak >= p->kSustained || retired)) {
    log_text(Level::Debug, kModule,
             std::format("system VRAM pressure: {} fresh samples, {} missing, {} consecutive over, peak {}, "
                         "{} sustained events, {} spare heap bytes retired this sweep",
                         p->samples, p->missing, p->streak, p->peak, p->events, retired));
  }
  std::call_once(g_started, [] { g_start = std::chrono::steady_clock::now(); });
  const u64 now_ms = static_cast<u64>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_start).count());
  std::optional<Groups> groups;
  if (Groups g{}; g_hooks.host_video_memory_groups != nullptr && g_hooks.host_video_memory_groups(&g)) groups = g;
  const bool over = groups && (*groups)[0][1] > (*groups)[0][0];
  const bool was_over = g_over.exchange(over, std::memory_order_relaxed);
  const bool passed = over && !was_over;
  if (!passed && now_ms < g_written.load(std::memory_order_relaxed) + kEvery) return;
  g_written.store(now_ms, std::memory_order_relaxed);
  // The kept mip textures' bytes are read under the mip handles' lock: once
  // a line, not by the panel.
  const Account a = now();
  const u64 kept = mips::kept_bytes();
  std::optional<WcDemand> demand;
  if (WcDemand d; g_hooks.wcdemand_figures != nullptr && g_hooks.wcdemand_figures(&d)) demand = d;
  log_text(Level::Debug, kModule,
           detail::line_text(a, kept, groups, passed, title_wc_heap_use(), demand, detail::untagged(),
                             cardmem::line(a, kept)));
}

void install() {
  heaps::HeapsHooks h = heaps::heaps_hooks();
  h.heap_of_pieces = [](Place place, u64 bytes) { heap_of_pieces(place, bytes); };
  h.heap_of_pieces_gone = [](Place place, u64 bytes) { heap_of_pieces_gone(place, bytes); };
  h.piece = [](heaps::Pool pool, Place place, u64 bytes) { piece(static_cast<Pool>(pool), place, bytes); };
  h.piece_back = [](heaps::Pool pool, Place place, u64 bytes) { piece_back(static_cast<Pool>(pool), place, bytes); };
  heaps::set_heaps_hooks(h);

  resource::ResourceHooks r = resource::resource_hooks();
  r.hostmem_committed = [](ID3D12Resource* resource) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    committed(Pool::Textures, heap, resource);
  };
  resource::set_resource_hooks(r);

  ownedslab::OwnedslabHooks o = ownedslab::ownedslab_hooks();
  o.hostmem_heap = [](ID3D12Heap* made) { heap(Pool::Copies, made); };
  ownedslab::set_ownedslab_hooks(o);
}

}  // namespace larp::gpu::hostmem
