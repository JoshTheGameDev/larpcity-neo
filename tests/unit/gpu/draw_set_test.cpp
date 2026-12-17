// draw.rs's setters and quad class (gpu/draw.h, gpu-draw-4): the quad
// sample mask's classes, a masked-out draw, the quad variant taken, the
// root tables' descriptions, constants set in part, what a new host list is
// given again, the user-data values, and the dispatch and table helpers.
// The refdiff mode gpu-draw-set runs the same functions against the Rust's
// lines.
#include <array>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "check.h"
#include "larp/gpu/draw.h"
#include "larp/gpu/host_shader.h"
#include "larp/gpu/pipeline.h"
#include "larp/shader/emit/shader.h"

using namespace larp;
namespace dr = larp::gpu::draw;
namespace pl = larp::gpu::pipeline;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

std::string g_said;

void hooks() {
  dr::DrawHooks h;
  h.tablefill_noted = [](u64 handle) -> std::optional<u64> {
    return handle % 3 == 0 ? std::optional<u64>(handle >> 4) : std::nullopt;
  };
  h.tablefill_unfilled = [](u64 handle) { return dr::Described{dr::Described::Kind::Persistent, handle % 5}; };
  h.cardzones_own_start = [](const dr::HostList*) { g_said += " z"; };
  h.targets = [](const dr::HostList*, std::span<const usize> rtvs, const usize* dsv) {
    g_said += " o" + std::to_string(rtvs.size()) + (dsv != nullptr ? "d" : "-");
  };
  h.topology = [](const dr::HostList*, u32 t) { g_said += " t" + std::to_string(t); };
  h.stencil_ref = [](const dr::HostList*, u32 r) { g_said += " r" + std::to_string(r); };
  h.texture_format = [](ID3D12Resource*) -> u32 { return 40; };
  dr::set_draw_hooks(h);
}

// Each draw case must install its own hooks, including in a filtered run.
struct ScopedDraw {
  dr::DrawHooks saved = dr::draw_hooks();
  ScopedDraw() { hooks(); }
  ~ScopedDraw() { dr::set_draw_hooks(saved); }
};

std::unique_ptr<pl::HostPipeline> pipe(u32 samples, u32 mask, bool stores) {
  auto p = std::make_unique<pl::HostPipeline>();
  p->samples = samples;
  p->sample_mask = mask;
  pl::Stage s;
  s.shader = std::make_shared<pl::Shader>("vertex", "0", std::vector<u8>{});
  pl::Translated t;
  t.stores = stores;
  t.threads = std::array<u32, 3>{8, 8, 1};
  t.host.user_data.push_back(gpu::UserData{3, 0, static_cast<shader::RootType>(shader::emit::shader::kUserGroupBase), 0});
  s.shader->set_translated(std::move(t));
  s.user_data = std::pair<u32, u32>{2, 4};
  p->stages.push_back(std::move(s));
  return p;
}

}  // namespace

