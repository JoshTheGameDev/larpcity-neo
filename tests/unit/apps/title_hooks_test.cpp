// apps/larp subrender and mips: the recording threads' sums and stubs on the
// build's table, the added threads' state record cells and shadow views,
// the plain layout object and image lay-out, and two of mip
// streaming's replacements (the swap-in and the release of a whole range) on
// structures of the test's own, with title functions and a layer that record
// what they are called with.
#include <atomic>
#include <bit>
#include <cstring>
#include <set>
#include <thread>
#include <vector>

#include "../../../apps/larp/mips.h"
#include "../../../apps/larp/subrender.h"
#include "check.h"

using namespace larp;
namespace sr = larp::app::subrender::detail;
namespace mp = larp::app::mips;
using PairZ = std::pair<usize, usize>;
using PairQ = std::pair<u64, u64>;

extern "C" {
// apps/larp/subrender.cpp, called by its thunks.
std::atomic<larp::u64>* larp_subrender_track_cell_c(larp::uptr entry, larp::uptr slot, larp::uptr kind);
larp::uptr larp_subrender_shadow_view_c(larp::uptr row, larp::uptr scaled, larp::uptr index);
}

TEST(subrender_elements_and_room) {
  using game::subrender::By;
  // Index byte 21, the first thread added.
  CHECK(sr::element(By::Slot, 0, 21) == 22);
  CHECK(sr::element(By::Worker, 0, 21) == 21);
  CHECK(sr::element(By::Thread, 2, 23) == 7);
  CHECK(sr::element(By::Rank, 1, 22) == 6);
  CHECK(sr::elements(By::Slot, 25) == PairZ(6, 27));
  CHECK(sr::elements(By::Worker, 25) == PairZ(5, 26));
  CHECK(sr::elements(By::Thread, 25) == PairZ(5, 16));
  // Two rows of six 8-byte elements: the last row grows to 27 elements.
  game::subrender::Table t{};
  t.len = 96, t.stride = 8, t.by = By::Slot;
  CHECK(sr::room(t, 25) == 96 - 48 + 27 * 8);
}

TEST(subrender_asked) {
  bool bad = false;
  CHECK(sr::asked(std::nullopt, 8, &bad) == std::optional<usize>(8) && !bad);
  CHECK(!sr::asked(std::nullopt, 5, &bad) && !bad);
  CHECK(!sr::asked("5", 8, &bad) && !bad);
  CHECK(sr::asked(" 6 ", 8, &bad) == std::optional<usize>(6) && !bad);
  CHECK(sr::asked("8", 8, &bad) == std::optional<usize>(8) && !bad);
  CHECK(!sr::asked("9", 8, &bad) && bad);
  CHECK(!sr::asked("4", 8, &bad) && bad);
  CHECK(!sr::asked("six", 8, &bad) && bad);
  CHECK(!sr::asked("", 8, &bad) && bad);
}

TEST(subrender_table_sums_and_stubs) {
  const game::subrender::Subrender& s = game::subrender::SUBRENDER;
  REQUIRE(!s.added.empty());
  // The particle arrays lie behind the object's end, in order, 8-aligned,
  // each long enough for the highest index byte; the object 16-aligned.
  u8 highest = 0;
  for (const u8 a : s.added) highest = std::max(highest, a);
  const auto [arrays, size] = sr::particle_arrays(s);
  CHECK(arrays[0].at == s.particles.size);
  for (usize i = 0; i < 3; ++i) {
    CHECK(arrays[i].bytes == (static_cast<usize>(highest) + 1) * s.particles.arrays[i].v1);
    CHECK(arrays[i].fill == s.particles.arrays[i].v2);
    if (i != 0) CHECK(arrays[i].at >= arrays[i - 1].at + arrays[i - 1].bytes && arrays[i].at % 8 == 0);
  }
  CHECK(size % 16 == 0 && size >= arrays[2].at + arrays[2].bytes);
  const usize queue = sr::async_queue_size(s);
  CHECK(queue % 16 == 0 && queue >= s.async_queue.events_at + (static_cast<usize>(highest) + 2) * 8);
  // The stubs: the title's instruction, the compare with the build's count
  // or the first added index, the adjustment, ret.
  const std::vector<u8> store = sr::index_store_stub(s);
  const usize old = s.index_store.old.size();
  REQUIRE(store.size() == old + 6 + 4 + 3 + 4 + 1);
  CHECK(std::memcmp(store.data(), s.index_store.old.data(), old) == 0);
  CHECK(store[old + 3] == 5 && store[old + 4] == 0x72 && store[old + 5] == 4);
  CHECK(store[old + 9] == s.added[0] - 5);
  u32 at = 0;
  std::memcpy(&at, store.data() + old + 13, 4);
  CHECK(at == s.index_at && store.back() == 0xC3);
  const std::vector<u8> tag = sr::tag_stub(s);
  const usize told = s.tag_index.old.size();
  REQUIRE(tag.size() == told + 6 + 4 + 1);
  CHECK(tag[told + 3] == s.added[0] && tag[told + 9] == s.added[0] - 5 && tag.back() == 0xC3);
}

