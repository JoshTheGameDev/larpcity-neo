// draw.rs's host copies by address (gpu/draw.h, gpu-draw-3): the memo's
// answers, kept and emptied, the upload blocks, the root views' bias, and
// what a list's tables done and its state cleared give back. The refdiff
// mode gpu-draw-copies runs the same functions against the Rust's lines.
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

#include "check.h"
#include "larp/gpu/descriptor_stage.h"
#include "larp/gpu/draw.h"
#include "larp/gpu/shadow_copy.h"

using namespace larp;
namespace dr = larp::gpu::draw;
namespace sh = larp::gpu::shadow;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

int g_finds = 0;
sh::ShadowRef g_copy;

struct RootArgument {
  u32 param = 0;
  dr::Arg kind = dr::Arg::Srv;
  u64 value = 0;
  bool operator==(const RootArgument&) const = default;
};

void hooks() {
  dr::DrawHooks h;
  h.shadow_find = [](u64 a, u64 l) -> dr::ShadowRef {
    ++g_finds;
    return g_copy && g_copy->start <= a && a + l <= g_copy->start + g_copy->len ? g_copy : nullptr;
  };
  h.buffer_gpu = [](const dr::HostRef&) -> u64 { return 0x1000'0004; };
  dr::set_draw_hooks(h);
}

}  // namespace