TEST(gpu_draw_quad_classes) {
  CK(dr::quad_class_of(~u64{0}, 1, ~u32{0}).whole);
  const dr::Quad none = dr::quad_class_of(0, 4, 0xF);
  CK(!none.whole && none.pixels == 0 && !none.partial);
  const dr::Quad some = dr::quad_class_of(0x0003'0000'000F'000Full, 4, 0xF);
  CK(!some.whole && some.pixels == 0b1011 && some.partial);
  // Bits past the target's samples do not count.
  CK(dr::quad_class_of(0x0001'0001'0001'0001ull, 1, 1).whole);
}

TEST(gpu_draw_masked_out_and_quad_variant) {
  const ScopedDraw draw;
  const auto p = pipe(1, 1, false);
  const auto writer = pipe(1, 1, true);
  const auto variant = pipe(1, 1, false);
  dr::State s;
  CK(!s.masked_out_of(p.get()));
  s.set_quad_mask(0);
  CK(s.masked_out_of(p.get()));
  CK(!s.masked_out_of(writer.get()));
  s.set_quad_mask(0x0000'0001'0000'0001ull);
  CK(&s.quad_pipeline_by(*p, [&] { return variant.get(); }) == variant.get());
  CK(s.quad_bits == 0b101);
  variant->rects = true;
  s.set_quad_mask(0x0000'0001'0000'0000ull);
  CK(&s.quad_pipeline_by(*p, [&] { return variant.get(); }) == p.get());
  s.set_pipeline(0);
  CK(s.quad_class(*p).whole);
}

TEST(gpu_draw_set_tables_and_constants) {
  const ScopedDraw draw;
  dr::State s;
  s.set_table(false, 2, 0x31);
  CK(s.table_slots[0].size() == 3 && s.table_slots[0][2].described.kind == dr::Described::Kind::Persistent);
  s.table_slots[0][2].built->made = true;
  s.set_table(false, 2, 0x30);  // a fill noted: a new table, the list before stands
  CK(s.table_slots[0][2].described.kind == dr::Described::Kind::Transient && s.table_slots[0][2].built->prior);
  const std::array<u32, 2> words = {7, 9};
  s.set_constants(true, 1, words, 3);
  const auto* c = std::get_if<dr::RootConstants>(&s.compute[1]);
  CK(c != nullptr && c->words.size() == 5 && c->words[3] == 7 && c->words[4] == 9 && c->words[0] == 0);
  CK(s.user_value(true, 1, shader::RootType::Constants, 4) == 9);
  CK(s.user_value(true, 1, shader::RootType::Constants, 9) == 0);
  CK(s.user_value(false, 2, shader::RootType::Table, 0) == 0);  // no bound heap
  CK(s.user_value(false, 7, static_cast<shader::RootType>(0x103), 0) == 0);
}

TEST(gpu_draw_replay_sets_again) {
  const ScopedDraw draw;
  g_said.clear();
  dr::State s;
  s.set_topology(nullptr, 5);
  s.set_stencil_ref(nullptr, 3);
  s.upload_block(0x1000, 0x100);
  s.upload_blocks[0].copy = dr::UploadBlock::Copy{};
  s.host_pipeline = 9;
  g_said.clear();
  s.replay(nullptr);
  CK(g_said == " z o0- t5 r3");
  CK(s.part == 1 && !s.upload_blocks[0].copy && s.host_pipeline == 0);
}

TEST(gpu_draw_helpers) {
  const ScopedDraw draw;
  const auto p = pipe(1, 1, false);
  const std::array<u32, 3> g = dr::groups_of(*p, {17, 8, 3});
  CK(g[0] == 3 && g[1] == 1 && g[2] == 3);
  CK(!dr::group_base(*p));
  p->compute = true;
  const auto b = dr::group_base(*p);
  CK(b && b->first == 2 && b->second == 3);
  CK(dr::entry_kind(1u << 16 | 5) == dr::ViewKind::Uav && dr::entry_kind(2u << 16) == dr::ViewKind::Cbv);
  const u32 w = dr::walked(0xFFFF'FFFFu, dr::Entry{0, false, dr::Lasts::Opening, dr::Own::View});
  CK(dr::own_of(w) == dr::Own::View && dr::lasts_of(w) == dr::Lasts::Opening && (w & dr::kOwed) == 0);
  dr::Built built;
  built.words.resize(100);
  built.entries = {dr::kOwed | 70, 3, dr::kOwed | 1};
  built.owe();
  CK(built.owed == 2 && built.owes(70) && built.owes(1) && !built.owes(3) && !built.owes(500));
  const std::array<u32, 6> read_only = {40, 3, 1, 0, 0, 0};
  CK(dr::depth_state(nullptr, &read_only) == dr::kDepthRead);
  const std::array<u32, 6> stencil = {45, 3, 1, 0, 0, 0};
  CK(dr::depth_state(nullptr, &stencil) == dr::kDepthWrite);
  const std::array<u32, 6> own = {0, 3, 1, 0, 0, 0};
  CK(dr::depth_state(nullptr, &own) == dr::kDepthRead);
  CK(dr::depth_state(nullptr, nullptr) == dr::kDepthWrite);
}

TEST(gpu_draw_set_table_layout_cache) {
  const ScopedDraw draw;
  // Enable the production layout cache path via a stub host_list_id hook.
  dr::DrawHooks h = dr::draw_hooks();
  h.host_list_id = [](const dr::HostList*) -> u64 { return 1; };
  dr::set_draw_hooks(h);

  dr::State s;
  // Transient layout L1 (0x30 -> layout 3): build it.
  s.set_table(false, 0, 0x30);
  auto& slot = s.table_slots[0][0];
  dr::Built* const b1 = slot.built.get();
  CK(slot.active_layout == 3 && !b1->prior);
  b1->made = true;

  // Alternate to L2 (0x60 -> layout 6): L1 is stashed, L2 gets a fresh Built.
  s.set_table(false, 0, 0x60);
  dr::Built* const b2 = slot.built.get();
  CK(slot.active_layout == 6 && b2 != b1 && !b2->prior);
  b2->made = true;

  // Return to L1: restores b1 with prior == true.
  s.set_table(false, 0, 0x30);
  CK(slot.active_layout == 3 && slot.built.get() == b1 && b1->prior && !b1->made);
  b1->made = true;

  // Bind L3 (0x90 -> layout 9) without drawing it, then return to L2:
  // L3 must not be stashed in the cache, and L2 restores b2 with prior == true.
  s.set_table(false, 0, 0x90);
  CK(slot.active_layout == 9 && !slot.built->made);
  s.set_table(false, 0, 0x60);
  CK(slot.active_layout == 6 && slot.built.get() == b2 && b2->prior);
  CK(!slot.take_layout(9));
  b2->made = true;

  // Interleave a non-transient table (0x31 -> Persistent): stashes L2 and clears active_layout.
  s.set_table(false, 0, 0x31);
  CK(slot.active_layout == 0 && slot.described.kind == dr::Described::Kind::Persistent);
  // Returning to L2 restores b2 with prior == true.
  s.set_table(false, 0, 0x60);
  CK(slot.active_layout == 6 && slot.built.get() == b2 && b2->prior);
  b2->made = true;

  // tables_done() clears active and cached layouts while keeping pre-allocated Built objects
  // to reuse on the next frame instead of destroying and reallocating them.
  s.tables_gone = false;
  s.tables_done();
  CK(slot.active_layout == 0 && !slot.built->made && !slot.built->prior);
  s.set_table(false, 0, 0x30);
  dr::Built* const next_a = slot.built.get();
  CK(next_a == b2 && !next_a->prior);
  next_a->made = true;
  s.set_table(false, 0, 0x60);
  // Reused the pre-allocated Built from the reset cache slot (b1) without a fresh allocation.
  CK(slot.built.get() == b1 && !slot.built->prior);
}
