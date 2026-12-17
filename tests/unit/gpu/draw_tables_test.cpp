// draw.rs's view tables of a stage put together for a bind
// (gpu/draw_tables.h, gpu-draw-6b): a table's list read as it stands, a
// stage's own list made where it picks an entry past the table's size, no
// view heap; past_host. Through the templates with a stand-in of what they
// ask. The refdiff mode gpu-draw-tables runs them against the Rust's lines.
#include <format>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "check.h"
#include "larp/gpu/draw_tables.h"

using namespace larp;
namespace dr = larp::gpu::draw;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

struct H {
  u64 start = 0;
  u64 end = 0;
};
struct HH {
  u32 count = 0;
};
struct Twin {
  u32 entry = 0;
  int view = 0;
  int twin = 0;
};

struct Fake {
  std::string said;
  H heaps[2]{{0x1000, 0x1000 + 8 * 32}, {}};
  HH hh{8};
  std::vector<u32> put_words;

  const H* heap(usize h) { return &heaps[h - 1]; }
  std::optional<u32> index(const H& h, u64 at) {
    return at >= h.start && at < h.end ? std::optional<u32>(static_cast<u32>((at - h.start) / 32)) : std::nullopt;
  }
  const HH* host(const H&) { return &hh; }
  bool samplers(const H&) { return false; }
  u32 count(const HH& h) { return h.count; }
  std::optional<int> mirror(const HH&, u32, u64) { return std::nullopt; }
  void readable(const dr::HostList*, dr::ViewKind, int) {}
  usize key(const H&) { return 0x55; }
  bool region_in(const HH&) { return false; }
  dr::Counts counts_now(const dr::HostList*) { return {}; }
  void halves_add(u32, u64) {}
  u32 user_value(bool, u8, u32) { return 0; }
  bool stand(const dr::HostList*, const HH&, const H&, usize, bool, u64 table, u32 first, const dr::Described&,
             const dr::Counts&, const dr::Reads&, dr::Built& built) {
    said += std::format(" st{:x}.{}", table, first);
    built.words = {1, 2, 3};
    built.count = 3;
    built.chunk = 0x10;
    built.offset = 0;
    built.made = true;
    return true;
  }
  std::vector<Twin> half_twins(const H&, u64, std::span<const u32>) { return {}; }
  u32 title_null(const HH&) { return 0x3ff; }
  std::optional<u32> twin_entry(const dr::HostList*, const HH&, usize, int, int, dr::ViewKind) { return std::nullopt; }
  std::optional<u32> view_entry(const dr::HostList*, const HH&, usize, u64, dr::ViewKind) { return std::nullopt; }
  std::optional<std::pair<usize, u64>> put(const dr::HostList*, usize, const HH&, std::span<const u32> words) {
    put_words.assign(words.begin(), words.end());
    return std::pair<usize, u64>{0x10, 64};
  }
  std::optional<dr::Place> place(const dr::HostList*, usize, const HH&, usize) { return std::nullopt; }
  void add(u32 n, u64 by) { said += std::format(" +{}:{}", n, by); }
  u64 gpu_handle(const HH&, u32 view) { return u64{view} * 32; }
  void no_view_heap() { said += " none"; }
  void undescribed(u8, u64) {}
  void past_most(u8) {}
  void past_size(u8, u32, u32) {}
  void not_one_chunk() {}
};

void bound(dr::State& st) {
  st.heaps = {1, 0};
  st.graphics.assign(1, dr::RootTable{0x1000 + 32});
  st.table_slots[0].resize(1);
  st.table_slots[0][0].table = 0x1000 + 32;
  st.table_slots[0][0].described = dr::Described{dr::Described::Kind::Transient, 1};
  st.list_views.try_emplace(std::pair<u64, u64>{0x55, 0x10}, 7u);
}

}  // namespace

