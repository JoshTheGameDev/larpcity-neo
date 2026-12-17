// More recording threads than the title's build has (port of the Rust front
// end's subrender.rs).
//
// The title records its parallel render phases on five threads, a count
// compiled into it: its per-thread data are static arrays of five (by the
// index byte in the thread's TLS block) or six (by index + flag, the render
// thread first), addressed from some four thousand instructions, and a
// setter called off those threads changes all six elements with code
// written out six times. What is done about each, before the title runs
// (the arrays first, the count last):
//
// 1. Every such array is moved to memory near the image with room behind it,
//    and every instruction that addresses it is aimed there
//    (relocate::move_data, which finds them itself and refuses on a count
//    the build's table does not give). The first elements stay as they are
//    laid out, so the title's code for its own five is unchanged.
// 2. An added thread gets an index byte the build never used
//    (game::subrender, `added`), so its elements lie in that room, and the
//    title's indexed code serves it as written.
// 3. The setters that change "all six" are detoured to a thunk that runs
//    each again for every added element (loader replay), from the first
//    start of the recording threads on.
// 4. What the title counts or encodes by thread: the count itself, the index
//    byte a thread is given, the waiter's tag in a task's budget word (the
//    thread's number, so it stays in four bits), the ranks that have a page
//    reservation, and the mask of slots its contexts take in the textures'
//    state records (a byte: eight threads at most). A record has two
//    pointers for each of five such slots; an added thread's are kept here,
//    by the record's address (track_cell).
// 5. Arrays inside objects (the particle manager's, the async queue's
//    events, the render-phase objects' viewports): the object is made longer
//    and the added elements lie behind its end, or the array is used at its
//    end. Where the title builds or rewrites an array element by element,
//    with code written out for five, the added elements are done right after
//    its last (after::call_after): the same call, or a copy of the last
//    element where the title makes them alike.
//
// Async compute is turned off by the title's own switch: each recording
// thread would have a second context for it, and the title has twelve track
// slots for all its contexts (the render thread's and five threads' two each
// are eleven).
//
// After the arrays are moved, a step that fails leaves the title's count at
// five: the moved arrays alone change nothing it does.
#include "subrender.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <expected>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>

#include "larp/core/log.h"
#include "larp/game/hooks.h"
#include "larp/loader/after.h"
#include "larp/loader/detour.h"
#include "larp/loader/relocate.h"
#include "larp/loader/replay.h"
#include "larp/loader/tls.h"
#include "loader_text.h"

extern "C" {
// subrender_thunks.asm
void larp_shadow_view_r12();
void larp_shadow_view_r15();
void larp_track_load_first();
void larp_track_store_first();
void larp_track_clear_second();
void larp_track_load_second();
void larp_track_store_second();
void larp_track_clear_first();
// Called by the thunks.
std::atomic<larp::u64>* larp_subrender_track_cell_c(larp::uptr entry, larp::uptr slot, larp::uptr kind);
larp::uptr larp_subrender_shadow_view_c(larp::uptr row, larp::uptr scaled, larp::uptr index);
}