TEST(gpu_draw_memo_keeps_answers_until_a_change_is_told) {
  hooks();
  g_finds = 0;
  g_copy = sh::Shadow::make(nullptr, nullptr, 0x1000'0000, 0x20000, 0x1000);
  dr::Memo memo;
  CK(memo.find(0x20010, 16, dr::Asker::Vertex) == g_copy);
  CK(memo.find(0x20010, 16, dr::Asker::Vertex) == g_copy);
  CK(g_finds == 1);
  CK(memo.filled == 1);
  // Nothing found: nothing kept.
  CK(memo.find(0x30000, 16, dr::Asker::Index) == nullptr);
  CK(memo.filled == 1);
  gpu::descriptor::stage::changed(0x20000, 0x20001);
  CK(memo.find(0x20010, 16, dr::Asker::Vertex) == g_copy);
  CK(g_finds == 3);
  memo.clear();
  CK(memo.filled == 0);
  g_copy.reset();
  dr::set_draw_hooks({});
}

TEST(gpu_draw_memo_slot_is_the_hash_of_address_and_length) {
  for (const auto& [a, l] : {std::pair<u64, u64>{0, 0}, {0x20010, 16}, {~u64{0}, 1}, {0x1234'5678, 0x9abc}}) {
    const u64 h = (a ^ a >> 17 ^ (l << 29 | l >> 35)) * 0x9E37'79B9'7F4A'7C15ull;
    CK(dr::memo_slot(a, l) == static_cast<usize>(h >> 58));
  }
}

TEST(gpu_draw_address_only_upload_shares_one_fill) {
  const auto saved = dr::draw_hooks();
  static int fills;
  fills = 0;
  dr::DrawHooks h{};
  h.host_list_scratch_view = [](const dr::HostList*, u64 len) -> std::optional<dr::ScratchView> {
    CK(len == 512);
    return dr::ScratchView{std::make_shared<int>(42), 16, 0x12000, nullptr};
  };
  h.host_list_defer_fill = [](const dr::HostList*, u8*, u64 from, usize len, dr::StepFrom step) {
    CK(from == 0x8000 && len == 512 && step == dr::StepFrom::FillUpload);
    ++fills;
  };
  dr::set_draw_hooks(h);
  dr::State s;
  CK(!s.upload_view_gpu(nullptr, 0x8000));
  s.upload_block(0x8000, 512);
  CK(!s.upload_view_gpu(nullptr, 0x7fff) && !s.upload_view_gpu(nullptr, 0x8200));
  CK(fills == 0);
  CK(s.upload_view_gpu(nullptr, 0x8100) == 0x12100);
  CK(s.upload_view_gpu(nullptr, 0x81ff) == 0x121ff);
  REQUIRE(s.upload_blocks.front().copy.has_value());
  std::weak_ptr<void> owner = s.upload_blocks.front().copy->buffer;
  CK(owner.use_count() == 1);
  {
    const auto view = s.upload_view(nullptr, 0x8100);
    REQUIRE(view.has_value());
    CK(std::get<1>(*view) == 272 && std::get<2>(*view) == 0x12100 && std::get<3>(*view) == 256);
    CK(owner.use_count() == 2 && fills == 1);
  }
  s.clear();
  CK(owner.expired() && !s.upload_view_gpu(nullptr, 0x8100));
  dr::set_draw_hooks(saved);
}

TEST(gpu_draw_upload_blocks_answer_inside_and_bias_their_views) {
  hooks();
  dr::State s;
  s.upload_block(0x8000, 0x100);
  s.upload_block(0x9000, 0);
  CK(s.upload_blocks.size() == 1);
  CK(s.in_upload_block(0x8000) && s.in_upload_block(0x80ff) && !s.in_upload_block(0x8100));
  // No scratch memory: no view.
  CK(!s.upload_view(nullptr, 0x8010).has_value());
  CK(!s.upload_view_gpu(nullptr, 0x8010));
  std::vector<dr::Root> roots{dr::RootView{0x8013, 0}, std::monostate{}, dr::RootView{0x20021, 0}};
  CK(dr::view_bias(roots, s.upload_blocks, 0, [](u64) { return dr::ShadowRef(); }) == 3);
  CK(dr::view_bias(roots, s.upload_blocks, 1, [](u64) { return dr::ShadowRef(); }) == 0);
  CK(dr::view_bias(roots, s.upload_blocks, 7, [](u64) { return dr::ShadowRef(); }) == 0);
  const sh::ShadowRef c = sh::Shadow::make(nullptr, nullptr, 0x1000'0000, 0x20000, 0x1000);
  // (0x1000'0021 - 0x1000'0004) & 15
  CK(dr::view_bias(roots, s.upload_blocks, 2, [&](u64) { return c; }) == 13);
  s.clear();
  CK(s.upload_blocks.empty());
  dr::set_draw_hooks({});
}

TEST(gpu_draw_flat_tables_hold_and_release_buffers) {
  hooks();
  dr::State s;
  auto buffer = std::make_shared<int>(5);
  std::weak_ptr<int> live = buffer;
  s.persistent[0] = std::make_unique<dr::Built>();
  dr::Built* first = s.persistent[0].get();
  for (u32 i = 0; i < 512; ++i) {
    const u32 slot = i * 4096;
    s.list_views[{0x1000, slot}] = i;
    first->constants.insert_or_assign(slot, dr::TableConstants{buffer, slot, 4});
    if (i != 0) s.persistent[slot] = std::make_unique<dr::Built>();
  }
  buffer.reset();
  CK(s.persistent[0].get() == first && !live.expired());
  usize seen = 0;
  std::as_const(s.list_views).for_each([&](auto& key, auto& value) {
    static_assert(std::is_const_v<std::remove_reference_t<decltype(key)>>);
    static_assert(std::is_const_v<std::remove_reference_t<decltype(value)>>);
    const auto* c = first->constants.find(value * 4096);
    CK(c && c->buffer && c->offset == key.second && c->size == 4);
    ++seen;
  });
  CK(seen == 512);
  s.list_views.reserve(16384);
  s.persistent.reserve(16384);
  s.tables_done();
  CK(live.expired());
  CK(s.persistent.capacity() == 0 && s.list_views.capacity() == 0);
  CK(s.built_pool.size() == dr::kBuiltPoolMost);
  for (const auto& item : s.built_pool) CK(item && item->constants.empty());
  s.clear();
  dr::set_draw_hooks({});
}

TEST(gpu_draw_root_cbv_at_binds_its_address_or_the_zeros_buffer) {
  const auto saved = dr::draw_hooks();
  static std::vector<RootArgument> calls;
  calls.clear();
  dr::DrawHooks h{};
  h.root_argument = [](const dr::HostList*, bool, u32 param, dr::Arg kind, u64 value) {
    calls.push_back(RootArgument{param, kind, value});
  };
  h.shadow_zeros = [] { return std::optional<u64>{0x9000}; };
  dr::set_draw_hooks(h);
  dr::Sent sent;
  CK(dr::root_cbv_at(sent, nullptr, std::nullopt, 9, false));
  CK(dr::root_cbv_at(sent, nullptr, 0xa000, 10, false));
  // The same zeros at the same parameter are not set again.
  CK(dr::root_cbv_at(sent, nullptr, std::nullopt, 9, false));
  CK(calls.size() == 2 && calls[0] == RootArgument{9, dr::Arg::Cbv, 0x9000} &&
     calls[1] == RootArgument{10, dr::Arg::Cbv, 0xa000});
  dr::set_draw_hooks(dr::DrawHooks{});
  dr::Sent none;
  CK(!dr::root_cbv_at(none, nullptr, std::nullopt, 9, false));
  dr::set_draw_hooks(saved);
}

TEST(gpu_draw_tables_done_gives_back_once_and_clear_forgets) {
  hooks();
  g_copy = sh::Shadow::make(nullptr, nullptr, 0x1000'0000, 0x20000, 0x1000);
  dr::State s;
  CK(s.memo.find(0x20000, 4, dr::Asker::RootCbv) != nullptr);
  s.singles.second.push_back(3);
  s.list_views[{1, 2}] = 4;
  s.persistent[5] = std::make_unique<dr::Built>();
  s.input_vertex = dr::InputKey{{1, 2}, 3, 4, 5};
  s.tables_done();
  CK(s.memo.filled == 0 && !s.input_vertex && s.tables_gone);
  CK(s.singles.second.empty() && s.list_views.empty() && s.persistent.empty());
  CK(s.built_pool.size() == 1);
  s.clear();
  CK(!s.tables_gone && s.built_pool.size() == 1);
  g_copy.reset();
  dr::set_draw_hooks({});
}