// Upstream #2697 `track_cell_tls_returns_stable_pointers_and_observes_in_place_reset`.
TEST(subrender_track_cells_stay_put_and_are_cleared_in_place) {
  const uptr entry = 0x1000'2040;
  std::atomic<u64>* const p1 = larp_subrender_track_cell_c(entry, sr::kBuilt, 0);
  std::atomic<u64>* const p2 = larp_subrender_track_cell_c(entry, sr::kBuilt, 0);
  CHECK(p1 == p2);
  // The record's other cells lie beside it: the last is slot 7's second.
  CHECK(larp_subrender_track_cell_c(entry, sr::kBuilt + 2, 1) == p1 + 5);
  p1->store(0xDEAD'BEEF);
  sr::track_cleared(entry);
  CHECK(p2->load() == 0);
  // Another thread finds the same cells.
  uptr other = 0;
  std::thread([&] { other = reinterpret_cast<uptr>(larp_subrender_track_cell_c(entry, sr::kBuilt, 0)); }).join();
  CHECK(other == reinterpret_cast<uptr>(p1));
}

// Two records whose addresses fall on one slot of a thread's table: each
// look finds the record's own cells.
TEST(subrender_track_cells_of_records_on_one_slot) {
  const uptr a = 0x2000'0000;
  uptr b = a + 16;
  while ((sr::spread(b) & (sr::kTrackSlots - 1)) != (sr::spread(a) & (sr::kTrackSlots - 1))) b += 16;
  std::atomic<u64>* const pa = larp_subrender_track_cell_c(a, sr::kBuilt, 0);
  std::atomic<u64>* const pb = larp_subrender_track_cell_c(b, sr::kBuilt, 0);
  CHECK(pa != pb);
  for (int i = 0; i < 4; ++i) {
    CHECK(larp_subrender_track_cell_c(a, sr::kBuilt, 0) == pa);
    CHECK(larp_subrender_track_cell_c(b, sr::kBuilt, 0) == pb);
  }
}

// Eight threads look up the same records in orders of their own, some at
// once: each record has one set of cells, the same for every thread.
TEST(subrender_track_cells_agree_across_threads) {
  constexpr usize kEntries = 4096;
  constexpr usize kThreads = 8;
  std::vector<std::vector<uptr>> got(kThreads, std::vector<uptr>(kEntries));
  std::vector<std::thread> threads;
  for (usize t = 0; t < kThreads; ++t)
    threads.emplace_back([&got, t] {
      for (usize pass = 0; pass < 3; ++pass)
        for (usize i = 0; i < kEntries; ++i) {
          const usize e = (i * 7 + t * 131) % kEntries;
          got[t][e] = reinterpret_cast<uptr>(larp_subrender_track_cell_c(0x3000'0000 + e * 0x400, sr::kBuilt, 0));
        }
    });
  for (std::thread& t : threads) t.join();
  CHECK(std::set<uptr>(got[0].begin(), got[0].end()).size() == kEntries);
  for (usize t = 1; t < kThreads; ++t) CHECK(got[t] == got[0]);
}

// Upstream #2697 `shadow_view_tls_copies_first_view_and_reuses_slot`.
TEST(subrender_shadow_view_copies_the_first_threads_view_and_keeps_its_own) {
  u8 first[32];
  for (usize i = 0; i < 32; ++i) first[i] = static_cast<u8>(i * 3);
  const uptr table[1] = {reinterpret_cast<uptr>(first)};
  const uptr table_at = reinterpret_cast<uptr>(table);
  const uptr row = reinterpret_cast<uptr>(&table_at);
  const uptr v1 = larp_subrender_shadow_view_c(row, 5 << 4, 0);
  const uptr v2 = larp_subrender_shadow_view_c(row, 5 << 4, 0);
  CHECK(v1 == v2);
  CHECK(std::memcmp(reinterpret_cast<const void*>(v1), first, 32) == 0);
  // Taken again at every use: a change of the first thread's view is followed.
  first[0] = 0xAA;
  CHECK(larp_subrender_shadow_view_c(row, 5 << 4, 0) == v1);
  CHECK(reinterpret_cast<const u8*>(v1)[0] == 0xAA);
  // Another added thread has a view of its own; another thread of ours
  // finds the same one for the same key.
  CHECK(larp_subrender_shadow_view_c(row, 6 << 4, 0) != v1);
  uptr other = 0;
  std::thread([&] { other = larp_subrender_shadow_view_c(row, 5 << 4, 0); }).join();
  CHECK(other == v1);
}

// Upstream #2697 `hash_usize_spreads_power_of_two_spaced_addresses_across_shards_and_tls`.
TEST(subrender_spread_scatters_addresses_a_page_apart) {
  static_assert(std::has_single_bit(sr::kShards) && std::has_single_bit(sr::kTrackSlots) &&
                std::has_single_bit(sr::kShadowSlots));
  std::set<usize> shards;
  std::set<usize> slots;
  for (usize i = 0; i < 64; ++i) {
    const usize h = sr::spread(0x1'0000'0000 + i * 4096);
    shards.insert(h & (sr::kShards - 1));
    slots.insert(h & (sr::kTrackSlots - 1));
  }
  CHECK(shards.size() >= 32);
  CHECK(slots.size() >= 56);
}

TEST(mips_formats_and_small) {
  CHECK(mp::detail::small(0x1234) && mp::detail::small(0x1'8000) && !mp::detail::small(0x3'0000));
  for (const u8 f : {u8{70}, u8{84}, u8{94}, u8{99}, u8{121}, u8{124}}) CHECK(mp::detail::block_format(f));
  for (const u8 f : {u8{0}, u8{69}, u8{85}, u8{93}, u8{100}, u8{120}, u8{125}}) CHECK(!mp::detail::block_format(f));
}

TEST(mips_plain_layout_object) {
  using mp::detail::PlainLayout;
  static_assert(offsetof(PlainLayout, row) == 32 && offsetof(PlainLayout, bytes_per_element) == 48);
  static_assert(offsetof(PlainLayout, slice_size) == 64 && offsetof(PlainLayout, element) == 72);
  static_assert(sizeof(mp::detail::LayoutVtable) == 64);
  const mp::detail::LayoutVtable& v = mp::detail::layout_vtable();
  PlainLayout l{};
  l.vtable = &v;
  l.row = 64, l.slice = 64 * 4, l.rows = 4, l.depth = 2, l.bytes_per_element = 1, l.element = 16;
  l.slice_size = l.slice, l.size = u64{l.slice} * l.depth;
  CHECK(v.destroy(&l, 1) == &l);
  CHECK(v.bytes_per_element(&l) == 1);
  CHECK(v.texel_offset(&l, 3, 2, 1, 0) == 3 * 16 + 2 * 64 + 256);
  l.slice_index = 1;
  CHECK(v.texel_offset(&l, 0, 0, 0, 0) == 256);
  CHECK(v.linear_offset(&l, 3, 2, 1) == 3 + 128 + 256);
  CHECK(v.slice_size(&l) == 256 && v.plain_size(&l) == 512);
  std::vector<u8> from(512), to(512);
  for (usize i = 0; i < from.size(); ++i) from[i] = static_cast<u8>(i * 7);
  CHECK(v.detile_copy(&l, to.data(), from.data()) == 1 && to == from);
}

TEST(mips_lay_out_rows_at_a_pitch) {
  // An image of 2 slices of 3 rows of 4 bytes, laid out at a row pitch of 6
  // and a slice pitch of 20: only what lies in both is copied.
  std::vector<u8> bytes(24);
  for (usize i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<u8>(i + 1);
  mp::Bytes image;
  image.at = bytes.data(), image.len = bytes.size();
  image.width = 4, image.height = 3, image.depth = 2, image.row_bytes = 4, image.rows = 3;
  std::vector<u8> out(40, 0xEE);
  mp::detail::lay_out(image, {.row = 6, .slice = 20, .rows = 3, .depth = 2}, out.data(), out.size(), "a test");
  for (usize z = 0; z < 2; ++z)
    for (usize y = 0; y < 3; ++y) {
      CHECK(std::memcmp(out.data() + z * 20 + y * 6, bytes.data() + z * 12 + y * 4, 4) == 0);
      if (z * 20 + y * 6 + 6 <= out.size()) CHECK(out[z * 20 + y * 6 + 4] == 0xEE);
    }
}

namespace {

// What the title's functions and the layer were called with.
struct Calls {
  std::vector<std::pair<u64, u64>> set_min_mip, slot_set_min_mip;
  std::vector<u64> pool_release, released;
};
Calls g_calls;

u64 title_set_min_mip(u64 texture, u64 mode, u64 first) {
  CHECK(mode == 2);
  g_calls.set_min_mip.emplace_back(texture, first);
  return 0;
}
u64 title_slot_set_min_mip(u64 slot, u64 first) {
  g_calls.slot_set_min_mip.emplace_back(slot, first);
  return 0;
}
u64 title_round_size(u64 bytes) { return (bytes + 0xFFFF) & ~u64{0xFFFF}; }
u64 title_pool_release(u64 bytes) {
  g_calls.pool_release.push_back(bytes);
  return 0;
}

constexpr u64 kHandleBit = u64{1} << 62;
bool layer_is_handle(u64 v) { return (v & kHandleBit) != 0; }
bool layer_reads_pending(u64 v) { return (v & 1) != 0; }
void layer_release(u64 v) { g_calls.released.push_back(v); }

usize rva(auto* f) { return reinterpret_cast<usize>(f); }

}  // namespace

TEST(mips_swap_in_and_release_of_a_whole_range) {
  // A class of four level entries of which three reload whole; entry k has
  // (k + 1) * 16 pages.
  alignas(8) u8 klass[56] = {};
  const u32 d1 = 4 | (3u << 24);
  std::memcpy(klass + 4, &d1, 4);
  for (u16 k = 0; k < 4; ++k) {
    const u16 pages = static_cast<u16>((k + 1) * 16);
    std::memcpy(klass + 32 + 2 * k, &pages, 2);
  }
  alignas(8) u8 texinfo[8] = {};   // class 0, file 0, slot 0
  alignas(8) u8 slot[16] = {};
  alignas(8) u8 texture[0x60] = {};
  uptr slots = reinterpret_cast<uptr>(slot);
  const u64 old_handle = kHandleBit | 0x100, new_handle = kHandleBit | 0x200;
  const u64 texture_at = reinterpret_cast<u64>(texture);
  std::memcpy(slot, &texture_at, 8);
  std::memcpy(texture + 0x18, &old_handle, 8);
  slot[12] = 1, slot[14] = 1;  // one level requested and resident

  game::mips::Mips m{};
  m.calls.set_min_mip = rva(&title_set_min_mip);
  m.calls.slot_set_min_mip = rva(&title_slot_set_min_mip);
  m.calls.round_size = rva(&title_round_size);
  m.calls.pool_release = rva(&title_pool_release);
  m.globals.classes = reinterpret_cast<usize>(klass);
  m.globals.slots = reinterpret_cast<usize>(&slots);
  mp::Layer layer{};
  layer.is_handle = &layer_is_handle;
  layer.reads_pending = &layer_reads_pending;
  layer.release = &layer_release;
  mp::detail::set_for_test(&m, 0, &layer);
  const mp::detail::Replacements r = mp::detail::replacements();
  g_calls = {};

  // The job's entry: one level held, two wanted, the new whole handle.
  alignas(8) u64 entry[2] = {u64{1} | (u64{2} << 61) | reinterpret_cast<u64>(texinfo), new_handle};
  CHECK(r.release_ready(0, entry[0], old_handle) == 1);
  CHECK(r.release_ready(0, entry[0], old_handle | 1) == 0);
  CHECK(r.drop_ready(reinterpret_cast<u64>(texinfo), u64{1}) == 1);  // the old handle has no read pending

  CHECK(r.swap_in(reinterpret_cast<u64>(texinfo), reinterpret_cast<u64>(entry)) == 0);
  u64 memory = 0;
  std::memcpy(&memory, texture + 0x18, 8);
  CHECK(memory == new_handle);
  CHECK(entry[1] == old_handle);  // kept for the release
  u32 pitch = 0;
  u16 word = 0;
  std::memcpy(&pitch, texture + 8, 4);
  std::memcpy(&word, texture + 0xC, 2);
  // Two levels start at entry 2: 48 pages, in KiB.
  CHECK(pitch == (48u << 12) >> 10);
  CHECK((word & 0xFFF) == 0x400);
  CHECK(slot[11] == 1);  // a load pending
  // The view still shows the one level both requested and resident: entry 3.
  REQUIRE(g_calls.set_min_mip.size() == 1);
  CHECK(g_calls.set_min_mip[0] == PairQ(reinterpret_cast<u64>(texture), 3));

  CHECK(r.release_levels(reinterpret_cast<u64>(texinfo), reinterpret_cast<u64>(entry)) == 0);
  CHECK(slot[11] == 0 && slot[12] == 2 && slot[14] == 2);
  REQUIRE(g_calls.slot_set_min_mip.size() == 1);
  CHECK(g_calls.slot_set_min_mip[0] == PairQ(0, 2));
  // The old range held one level (entry 3: 64 pages = 0x40000, not small).
  REQUIRE(g_calls.released.size() == 1 && g_calls.pool_release.size() == 1);
  CHECK(g_calls.released[0] == old_handle && g_calls.pool_release[0] == 0x4'0000);

  // An address that is a handle goes out as it is (and is said once).
  layer.is_loaded = [](u64) { return true; };
  CHECK(r.gpu_address(reinterpret_cast<u64>(texture)) == new_handle);
  mp::detail::set_for_test(nullptr, 0, nullptr);
}

// mips.rs row_tests: the row reader's bytes are the ones kept at the
// hand-out while the layer has them, else the layer's rebuilt memory.
namespace {
const u32 kRowWords[9] = {0x12345678, 0xFFFF'BBFF, 2, 3, 4, 5, 6, 7, 8};
usize g_prefix_asked = 0, g_start_asked = 0;
bool g_prefix_there = true;
bool layer_placed_row_prefix(u64, usize len, mp::Bytes* out) {
  ++g_prefix_asked;
  if (!g_prefix_there) return false;
  out->at = reinterpret_cast<const u8*>(kRowWords);
  // Fewer where the texture is smaller: two words here when more are asked.
  out->len = len > 32 ? 8 : len;
  return true;
}
bool layer_memory_start(u64, usize len, mp::Bytes* out) {
  ++g_start_asked;
  static const u8 rebuilt[64] = {9, 9, 9, 9};
  out->at = rebuilt;
  out->len = len;
  return true;
}
}  // namespace

TEST(mips_rows_from_the_placed_prefix) {
  // One row of eight words (the title's width 13), as in the 0x14404D956 stop.
  CHECK((mp::detail::row_dimensions(13) == std::pair<u32, u32>(1, 8)));
  CHECK((mp::detail::row_dimensions(0x100) == std::pair<u32, u32>(1, 0x100)));
  CHECK((mp::detail::row_dimensions(7) == std::pair<u32, u32>(3, 2)));
  CHECK(mp::detail::row_dimensions(3).first == 0);

  game::mips::Mips m{};
  mp::Layer layer{};
  layer.placed_row_prefix = &layer_placed_row_prefix;
  layer.memory_start = &layer_memory_start;
  mp::detail::set_for_test(&m, 0, &layer);
  g_prefix_asked = g_start_asked = 0;
  g_prefix_there = true;
  const std::vector<u8> kept = mp::detail::rows_memory_for_test(0x77, 32);
  REQUIRE(kept.size() == 32);
  CHECK(std::memcmp(kept.data(), kRowWords, 32) == 0);
  CHECK(g_prefix_asked == 1 && g_start_asked == 0);
  // A short placement supplies only its own words.
  CHECK(mp::detail::rows_memory_for_test(0x77, 64).size() == 8);
  // Without a kept prefix (the texture has shown a resource object): the
  // rebuilt start, asked once and kept by handle.
  g_prefix_there = false;
  const std::vector<u8> rebuilt = mp::detail::rows_memory_for_test(0x78, 32);
  REQUIRE(rebuilt.size() == 32);
  CHECK(rebuilt[0] == 9);
  CHECK(mp::detail::rows_memory_for_test(0x78, 32).size() == 32);
  CHECK(g_start_asked == 1);
  // A layer that keeps none is not asked.
  layer.placed_row_prefix = nullptr;
  CHECK(mp::detail::rows_memory_for_test(0x78, 16).size() == 32);
  mp::detail::set_for_test(nullptr, 0, nullptr);
}