namespace larp::app::subrender {

namespace detail {

usize element(By by, usize k, u8 index) noexcept {
  switch (by) {
    case By::Slot: return static_cast<usize>(index) + 1;
    case By::Worker: return index;
    case By::Thread:
    case By::Rank: return kBuilt + k;
  }
  return kBuilt + k;
}

std::pair<usize, usize> elements(By by, u8 highest) noexcept {
  switch (by) {
    case By::Slot: return {kBuilt + 1, static_cast<usize>(highest) + 2};
    case By::Worker: return {kBuilt, static_cast<usize>(highest) + 1};
    case By::Thread:
    case By::Rank: return {kBuilt, 16};
  }
  return {kBuilt, 16};
}

usize room(const Table& t, u8 highest) noexcept {
  const auto [built, all] = elements(t.by, highest);
  return t.len - built * t.stride + all * t.stride;
}

namespace {
constexpr usize next_multiple(usize v, usize of) noexcept { return (v + of - 1) / of * of; }
u8 highest_added(const Subrender& s) noexcept {
  u8 highest = 0;
  for (const u8 a : s.added) highest = std::max(highest, a);
  return highest;
}
}  // namespace

std::pair<std::array<ParticleArray, 3>, usize> particle_arrays(const Subrender& s) noexcept {
  const usize all = static_cast<usize>(highest_added(s)) + 1;
  usize at = s.particles.size;
  std::array<ParticleArray, 3> arrays{};
  for (usize i = 0; i < 3; ++i) {
    const usize stride = s.particles.arrays[i].v1;
    arrays[i] = {at, all * stride, s.particles.arrays[i].v2};
    at += next_multiple(all * stride, 8);
  }
  return {arrays, next_multiple(at, 16)};
}

usize async_queue_size(const Subrender& s) noexcept {
  return next_multiple(s.async_queue.events_at + (static_cast<usize>(highest_added(s)) + 2) * 8, 16);
}

// `mov byte [rax + flag], 1` as the title has it, then the index byte: the
// thread's number (sil) for the build's five, an added one's from `added`,
// which are consecutive.
std::vector<u8> index_store_stub(const Subrender& s) {
  std::vector<u8> stub(s.index_store.old.begin(), s.index_store.old.end());
  const u8 first = s.added[0];
  const auto add = [&](std::initializer_list<u8> b) { stub.insert(stub.end(), b); };
  add({0x40, 0x80, 0xFE, static_cast<u8>(kBuilt), 0x72, 0x04});       // cmp sil, 5; jb +4
  add({0x40, 0x80, 0xC6, static_cast<u8>(first - kBuilt)});           // add sil, first - 5
  add({0x40, 0x88, 0xB0});                                            // mov [rax + index], sil
  const u32 at = static_cast<u32>(s.index_at);
  add({static_cast<u8>(at), static_cast<u8>(at >> 8), static_cast<u8>(at >> 16), static_cast<u8>(at >> 24)});
  stub.push_back(0xC3);
  return stub;
}

// `movzx r10d, byte [rax + index]` as the title has it, then the thread's
// number from an added thread's index byte.
std::vector<u8> tag_stub(const Subrender& s) {
  std::vector<u8> stub(s.tag_index.old.begin(), s.tag_index.old.end());
  const u8 first = s.added[0];
  const auto add = [&](std::initializer_list<u8> b) { stub.insert(stub.end(), b); };
  add({0x41, 0x80, 0xFA, first, 0x72, 0x04});                // cmp r10b, first; jb +4
  add({0x41, 0x83, 0xEA, static_cast<u8>(first - kBuilt)});  // sub r10d, first - 5
  stub.push_back(0xC3);
  return stub;
}

std::optional<usize> asked(std::optional<std::string_view> text, usize most, bool* bad) noexcept {
  if (bad) *bad = false;
  if (!text) return most > kBuilt ? std::optional<usize>(most) : std::nullopt;
  std::string_view t = *text;
  const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; };
  while (!t.empty() && space(t.front())) t.remove_prefix(1);
  while (!t.empty() && space(t.back())) t.remove_suffix(1);
  if (!t.empty() && t.front() == '+') t.remove_prefix(1);
  bool number = !t.empty() && t.size() <= 18;
  usize n = 0;
  for (const char c : t) {
    if (c < '0' || c > '9') {
      number = false;
      break;
    }
    n = n * 10 + static_cast<usize>(c - '0');
  }
  if (number && n == kBuilt) return std::nullopt;
  if (number && n >= kBuilt + 1 && n <= most) return n;
  if (bad) *bad = true;
  return std::nullopt;
}

}  // namespace detail

namespace {

using detail::element;
using detail::elements;
using detail::kBuilt;
using game::subrender::Act;
using game::subrender::Fill;
using game::subrender::Site;
using game::subrender::Subrender;
using game::subrender::Table;

constexpr const char* kModule = "larp::subrender";

// With LARP_HOOK_FIRST_CALLS defined (a check of a new build that the hooks
// are reached; not in the Rust): the first call of each is said.
#if defined(LARP_HOOK_FIRST_CALLS)
#define LARP_FIRST_CALL(name)                               \
  do {                                                      \
    static std::atomic<bool> said{false};                   \
    if (!said.exchange(true, std::memory_order_relaxed))    \
      log_text(Level::Debug, kModule, "first call of " name); \
  } while (0)
#else
#define LARP_FIRST_CALL(name) ((void)0)
#endif

template <class... A>
void say(Level level, std::format_string<A...> fmt, A&&... a) {
  log_text(level, kModule, std::format(fmt, std::forward<A>(a)...));
}

struct Live {
  const Subrender* table = nullptr;
  uptr base = 0;
  // Where each of the table's arrays is now.
  std::vector<uptr> homes;
  // The index bytes of the threads added.
  std::span<const u8> added;

