#include "larp/gpu/heaps.h"

#include <windows.h>
#include <d3d12.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iterator>
#include <map>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

#include "larp/core/log.h"
#include "larp/gpu/cardmem.h"
#include "larp/gpu/object.h"
#include "larp/gpu/residency.h"

namespace larp::gpu::heaps {
namespace {

// All four pools use one size for the lifetime of the process. Reuse
// the same value for creation, empty-heap detection and accounting.
static_assert(kMost == (32ull << 20) && kHeap == 4 * kMost);

u64 block_bytes(u32 vendor = 0, u64 dedicated = 0) noexcept {
  static const u64 size = [vendor, dedicated] {
    char value[8]{};
    const DWORD n = GetEnvironmentVariableA("LARP_BUFFER_HEAP_MB", value, sizeof value);
    if (n >= sizeof value) return kHeap;
    return detail::choose_block_size(std::string_view(value, n), vendor, dedicated);
  }();
  return size;
}

// A reference to a host object, released when it goes.
template <class T>
class Com {
 public:
  Com() = default;
  // Takes over the caller's reference.
  explicit Com(T* p) noexcept : p_(p) {}
  Com(const Com& o) noexcept : p_(o.p_) {
    if (p_ != nullptr) p_->AddRef();
  }
  Com(Com&& o) noexcept : p_(std::exchange(o.p_, nullptr)) {}
  Com& operator=(Com o) noexcept {
    std::swap(p_, o.p_);
    return *this;
  }
  ~Com() {
    if (p_ != nullptr) p_->Release();
  }
  [[nodiscard]] T* get() const noexcept { return p_; }
  // Gives the reference to the caller.
  [[nodiscard]] T* detach() noexcept { return std::exchange(p_, nullptr); }

 private:
  T* p_ = nullptr;
};

struct Heap {
  Com<ID3D12Heap> heap;
  // Free pieces: offset to length, none touching another.
  std::map<u64, u64> free;
  // Their bytes.
  u64 free_bytes = 0;
  bool sampled_empty = false;