TEST(draw_tables_compute_words_keep_cpu_sources_without_a_gpu_list) {
  dr::State st;
  bound(st);
  st.compute = std::move(st.graphics);
  st.table_slots[1] = std::move(st.table_slots[0]);
  Fake f;
  gpu::pipeline::Plan plan;
  plan.tables.emplace_back();
  plan.cpu_table_words = true;
  std::vector<std::pair<u8, u32>> made;
  const auto resolve = [&]() {
    made.clear();
    return dr::table_lists_by(f, st, nullptr, false, plan, true, made);
  };
  // A standing list with no valid GPU chunk is still a CPU source.
  st.list_views.clear();
  CK(resolve() == u64{0});
  CK(made.size() == 1 && dr::direct_table_word(st, true, 0, 8, made) == 2);
  CK(!dr::direct_table_word(st, true, 0, 24, made));
  // Private padding must be visible without a stage upload.
  plan.tables[0].halves = {5};
  CK(resolve() == u64{0});
  CK(f.put_words.empty());
  CK(dr::direct_table_word(st, true, 0, 40, made) == 0x3ff);
  CK(!dr::direct_table_word(st, true, 0, 48, made));
  st.scratch.words[1] = 0x80000012;
  CK(dr::direct_table_word(st, true, 0, 8, made) == 0x80000012);
  // Dropping the binding must not leave a dummy or stale slot.
  st.compute.clear();
  CK(resolve() == u64{0});
  CK(made.empty() && st.scratch.starts.empty());
  CK(!dr::direct_table_word(st, true, 0, 8, made));
  st.heaps = {0, 0};
  CK(!resolve() && made.empty());
}

TEST(draw_tables_stage_lists) {
  dr::State st;
  bound(st);
  Fake f;
  gpu::pipeline::Plan plan;
  plan.tables.emplace_back();
  plan.tables[0].named = {shader::ResourceType::Srv, shader::ResourceType::Srv};
  plan.tables[0].named_bits = {3};
  // Read as the table's list stands: its place, nothing put.
  std::vector<std::pair<u8, u32>> made;
  CK(dr::table_lists_by(f, st, nullptr, false, plan, false, made) == u64{7 * 32});
  CK(f.said == " st1020.1" && f.put_words.empty());
  CK(made == std::vector<std::pair<u8, u32>>{{0, 0}});
  CK(dr::direct_table_word(st, false, 0, 8, made) == 2);
  CK(!dr::direct_table_word(st, false, 0, 8, {}));
  CK(!dr::direct_table_word(st, false, 0, 9, made));
  CK(!dr::direct_table_word(st, false, 1, 8, made));
  // An entry picked past the table's size: the stage's own list, the null slot past the end.
  plan.tables[0].halves = {5};
  made.clear();
  CK(dr::table_lists_by(f, st, nullptr, false, plan, false, made) == u64{7 * 32});
  CK(f.put_words == std::vector<u32>{1, 2, 3, 0x3ff, 0x3ff, 0x3ff});
  CK(made == std::vector<std::pair<u8, u32>>{{0, 64 * 8}});
  CK(dr::direct_table_word(st, false, 0, 40, made) == 0x3ff);
  CK(!dr::direct_table_word(st, false, 0, 48, made));
  st.scratch.words[1] = 0x80000012;
  CK(dr::direct_table_word(st, false, 0, 8, made) == 0x80000012);
  // No view heap: none, `made` as it was.
  st.heaps = {0, 0};
  f.said.clear();
  CK(!dr::table_lists_by(f, st, nullptr, false, plan, false, made));
  CK(f.said == " none" && made.size() == 1);
}

TEST(draw_tables_slot_only_byte_views) {
  struct Slots : Fake {
    bool stand(const dr::HostList*, const HH&, const H&, usize, bool, u64, u32, const dr::Described&,
               const dr::Counts&, const dr::Reads&, dr::Built& built) {
      built.words.assign(66, 42);
      built.bytes = {0, 1, 64, 65};
      built.entries = {0, 1, 64, 65};
      built.at.assign(66, 0);
      built.at[0] = 1;
      built.at[1] = 2;
      built.at[64] = 3;
      built.at[65] = 4;
      built.count = 66;
      built.chunk = 0x10;
      built.made = true;
      return true;
    }
    std::optional<u32> view_entry(const dr::HostList*, const HH&, usize, u64 handle, dr::ViewKind) {
      return static_cast<u32>((handle - 0x1020) / 32 + 100);
    }
  } f;
  dr::State st;
  bound(st);
  gpu::pipeline::Plan plan;
  auto& table = plan.tables.emplace_back();
  table.named = {shader::ResourceType::Srv};
  table.named_bits = {1};
  table.halves = {64, 65};
  std::vector<std::pair<u8, u32>> made;
  const auto bind_table = [&] {
    made.clear();
    f.put_words.clear();
    return dr::table_lists_by(f, st, nullptr, false, plan, false, made);
  };
  // A byte entry alone need not create a separate stage list.
  CK(bind_table() == u64{7 * 32} && f.put_words.empty());
  table.slot_bits = {0, 0};
  CK(bind_table() == u64{7 * 32} && f.put_words.empty());
  table.slot_bits = {2, 1};
  std::vector<u32> expected(66, 42);
  expected[64] = 164;
  CK(bind_table() == u64{7 * 32} && f.put_words == expected);
  // Unread slot 1 must remain unchanged even with every_slot set.
  table.slot_bits.clear();
  table.every_slot = true;
  expected[0] = 100;
  expected[65] = 165;
  CK(bind_table() == u64{7 * 32} && f.put_words == expected);
  table.every_slot = false;
  CK(bind_table() == u64{7 * 32} && f.put_words.empty());
}