  // Calls `each` with the address of every added thread's element in every
  // row of array `i`, and of the build's last element in that row.
  template <class F>
  void added_elements(usize i, F&& each) const {
    const Table& t = table->tables[i];
    const usize built = elements(t.by, 0).first;
    for (const usize row : t.rows) {
      const uptr first = homes[i] + row;
      for (usize k = 0; k < added.size(); ++k)
        each(first + element(t.by, k, added[k]) * t.stride, first + (built - 1) * t.stride);
    }
  }
};

Live g_live_store;
std::atomic<const Live*> g_live{nullptr};

const Live* live() noexcept { return g_live.load(std::memory_order_acquire); }

using Fn4 = u64 (*)(uptr, uptr, uptr, uptr);

// The pointers a texture's state record would hold for the queue slots
// behind the build's five (two for each: `first_use_rec`, `worker_xrec`), by
// the record's address. A record's cells are never taken away: the title
// clears a record it allocates, and so are they then. So a thread may keep
// the cells it looked up (`track_cells`): they stay right.
using Cells = std::array<std::atomic<u64>, 6>;
struct alignas(64) TrackShard {
  std::shared_mutex mu;
  std::unordered_map<uptr, Cells*> map;
};
TrackShard& track_shard(uptr entry) {
  static auto* const shards = new std::array<TrackShard, detail::kShards>();
  return (*shards)[detail::spread(entry) & (detail::kShards - 1)];
}

// Record `entry`'s cells from its part of the map, made at the first look.
Cells* track_cells_shared(uptr entry) {
  TrackShard& s = track_shard(entry);
  {
    std::shared_lock lock(s.mu);
    if (const auto it = s.map.find(entry); it != s.map.end()) return it->second;
  }
  std::unique_lock lock(s.mu);
  Cells*& cells = s.map[entry];
  if (!cells) cells = new Cells{};
  return cells;
}

// The records this thread looked up, a slot for each spread of the address.
struct TrackSlot {
  uptr entry;
  Cells* cells;
};
thread_local std::unique_ptr<TrackSlot[]> t_track;

Cells* track_cells(uptr entry) {
  if (!t_track) t_track = std::make_unique<TrackSlot[]>(detail::kTrackSlots);
  TrackSlot& slot = t_track[detail::spread(entry) & (detail::kTrackSlots - 1)];
  if (slot.entry == entry && slot.cells != nullptr) return slot.cells;
  Cells* const cells = track_cells_shared(entry);
  slot = {entry, cells};
  return cells;
}

// After the title cleared a record it just allocated (`entry`).
void track_made(uptr entry, uptr) {
  LARP_FIRST_CALL("track_made");
  detail::track_cleared(entry);
}

// A view as the title keeps it: the texture at +8, the range of its last
// transition at +0x12, its descriptor at +0x18.
struct alignas(16) View {
  u8 bytes[32];
};

// An added thread's views of the shadow maps' depth targets, by the row, the
// thread and the target. A view is never taken away, so a thread may keep
// the ones it looked up (`shadow_view_of`).
using ShadowKey = std::tuple<uptr, uptr, uptr>;
struct alignas(64) ShadowShard {
  std::shared_mutex mu;
  std::map<ShadowKey, uptr> map;
};

// The view for `key` from its part of the map, made at the first look.
uptr shadow_view_shared(const ShadowKey& key, usize spread) {
  static auto* const shards = new std::array<ShadowShard, detail::kShards>();
  ShadowShard& s = (*shards)[spread & (detail::kShards - 1)];
  {
    std::shared_lock lock(s.mu);
    if (const auto it = s.map.find(key); it != s.map.end()) return it->second;
  }
  std::unique_lock lock(s.mu);
  uptr& view = s.map[key];
  if (view == 0) view = reinterpret_cast<uptr>(new View{});
  return view;
}

// The views this thread looked up, a slot for each spread of the key.
struct ShadowSlot {
  ShadowKey key;
  uptr view;
};
thread_local std::unique_ptr<ShadowSlot[]> t_shadow;

uptr shadow_view_of(uptr row, uptr thread, uptr index) {
  if (!t_shadow) t_shadow = std::make_unique<ShadowSlot[]>(detail::kShadowSlots);
  const ShadowKey key{row, thread, index};
  const usize spread = detail::spread_shadow(row, thread, index);
  ShadowSlot& slot = t_shadow[spread & (detail::kShadowSlots - 1)];
  if (slot.key == key && slot.view != 0) return slot.view;
  const uptr view = shadow_view_shared(key, spread);
  slot = {key, view};
  return view;
}

// `frame_run_render_phases` as it was.
std::atomic<uptr> g_run_phases{0};

// In place of `frame_run_render_phases(list)`, whose first call makes the
// recording threads: before that call, the added threads' elements of the
// arrays marked so become copies of the build's last one (which no thread
// has had for its own yet), their wait semaphores are made, and the setters
// start to run for them too.
u64 run_phases(uptr list, uptr b, uptr c, uptr d) {
  LARP_FIRST_CALL("run_phases");
  static std::once_flag first;
  std::call_once(first, [] {
    const Live* const l = live();
    if (!l) return;
    const Subrender& s = *l->table;
    for (usize i = 0; i < s.tables.size(); ++i) {
      const Table& t = s.tables[i];
      if (t.fill != Fill::Copy) continue;
      // Elements of an array of ours, `stride` long each; no thread has an
      // added element's index yet.
      l->added_elements(i, [&](uptr elem, uptr last) {
        std::memcpy(reinterpret_cast<void*>(elem), reinterpret_cast<const void*>(last), t.stride);
        for (const usize at : t.fix) {
          uptr* const pointer = reinterpret_cast<uptr*>(elem + at);
          const uptr value = *pointer;
          if (value >= last && value - last < t.stride) *pointer = elem + (value - last);
        }
      });
    }
    // The title's own maker of these semaphores, on its render thread; the
    // table of handles is ours, 16 long.
    const auto create = reinterpret_cast<uptr (*)(u32)>(l->base + s.semaphore_create);
    l->added_elements(s.wait_semaphores, [&](uptr elem, uptr) { *reinterpret_cast<uptr*>(elem) = create(0); });
    replay::replay_for(l->added);
  });
  // The address the detour stored, of the function's moved start.
  return reinterpret_cast<Fn4>(g_run_phases.load(std::memory_order_acquire))(list, b, c, d);
}

// The function of `reset` as it was.
std::atomic<uptr> g_reset{0};

// In place of the function that sets every element of an array to -1: the
// function, then the same for the added threads' elements.
u64 reset(uptr a, uptr b, uptr c, uptr d) {
  LARP_FIRST_CALL("reset");
  const u64 result = reinterpret_cast<Fn4>(g_reset.load(std::memory_order_acquire))(a, b, c, d);
  if (const Live* const l = live()) {
    const usize i = l->table->reset.v1;
    const usize stride = l->table->tables[i].stride;
    l->added_elements(i, [&](uptr elem, uptr) { std::memset(reinterpret_cast<void*>(elem), 0xFF, stride); });
  }
  return result;
}

i32 rel32(const std::array<u8, 5>& call) noexcept {
  u32 v = 0;
  std::memcpy(&v, call.data() + 1, 4);
  return static_cast<i32>(v);
}

// After call `k` of `built`, whose rcx was `first`: the same for each added
// thread's element, which lies as far behind the build's last as its index
// says.
void built(uptr first, uptr k) {
  LARP_FIRST_CALL("built");
  const Live* const l = live();
  if (!l) return;
  const game::subrender::Built& b = l->table->built[k];
  const usize count = elements(b.by, 0).first;
  const uptr callee = l->base + b.call.rva + 5 + static_cast<uptr>(static_cast<iptr>(rel32(b.call.bytes)));
  for (const std::ptrdiff_t row : b.rows) {
    const uptr last = first + static_cast<uptr>(row);
    for (usize n = 0; n < l->added.size(); ++n) {
      const usize e = element(b.by, n, l->added[n]);
      const uptr added = b.into ? l->homes[*b.into] + e * b.stride : last + (e - (count - 1)) * b.stride;
      // An element of an array of ours, or of an object the title allocated
      // as long as `grown` says; the function is the one the title's call
      // names, which takes the element only.
      switch (b.act) {
        case Act::Call: reinterpret_cast<uptr (*)(uptr)>(callee)(added); break;
        case Act::Copy:
          std::memcpy(reinterpret_cast<void*>(added), reinterpret_cast<const void*>(last), b.stride);
          break;
      }
    }
  }
}

// The functions that make and that refresh the slots' viewports, as they were.
std::atomic<uptr> g_viewports_create{0};
std::atomic<uptr> g_viewports_refresh{0};

// The added threads' viewports of the table of seven: allocated if the
// build's last is and they are not, and its bytes.
void slot_viewports() {
  LARP_FIRST_CALL("slot_viewports");
  const Live* const l = live();
  if (!l) return;
  const game::subrender::SlotViewports& v = l->table->slot_viewports;
  uptr* const table = reinterpret_cast<uptr*>(l->homes[v.table]);
  // The table of ours, as long as the highest index needs; the title's
  // allocator, on a thread of the title's.
  const uptr last = table[kBuilt + 1];
  if (last == 0) return;
  const auto allocate = reinterpret_cast<uptr (*)(usize)>(l->base + v.allocate);
  for (const u8 index : l->added) {
    // A thread's slot, and the one after it.
    for (const usize entry : {static_cast<usize>(index) + 1, static_cast<usize>(index) + 2}) {
      uptr viewport = table[entry];
      if (viewport == 0) {
        viewport = allocate(v.size);
        if (viewport == 0) continue;
      }
      std::memcpy(reinterpret_cast<void*>(viewport), reinterpret_cast<const void*>(last), v.size);
      table[entry] = viewport;
    }
  }
}

u64 viewports_create(uptr a, uptr b, uptr c, uptr d) {
  const u64 result = reinterpret_cast<Fn4>(g_viewports_create.load(std::memory_order_acquire))(a, b, c, d);
  slot_viewports();
  return result;
}

u64 viewports_refresh(uptr a, uptr b, uptr c, uptr d) {
  const u64 result = reinterpret_cast<Fn4>(g_viewports_refresh.load(std::memory_order_acquire))(a, b, c, d);
  slot_viewports();
  return result;
}

// The particle manager's constructor as it was.
std::atomic<uptr> g_particles{0};

// In place of the particle manager's constructor: the constructor, then the
// arrays at the object's end filled as it fills the build's.
u64 particles(uptr self, uptr b, uptr c, uptr d) {
  LARP_FIRST_CALL("particles");
  const u64 result = reinterpret_cast<Fn4>(g_particles.load(std::memory_order_acquire))(self, b, c, d);
  if (const Live* const l = live()) {
    // The object is allocated as long as these arrays need.
    for (const detail::ParticleArray& a : detail::particle_arrays(*l->table).first)
      std::memset(reinterpret_cast<void*>(self + a.at), a.fill, a.bytes);
  }
  return result;
}

// In place of the call of the async queue's constructor: the call, then an
// event for every slot behind the build's six.
u64 async_queue(uptr self, uptr b, uptr c, uptr d) {
  LARP_FIRST_CALL("async_queue");
  const Live* const l = live();
  if (!l) return 0;
  const game::subrender::AsyncQueue& q = l->table->async_queue;
  const uptr target = l->base + q.construct.rva + 5 + static_cast<uptr>(static_cast<iptr>(rel32(q.construct.bytes)));
  // The constructor the title's call names, and its own maker of these
  // events; the object is allocated as long as the events need.
  const u64 result = reinterpret_cast<Fn4>(target)(self, b, c, d);
  const auto create = reinterpret_cast<uptr (*)()>(l->base + q.event_create);
  const usize slots = (detail::async_queue_size(*l->table) - q.events_at) / 8;
  for (usize slot = kBuilt + 1; slot < slots; ++slot) *reinterpret_cast<uptr*>(self + q.events_at + slot * 8) = create();
  return result;
}

std::string index_bytes_text(std::span<const u8> added) {
  std::string out = "[";
  for (usize i = 0; i < added.size(); ++i) out += std::format("{}{}", i ? ", " : "", added[i]);
  return out + "]";
}

// Steps 3 to 5, the count last: with any of them missing the title keeps its
// five threads. The table is for this exact image (its hash), mapped at
// `base`; each patch compares the bytes it replaces, each detour decodes the
// function it is placed in, and no title code runs yet.
std::expected<usize, std::string> place(const Subrender& s, uptr base, u32 tls_index, usize threads) {
  using Failed = std::unexpected<std::string>;
  std::string error;
  const auto patch = [&](std::string_view what, usize rva, std::span<const u8> old, std::span<const u8> fresh) {
    const detour::Res<> r = detour::patch(base + rva, old, fresh);
    if (!r) error = std::format("{} at title+{:#x} not patched: {}", what, rva, detour_text(r.error()));
    return r.has_value();
  };
  const auto ends = [&](std::span<const usize> starts) -> std::optional<std::vector<std::pair<uptr, uptr>>> {
    std::vector<u32> rvas;
    for (const usize f : starts) rvas.push_back(static_cast<u32>(f));
    const std::vector<std::optional<u32>> found = relocate::function_ends(base, rvas);
    std::vector<std::pair<uptr, uptr>> out;
    for (usize i = 0; i < starts.size(); ++i) {
      if (i >= found.size() || !found[i]) {
        error = std::format("title+{:#x} is no function of the image", starts[i]);
        return std::nullopt;
      }
      out.emplace_back(base + starts[i], base + *found[i]);
    }
    return out;
  };
  const auto place_detour = [&](std::string_view what, usize rva, Fn4 hook, std::atomic<uptr>& original) {
    const usize start[1] = {rva};
    const auto range = ends(start);
    if (!range) return false;
    const detour::Res<> r =
        replay::detour_found((*range)[0].first, (*range)[0].second, reinterpret_cast<uptr>(hook), original);
    if (!r) error = std::format("{} at title+{:#x} not placed: {}", what, rva, detour_text(r.error()));
    return r.has_value();
  };
  const auto with_last = [](const Site& site, std::span<const u8> last) {
    std::vector<u8> fresh(site.old.begin(), site.old.end());
    std::copy(last.begin(), last.end(), fresh.end() - static_cast<std::ptrdiff_t>(last.size()));
    return fresh;
  };
  const auto le32 = [](u32 v) {
    return std::array<u8, 4>{static_cast<u8>(v), static_cast<u8>(v >> 8), static_cast<u8>(v >> 16),
                             static_cast<u8>(v >> 24)};
  };

  // 3. The setters.
  replay::replay_bytes(tls_index, s.flag_at, s.index_at);
  const Live* const l = live();
  const uptr dirty = l ? l->homes[s.dirty_words] : 0;
  std::array<uptr, 3> dirty_rows{};
  for (usize row = 0; row < 3; ++row) dirty_rows[row] = dirty + s.tables[s.dirty_words].rows[row];
  replay::replay_dirty(dirty_rows);
  std::vector<usize> starts;
  for (const auto& r : s.replay) starts.push_back(r.v0);
  const auto ranges = ends(starts);
  if (!ranges) return Failed(error);
  std::vector<replay::Function> functions;
  for (usize i = 0; i < ranges->size(); ++i)
    functions.push_back({(*ranges)[i].first, (*ranges)[i].second, s.replay[i].v1});
  const std::vector<std::pair<uptr, detour::Error>> failed = replay::replay_install(functions);
  if (!failed.empty())
    return Failed(std::format("{} of {} setters not detoured, the first at {:#x}: {}", failed.size(), s.replay.size(),
                              failed.front().first, detour_text(failed.front().second)));

  // 5. Arrays inside objects, and elements the title constructs.
  const game::subrender::Particles& p = s.particles;
  const auto [arrays, particles_size] = detail::particle_arrays(s);
  const std::array<u8, 4> psize = le32(static_cast<u32>(particles_size));
  if (!patch("the particle manager's size", p.alloc.rva, p.alloc.old, with_last(p.alloc, psize))) return Failed(error);
  if (!patch("the particle manager's size", p.free.rva, p.free.old, with_last(p.free, psize))) return Failed(error);
  if (!place_detour("the particle manager's constructor", p.constructor, &particles, g_particles)) return Failed(error);
  for (const auto& use : p.uses) {
    const std::array<u8, 4> old = le32(static_cast<u32>(p.arrays[use.v1].v0));
    const std::array<u8, 4> fresh = le32(static_cast<u32>(arrays[use.v1].at));
    if (!patch("a particle array's offset", use.v0, old, fresh)) return Failed(error);
  }
  const game::subrender::AsyncQueue& q = s.async_queue;
  const std::array<u8, 4> qsize = le32(static_cast<u32>(detail::async_queue_size(s)));
  if (!patch("the async queue's size", q.alloc.rva, q.alloc.old, with_last(q.alloc, qsize))) return Failed(error);
  if (!patch("the async queue's size", q.free.rva, q.free.old, with_last(q.free, qsize))) return Failed(error);
  if (const detour::Res<> r = detour::call_site(base + q.construct.rva, q.construct.bytes,
                                                reinterpret_cast<uptr>(&async_queue));
      !r)
    return Failed(std::format("the async queue's constructor call not replaced: {}", detour_text(r.error())));
  for (usize k = 0; k < s.built.size(); ++k) {
    const game::subrender::Built& b = s.built[k];
    if (const detour::Res<> r = after::call_after(base + b.call.rva, b.call.bytes, &built, k); !r)
      return Failed(std::format("the call at title+{:#x} not replaced: {}", b.call.rva, detour_text(r.error())));
  }
  for (const auto& g : s.grown)
    if (!patch("an object's size", g.v0.rva, g.v0.old, with_last(g.v0, le32(g.v1)))) return Failed(error);
  if (!place_detour("the slot viewports' maker", s.slot_viewports.create, &viewports_create, g_viewports_create))
    return Failed(error);
  if (!place_detour("the slot viewports' refresh", s.slot_viewports.refresh, &viewports_refresh, g_viewports_refresh))
    return Failed(error);
  if (!place_detour("the reset of an array", s.reset.v0, &reset, g_reset)) return Failed(error);

  // 4. Counted or encoded by thread.
  if (const detour::Res<> r = detour::call_stub(base + s.tag_index.rva, s.tag_index.old, detail::tag_stub(s)); !r)
    return Failed(
        std::format("the waiter's tag at title+{:#x} not patched: {}", s.tag_index.rva, detour_text(r.error())));
  if (const detour::Res<> r =
          detour::call_stub(base + s.index_store.rva, s.index_store.old, detail::index_store_stub(s));
      !r)
    return Failed(std::format("the index byte's store at title+{:#x} not patched: {}", s.index_store.rva,
                              detour_text(r.error())));
  // Every rank the table of ours has an entry for; the title fills as many
  // as it has threads and the rest stay 0, which is what a rank without an
  // entry gets.
  for (const Site& bound : s.rank_bounds) {
    const u8 last[1] = {static_cast<u8>(kBuilt + s.added.size() - 1)};
    if (!patch("a rank bound", bound.rva, bound.old, with_last(bound, last))) return Failed(error);
  }
  // `jmp [rip]` and the routine's address: the title's call of the stub goes
  // on into the routine, which returns to the title.
  const auto jump_to = [](void (*routine)()) {
    std::vector<u8> stub = {0xFF, 0x25, 0, 0, 0, 0};
    const u64 at = reinterpret_cast<u64>(routine);
    for (usize i = 0; i < 8; ++i) stub.push_back(static_cast<u8>(at >> (8 * i)));
    return stub;
  };
  void (*const routines[6])() = {&larp_track_load_first,  &larp_track_store_first,  &larp_track_clear_second,
                                 &larp_track_load_second, &larp_track_store_second, &larp_track_clear_first};
  for (usize i = 0; i < 6; ++i) {
    const Site& site = s.track_slots[i];
    if (const detour::Res<> r = detour::call_stub(base + site.rva, site.old, jump_to(routines[i])); !r)
      return Failed(
          std::format("a state record's slot at title+{:#x} not patched: {}", site.rva, detour_text(r.error())));
  }
  void (*const views[2])() = {&larp_shadow_view_r12, &larp_shadow_view_r15};
  for (usize i = 0; i < 2; ++i) {
    const Site& site = s.shadow_views[i];
    if (const detour::Res<> r = detour::call_stub(base + site.rva, site.old, jump_to(views[i])); !r)
      return Failed(
          std::format("a shadow map's view at title+{:#x} not patched: {}", site.rva, detour_text(r.error())));
  }
  if (const detour::Res<> r = after::call_after(base + s.track_made.rva, s.track_made.bytes, &track_made, 0); !r)
    return Failed(std::format("the state record's clearing at title+{:#x} not replaced: {}", s.track_made.rva,
                              detour_text(r.error())));
  {
    const u8 mask[1] = {static_cast<u8>((1u << threads) - 1)};
    if (!patch("the contexts' slot mask", s.context_slots.rva, s.context_slots.old, with_last(s.context_slots, mask)))
      return Failed(error);
  }
  if (!place_detour("frame_run_render_phases", s.run_phases, &run_phases, g_run_phases)) return Failed(error);
  {
    const u8 off[1] = {0};
    if (!patch("async compute's switch", s.async_compute.rva, s.async_compute.old, with_last(s.async_compute, off)))
      return Failed(error);
  }
  if (!patch("the count", s.count.rva, s.count.old, with_last(s.count, le32(static_cast<u32>(threads)))))
    return Failed(error);
  return s.replay.size();
}

}  // namespace