  [[nodiscard]] bool empty() const noexcept { return free_bytes == block_bytes(); }
};

struct PoolTable {
  std::condition_variable installed;
  u64 growing = 0;
  // By number; none: released, the number free for the next heap made.
  std::vector<std::optional<Heap>> heaps;
  // Said once: no more heaps of this kind can be made.
  bool refused = false;
};

struct Pools {
  std::mutex mu;
  PoolTable pools[4];
};
// Never destroyed: pieces come back from the host's threads until the end.
Pools& pools() {
  static Pools* const p = new Pools;
  return *p;
}

// Buffers placed, buffers given back, legacy lost-piece count, heaps released.
std::atomic<u64> g_count[4];

std::atomic<void (*)(const char*, u64, const std::source_location&)> g_made_at{nullptr};
std::atomic<void (*)(Place, u64)> g_heap_of_pieces{nullptr}, g_heap_of_pieces_gone{nullptr};
std::atomic<void (*)(Pool, Place, u64)> g_piece{nullptr}, g_piece_back{nullptr};
std::atomic<detail::MakeHeap> g_make_heap{nullptr};

// Where a kind's heaps lie, for hostmem.
Place place_of(Kind kind) noexcept { return kind == Kind::Card ? Place::Card : Place::Pc; }

void count_piece(Pool pool, Place place, u64 bytes) {
  if (const auto f = g_piece.load(std::memory_order_acquire)) f(pool, place, bytes);
}
void count_piece_back(Pool pool, Place place, u64 bytes) {
  if (const auto f = g_piece_back.load(std::memory_order_acquire)) f(pool, place, bytes);
}

ID3D12Heap* make_heap(ID3D12Device* device, Kind kind) {
  if (const auto make = g_make_heap.load(std::memory_order_acquire)) return make(device, kind);
  D3D12_HEAP_DESC desc{};
  desc.SizeInBytes = block_bytes();
  switch (kind) {
    case Kind::Card: desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT; break;
    case Kind::Upload: desc.Properties.Type = D3D12_HEAP_TYPE_UPLOAD; break;
    case Kind::ReadBack: desc.Properties.Type = D3D12_HEAP_TYPE_READBACK; break;
    case Kind::Shared:
      desc.Properties.Type = D3D12_HEAP_TYPE_CUSTOM;
      desc.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
      desc.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
      break;
  }
  desc.Alignment = 0;
  desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
  ID3D12Heap* heap = nullptr;
  const HRESULT made = device->CreateHeap(&desc, __uuidof(ID3D12Heap), reinterpret_cast<void**>(&heap));
  if (FAILED(made)) {
    if (heap != nullptr) heap->Release();
    return nullptr;
  }
  return heap;
}

struct Took {
  Com<ID3D12Heap> heap;
  usize number;
  u64 at;
};

enum class GrowthPolicy { Normal, Optional };

// A piece of `len` bytes of a heap of `kind`: the heap, its number and the
// offset. Taken from the fullest heap with a free piece that long, first fit
// within it; a heap is made when none has room.
//
// The lock protects the table only: the heap is made with no lock held, so
// that creation never holds up a buffer the host gives back (put_back)
// or another take that finds room. The made heap
// is then installed under the lock, in a free number looked for again (one
// may have been released meanwhile), with its first piece cut from it. A heap
// is in the table only once installed, so nothing cuts from it or releases it
// before. For split heaps and uploads, let small requests reuse a pending
// allocation. A timeout keeps driver callbacks from waiting indefinitely.
// Every wakeup rechecks the table, even if the creator failed.
std::optional<Took> take(ID3D12Device* device, Kind kind, u64 len, const std::source_location& caller,
                         GrowthPolicy policy = GrowthPolicy::Normal) {
  Pools& all = pools();
  PoolTable& target = all.pools[static_cast<usize>(kind)];
  struct Growth {
    Pools& all;
    PoolTable& pool;
    bool started = false;
    ~Growth() {
      if (!started) return;
      {
        std::lock_guard lock(all.mu);
        pool.growing = 0;
      }
      pool.installed.notify_all();
    }
  } growth{all, target};
  const auto take_free_locked = [len](PoolTable& pool) -> std::optional<Took> {
    // The first of the heaps with the fewest free bytes that have room.
    bool found = false;
    u64 least = 0, at = 0, n = 0;
    usize number = 0;
    for (usize i = 0; i < pool.heaps.size(); ++i) {
      if (!pool.heaps[i]) continue;
      const Heap& h = *pool.heaps[i];
      for (const auto& [offset, length] : h.free) {
        if (length < len) continue;
        if (!found || h.free_bytes < least) {
          found = true;
          least = h.free_bytes;
          number = i;
          at = offset;
          n = length;
        }
        break;
      }
    }
    if (found) {
      Heap& h = *pool.heaps[number];
      h.sampled_empty = false;
      h.free.erase(at);
      if (n > len) h.free.emplace(at + len, n - len);
      h.free_bytes -= len;
      return Took{h.heap, number, at};
    }
    return std::nullopt;
  };
  bool waited = false;
  for (;;) {
    std::unique_lock lock(all.mu);
    PoolTable& pool = target;
    if (auto piece = take_free_locked(pool)) return piece;
    if (pool.refused) return std::nullopt;
    if (block_bytes() != kHeap || policy == GrowthPolicy::Optional) {
      if (pool.growing == 0) {
        pool.growing = len;
        growth.started = true;
      } else if (!waited && len <= block_bytes() - pool.growing) {
        waited = true;
        pool.installed.wait_for(lock, std::chrono::milliseconds(8), [&] { return pool.growing == 0; });
        continue;
      } else if (policy == GrowthPolicy::Optional) {
        return std::nullopt;
      }
    }
    break;
  }
  // Budget sampling enters other allocators. Never hold the pool lock here.
  if (policy == GrowthPolicy::Optional && !cardmem::may_grow(block_bytes())) return std::nullopt;
  Com<ID3D12Heap> heap(make_heap(device, kind));
  if (heap.get() == nullptr) {
    std::lock_guard lock(all.mu);
    PoolTable& pool = all.pools[static_cast<usize>(kind)];
    if (policy == GrowthPolicy::Normal && !pool.refused) {
      pool.refused = true;
      LARP_LOG(Warn, "gpu", "no heap for placed buffers: buffers of this kind are committed from now on",
               log_arg("kind", static_cast<usize>(kind)));
    }
    // Even on failure a piece may have come back during the call.
    return take_free_locked(pool);
  }
  if (const auto f = g_made_at.load(std::memory_order_acquire)) f("heap of placed buffers", block_bytes(), caller);
  if (const auto f = g_heap_of_pieces.load(std::memory_order_acquire)) f(place_of(kind), block_bytes());
  residency::set_heap(device, heap.get(), kind == Kind::Card ? residency::Priority::Critical : residency::Priority::Low);
  if (const auto names_on = object::object_hooks().names_on; names_on != nullptr && names_on())
    (void)heap.get()->SetName(L"a heap of placed buffers");
  Heap made;
  made.heap = heap;
  if (block_bytes() > len) made.free.emplace(len, block_bytes() - len);
  made.free_bytes = block_bytes() - len;
  std::unique_lock lock(all.mu);
  PoolTable& pool = all.pools[static_cast<usize>(kind)];
  // Another allocation may have installed a heap or a buffer may have
  // returned space during CreateHeap. Recheck under the installation lock.
  if (auto piece = take_free_locked(pool)) {
    lock.unlock();
    // Balance the new heap's charge before both of its local references go.
    if (const auto f = g_heap_of_pieces_gone.load(std::memory_order_acquire)) f(place_of(kind), block_bytes());
    g_count[3].fetch_add(1, std::memory_order_relaxed);
    return piece;
  }
  usize number = 0;
  while (number < pool.heaps.size() && pool.heaps[number]) ++number;
  if (number < pool.heaps.size())
    pool.heaps[number] = std::move(made);
  else
    pool.heaps.emplace_back(std::move(made));
  return Took{std::move(heap), number, 0};
}

// A piece free again: joined with the free pieces beside it. A heap it leaves
// empty is released unless it is its kind's spare.
void put_back(usize kind, usize heap, u64 at, u64 len) {
  std::optional<Heap> released;
  {
    Pools& all = pools();
    std::lock_guard lock(all.mu);
    PoolTable& pool = all.pools[kind];
    if (heap >= pool.heaps.size() || !pool.heaps[heap]) return;
    Heap& h = *pool.heaps[heap];
    h.free_bytes += len;
    if (auto next = h.free.lower_bound(at); next != h.free.begin()) {
      const auto before = std::prev(next);
      if (before->first + before->second == at) {
        at = before->first;
        len += before->second;
        h.free.erase(before);
      }
    }
    if (const auto after = h.free.find(at + len); after != h.free.end()) {
      len += after->second;
      h.free.erase(after);
    }
    h.free.insert_or_assign(at, len);
    if (h.empty()) {
      // Keep at most the original spare capacity across a burst.
      const u64 allowed = kHeap / block_bytes();
      u64 empty = 0;
      for (const auto& slot : pool.heaps) {
        if (slot && slot->empty() && ++empty > allowed) {
          released = std::exchange(pool.heaps[heap], std::nullopt);
          break;
        }
      }
    }
  }
  // Let go outside the lock: the host's release of the heap.
  if (released) {
    const Place place = kind == static_cast<usize>(Kind::Card) ? Place::Card : Place::Pc;
    if (const auto f = g_heap_of_pieces_gone.load(std::memory_order_acquire)) f(place, block_bytes());
    g_count[3].fetch_add(1, std::memory_order_relaxed);
    released.reset();
  }
}

// Gives a placed buffer's piece back, counted.
void give(usize kind, usize heap, u64 at, u64 len) {
  put_back(kind, heap, at, len);
  g_count[1].fetch_add(1, std::memory_order_relaxed);
}

// The piece a placed buffer lies in, given back when the host destroys the
// buffer: private data of the buffer, a minimal COM object (its first field
// the table of IUnknown's three methods). Its bytes are counted in `pool`
// (hostmem) while it is taken.
struct Methods {
  HRESULT(STDMETHODCALLTYPE* query)(void* self, const GUID* iid, void** out);
  ULONG(STDMETHODCALLTYPE* add_ref)(void* self);
  ULONG(STDMETHODCALLTYPE* release)(void* self);
};

struct Piece {
  const Methods* methods;
  std::atomic<u32> refs;
  Pool pool;
  Kind kind;
  usize heap;
  u64 at;
  u64 len;
};

ULONG STDMETHODCALLTYPE piece_add_ref(void* self) {
  return static_cast<Piece*>(self)->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}

HRESULT STDMETHODCALLTYPE piece_query(void* self, const GUID* iid, void** out) {
  if (out == nullptr) return E_POINTER;
  if (iid != nullptr && IsEqualGUID(*iid, __uuidof(IUnknown)) != 0) {
    piece_add_ref(self);
    *out = self;
    return S_OK;
  }
  *out = nullptr;
  return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE piece_release(void* self) {
  auto* const piece = static_cast<Piece*>(self);
  const u32 left = piece->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
  if (left == 0) {
    // The last reference: made by `new` in buffer.
    count_piece_back(piece->pool, place_of(piece->kind), piece->len);
    give(static_cast<usize>(piece->kind), piece->heap, piece->at, piece->len);
    delete piece;
  }
  return left;
}

constexpr Methods kMethods{&piece_query, &piece_add_ref, &piece_release};

// The key of a Piece in a buffer's private data.
constexpr GUID kKey{0x8f3a2c51, 0x6d0b, 0x4e7a, {0x9c, 0x14, 0x5b, 0x2e, 0x71, 0xd8, 0xa6, 0xf3}};

}  // namespace

u64 configure_block_size(u32 vendor, u64 dedicated) noexcept {
  return block_bytes(vendor, dedicated);
}

void set_heaps_hooks(const HeapsHooks& h) noexcept {
  g_made_at.store(h.made_at, std::memory_order_release);
  g_heap_of_pieces.store(h.heap_of_pieces, std::memory_order_release);
  g_heap_of_pieces_gone.store(h.heap_of_pieces_gone, std::memory_order_release);
  g_piece.store(h.piece, std::memory_order_release);
  g_piece_back.store(h.piece_back, std::memory_order_release);
}

HeapsHooks heaps_hooks() noexcept {
  HeapsHooks h;
  h.made_at = g_made_at.load(std::memory_order_acquire);
  h.heap_of_pieces = g_heap_of_pieces.load(std::memory_order_acquire);
  h.heap_of_pieces_gone = g_heap_of_pieces_gone.load(std::memory_order_acquire);
  h.piece = g_piece.load(std::memory_order_acquire);
  h.piece_back = g_piece_back.load(std::memory_order_acquire);
  return h;
}

static ID3D12Resource* make_buffer(ID3D12Device* device, Kind kind, Pool pool, u64 size, u32 state, u32 flags,
                                  const std::source_location& caller, GrowthPolicy policy) {
  const u64 width = size > 1 ? size : 1;
  // Reject before rounding. Otherwise the last kStep - 1 widths wrap to a zero-byte piece.
  static_assert(kMost % kStep == 0);
  if (width > kMost) return nullptr;
  const u64 rest = width % kStep;
  const u64 len = rest == 0 ? width : width + (kStep - rest);
  const std::optional<Took> took = take(device, kind, len, caller, policy);
  if (!took) return nullptr;
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  desc.Width = width;
  desc.Height = 1;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.SampleDesc.Count = 1;
  desc.SampleDesc.Quality = 0;
  desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(flags);
  ID3D12Resource* made = nullptr;
  // A heap of ours and a piece of it nothing else lies in.
  const HRESULT placed =
      device->CreatePlacedResource(took->heap.get(), took->at, &desc, static_cast<D3D12_RESOURCE_STATES>(state),
                                   nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&made));
  if (FAILED(placed) || made == nullptr) {
    if (made != nullptr) made->Release();
    // No placed buffer was counted, so this is only a range rollback.
    put_back(static_cast<usize>(kind), took->number, took->at, len);
    LARP_LOG_ONCE(Warn, "gpu", "a buffer could not be placed in a heap of ours: committed instead (said once)",
                  log_arg("error", static_cast<u32>(placed)), log_arg("size", size),
                  log_arg("kind", static_cast<usize>(kind)));
    return nullptr;
  }
  auto* const piece = new Piece{&kMethods, 1, pool, kind, took->number, took->at, len};
  // A COM object of ours, its first field its method table. The host takes a
  // reference of its own, and releases it when it destroys the buffer.
  const HRESULT attached = made->SetPrivateDataInterface(kKey, reinterpret_cast<IUnknown*>(piece));
  count_piece(pool, place_of(kind), len);
  g_count[0].fetch_add(1, std::memory_order_relaxed);
  if (FAILED(attached)) {
    // No caller has seen this buffer. Destroy it before our last reference
    // to the piece can put its bytes back into circulation.
    made->Release();
    piece_release(piece);
    LARP_LOG_ONCE(Warn, "gpu", "a placed buffer could not keep its heap allocation, trying committed storage",
                  log_arg("error", static_cast<u32>(attached)), log_arg("size", size),
                  log_arg("kind", static_cast<usize>(kind)));
    return nullptr;
  }
  piece_release(piece);
  return made;
}

ID3D12Resource* buffer(ID3D12Device* device, Kind kind, Pool pool, u64 size, u32 state, u32 flags,
                       const std::source_location& caller) {
  return make_buffer(device, kind, pool, size, state, flags, caller, GrowthPolicy::Normal);
}

ID3D12Resource* upload_copy(ID3D12Device* device, Pool pool, u64 size, const std::source_location& caller) {
  if (!size || size % kStep != 0) return nullptr;
  return make_buffer(device, Kind::Card, pool, size, D3D12_RESOURCE_STATE_COMMON,
                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, caller, GrowthPolicy::Optional);
}

Tiles::Tiles(Tiles&& o) noexcept
    : heap_(std::exchange(o.heap_, nullptr)), number_(o.number_), at_(o.at_), len_(o.len_), kind_(o.kind_),
      pool_(o.pool_) {}

Tiles& Tiles::operator=(Tiles&& o) noexcept {
  if (this != &o) {
    give_back();
    heap_ = std::exchange(o.heap_, nullptr);
    number_ = o.number_;
    at_ = o.at_;
    len_ = o.len_;
    kind_ = o.kind_;
    pool_ = o.pool_;
  }
  return *this;
}

Tiles::~Tiles() { give_back(); }

void Tiles::give_back() noexcept {
  if (heap_ == nullptr) return;
  count_piece_back(pool_, place_of(kind_), len_);
  put_back(static_cast<usize>(kind_), number_, at_, len_);
  std::exchange(heap_, nullptr)->Release();
}

std::optional<Tiles> tiles(ID3D12Device* device, Kind kind, Pool pool, u64 len) {
  if (len == 0 || len % kStep != 0 || len > kMost) return std::nullopt;
  std::optional<Took> took = take(device, kind, len, std::source_location::current());
  if (!took) return std::nullopt;
  count_piece(pool, place_of(kind), len);
  return Tiles(took->heap.detach(), took->number, took->at, len, kind, pool);
}

// Retain one empty block per kind. A take clears the mark even if
// the piece comes back before the next sample. Never release a heap or
// enter the host accounting callbacks with the allocation mutex held.
u64 trim_spares() {
  const u64 bytes = block_bytes();
  if (bytes == kHeap) return 0;
  constexpr usize max_extra = 4 * (kHeap / kMost - 1);
  std::array<Com<ID3D12Heap>, max_extra> gone;
  std::array<Place, max_extra> places{};
  usize count = 0;
  {
    Pools& all = pools();
    std::lock_guard lock(all.mu);
    for (usize k = 0; k < std::size(all.pools); ++k) {
      PoolTable& pool = all.pools[k];
      bool kept = false;
      for (auto& h : pool.heaps) {
        if (!h || !h->empty()) continue;
        if (!kept) {
          kept = true;
        } else if (h->sampled_empty && count < gone.size()) {
          places[count] = place_of(static_cast<Kind>(k));
          gone[count++] = std::move(h->heap);
          h.reset();
          continue;
        }
        h->sampled_empty = true;
      }
    }
  }
  if (!count) return 0;
  g_count[3].fetch_add(count, std::memory_order_relaxed);
  if (const auto f = g_heap_of_pieces_gone.load(std::memory_order_acquire))
    for (usize i = 0; i < count; ++i) f(places[i], bytes);
  return count * bytes;
}

std::array<u64, 5> counts() {
  u64 held = 0;
  {
    Pools& all = pools();
    std::lock_guard lock(all.mu);
    for (const PoolTable& p : all.pools)
      for (const auto& h : p.heaps) held += h ? 1 : 0;
  }
  return {g_count[0].load(std::memory_order_relaxed), g_count[1].load(std::memory_order_relaxed),
          g_count[2].load(std::memory_order_relaxed), held, g_count[3].load(std::memory_order_relaxed)};
}

namespace detail {

void set_make_heap(MakeHeap make) noexcept { g_make_heap.store(make, std::memory_order_release); }

void reset() {
  std::vector<std::optional<Heap>> gone;
  {
    Pools& all = pools();
    std::lock_guard lock(all.mu);
    for (PoolTable& p : all.pools) {
      for (auto& h : p.heaps) gone.push_back(std::move(h));
      p.heaps.clear();
      p.refused = false;
    }
  }
  gone.clear();
  for (auto& c : g_count) c.store(0, std::memory_order_relaxed);
}

}  // namespace detail

}  // namespace larp::gpu::heaps