TEST(draw_tables_past_host) {
  dr::State st;
  bound(st);
  Fake f;
  shader::UsedResource u{};
  u.slot = 0;
  // Entry 1 + 2 of the table: index 3 of 8 host slots.
  u.table_offset_dwords = 2 * 8;
  CK(!dr::past_host_by(f, st, u, false));
  f.hh.count = 3;
  CK(dr::past_host_by(f, st, u, false));
  // No table at the slot.
  u.slot = 1;
  CK(!dr::past_host_by(f, st, u, false));
}

TEST(draw_tables_reuse_view_and_twin_classification_scratch) {
  struct Tables : Fake {
    bool stand(const dr::HostList*, const HH&, const H&, usize, bool, u64, u32, const dr::Described&,
               const dr::Counts&, const dr::Reads&, dr::Built& built) {
      built.words.assign(66, 42);
      built.bytes = {1, 65};
      built.entries.resize(66);
      built.at.resize(66);
      for (u32 i = 0; i < 66; ++i) {
        built.entries[i] = i;
        built.at[i] = static_cast<u16>(i + 1);
      }
      built.count = 66;
      built.chunk = 0x10;
      built.made = true;
      return true;
    }
    std::vector<Twin> half_twins(const H&, u64, std::span<const u32>) { return {{1, 1, 2}, {65, 3, 4}}; }
    std::optional<u32> twin_entry(const dr::HostList*, const HH&, usize, int, int, dr::ViewKind) {
      return 200;
    }
    std::optional<u32> view_entry(const dr::HostList*, const HH&, usize, u64 handle, dr::ViewKind) {
      return static_cast<u32>((handle - 0x1020) / 32 + 100);
    }
  } f;
  dr::State st;
  bound(st);
  gpu::pipeline::Plan plan;
  auto& table = plan.tables.emplace_back();
  table.named.resize(66, shader::ResourceType::Srv);
  table.named_bits = {~u64{0}, ~u64{0}};
  table.every_slot = true;
  table.half_dwords = {0};
  std::vector<std::pair<u8, u32>> made;
  const auto bind_table = [&] {
    made.clear();
    return dr::table_lists_by(f, st, nullptr, false, plan, false, made);
  };

  CHECK(bind_table() == u64{7 * 32});
  REQUIRE(st.scratch.viewed.size() == 2 && st.scratch.kinds.size() == 2);
  CHECK(f.put_words[1] == 101 && f.put_words[65] == 165);
  const usize viewed_capacity = st.scratch.viewed.capacity();
  const usize kinds_capacity = st.scratch.kinds.capacity();
  CHECK(viewed_capacity >= 2 && kinds_capacity >= 2);

  CHECK(bind_table() == u64{7 * 32});
  CHECK(st.scratch.viewed.capacity() == viewed_capacity && st.scratch.kinds.capacity() == kinds_capacity);
  CHECK(st.scratch.viewed.size() == 2 && st.scratch.kinds.size() == 2);
  st.scratch.clear();
  CHECK(st.scratch.viewed.empty() && st.scratch.kinds.empty());
  CHECK(st.scratch.viewed.capacity() == viewed_capacity && st.scratch.kinds.capacity() == kinds_capacity);
}