void detail::track_cleared(uptr entry) {
  TrackShard& s = track_shard(entry);
  std::shared_lock lock(s.mu);
  if (const auto it = s.map.find(entry); it != s.map.end())
    for (std::atomic<u64>& cell : *it->second) cell.store(0, std::memory_order_relaxed);
}

void recording_threads(std::string_view blake3_hex, uptr base) {
  const game::hooks::Hooks* const hooks = game::hooks::hooks(blake3_hex);
  const Subrender* const s = hooks ? hooks->subrender : nullptr;
  if (!s) {
    say(Level::Warn, "hook: none for this build (recording threads); the title keeps its {}", kBuilt);
    return;
  }
  // Eight at most: a recording thread's context takes a bit of a byte.
  const usize most = std::min<usize>(kBuilt + std::min<usize>(s->added.size(), replay::kMaxAdded), 8);
  char env[64];
  const DWORD got = GetEnvironmentVariableA("LARP_SUBRENDER_WORKERS", env, sizeof env);
  std::optional<std::string_view> text;
  if (got != 0 || GetLastError() != ERROR_ENVVAR_NOT_FOUND)
    text = got < sizeof env ? std::string_view(env, got) : std::string_view("?");
  bool bad = false;
  const std::optional<usize> threads = detail::asked(text, most, &bad);
  if (bad)
    say(Level::Warn, "recording threads: LARP_SUBRENDER_WORKERS={} is not {} to {}; the title keeps its {}", *text,
        kBuilt, most, kBuilt);
  if (!threads) return;
  const std::span<const u8> added = s->added.first(*threads - kBuilt);
  const std::optional<u32> tls_index = tls::title_tls_index();
  if (!tls_index) {
    say(Level::Warn, "recording threads: the title's TLS index is not known; the title keeps its {}", kBuilt);
    return;
  }
  u8 highest = 0;
  for (const u8 a : s->added) highest = std::max(highest, a);

  // 1. The arrays.
  std::vector<std::vector<std::pair<u32, i32>>> fields(s->tables.size());
  std::vector<relocate::Moved> moved;
  for (usize i = 0; i < s->tables.size(); ++i) {
    const Table& t = s->tables[i];
    for (const auto& f : t.fields) fields[i].emplace_back(f.v0, f.v1);
    moved.push_back({.rva = static_cast<u32>(t.rva),
                     .len = static_cast<u32>(t.len),
                     .room = static_cast<u32>(detail::room(t, highest)),
                     .sites = t.sites,
                     .extra = t.extra,
                     .fields = fields[i]});
  }
  // The table is for this exact image (its hash), mapped at `base`; no title
  // code has run and no hook is placed.
  std::expected<std::vector<uptr>, relocate::MoveError> homes = relocate::move_data(base, moved);
  if (!homes) {
    say(Level::Warn, "recording threads: the title's arrays not moved: {}; the title keeps its {}",
        move_text(homes.error()), kBuilt);
    return;
  }
  u32 sites = 0;
  for (const Table& t : s->tables) sites += t.sites;
  say(Level::Debug, "hook: recording threads: {} arrays moved, {} instructions aimed at them", s->tables.size(), sites);
  if (!live()) {
    g_live_store = Live{.table = s, .base = base, .homes = std::move(*homes), .added = added};
    g_live.store(&g_live_store, std::memory_order_release);
  }
  const Live* const l = live();
  for (usize i = 0; i < s->tables.size(); ++i) {
    const Table& t = s->tables[i];
    if (t.fill == Fill::Ones)
      l->added_elements(i, [&](uptr elem, uptr) { std::memset(reinterpret_cast<void*>(elem), 0xFF, t.stride); });
  }

  const std::expected<usize, std::string> placed = place(*s, base, *tls_index, *threads);
  if (placed) {
    say(Level::Info,
        "recording threads: {} (index bytes {} for the added ones), {} setters reach each; async compute off", *threads,
        index_bytes_text(added), *placed);
  } else {
    say(Level::Warn, "recording threads: {}; the title keeps its {}", placed.error(), kBuilt);
  }
}

}  // namespace larp::app::subrender

// Where record `entry` keeps pointer `kind` (0, 1) of queue slot `slot` (5 to 7).
std::atomic<larp::u64>* larp_subrender_track_cell_c(larp::uptr entry, larp::uptr slot, larp::uptr kind) {
  using namespace larp::app::subrender;
  const larp::usize at = std::min<larp::usize>((slot - detail::kBuilt) * 2 + kind, 5);
  return &(*track_cells(entry))[at];
}

// The view of target `index` of the row at `row` for the thread whose index
// byte is `scaled / 16`. The title's five views of a target differ in
// nothing but the range each thread writes before it uses its own (they have
// one descriptor), and a use begins and ends within one call on one thread:
// an added thread's is a copy of the first thread's, taken again at every
// use so that it follows the title's making the views anew.
larp::uptr larp_subrender_shadow_view_c(larp::uptr row, larp::uptr scaled, larp::uptr index) {
  using namespace larp::app::subrender;
  using larp::uptr;
  const uptr view = shadow_view_of(row, scaled >> 4, index);
  const uptr first = *reinterpret_cast<const uptr*>(*reinterpret_cast<const uptr*>(row) + index * 8);
  std::memcpy(reinterpret_cast<void*>(view), reinterpret_cast<const void*>(first), 32);
  return view;
}
