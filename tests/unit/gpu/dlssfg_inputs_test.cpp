// dlssfg.rs part 2, the frame's inputs: the Rust's own test (a discarded recording), a dispatch's inputs from its
// list to the present, and install_inputs' wiring; the calls table and every hook table saved and restored.
#include <d3d12.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "check.h"
#include "larp/gpu/dlssfg.h"
#include "larp/gpu/hudless.h"
#include "larp/gpu/list.h"
#include "larp/gpu/queue.h"

using namespace larp;
namespace fg = larp::gpu::dlssfg;
namespace gpu = larp::gpu;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

gpu::object::This this_of(uintptr_t n) { return reinterpret_cast<gpu::object::This>(n); }
ID3D12Resource* res(uintptr_t n) { return reinterpret_cast<ID3D12Resource*>(n); }

std::vector<uintptr_t> g_released;
std::vector<std::shared_ptr<void>> g_held;
uintptr_t g_next = 1000;

struct Calls {
  fg::DlssfgCalls before = fg::dlssfg_calls();
  Calls() {
    fg::DlssfgCalls c;
    c.log = [](int, const std::string&) {};
    c.host_resource = [](gpu::object::This r) -> ID3D12Resource* { return res(reinterpret_cast<uintptr_t>(r) + 100); };
    c.desc = [](ID3D12Resource*, D3D12_RESOURCE_DESC* out) {
      *out = D3D12_RESOURCE_DESC{};
      out->Width = 64;
      out->Height = 32;
      out->Format = DXGI_FORMAT_R32_FLOAT;
    };
    c.create_texture = [](const D3D12_RESOURCE_DESC*, i32) -> std::optional<std::expected<ID3D12Resource*, std::string>> {
      return res(g_next++);
    };
    c.release = [](ID3D12Resource* t) { g_released.push_back(reinterpret_cast<uintptr_t>(t)); };
    c.hold = [](const gpu::list::HostList*, std::shared_ptr<void> thing) { g_held.push_back(std::move(thing)); };
    fg::set_dlssfg_calls(c);
    fg::detail::reset_for_tests();
  }
  ~Calls() {
    g_held.clear();
    fg::detail::reset_for_tests();
    fg::set_dlssfg_calls(before);
  }
};

fg::Dispatched dispatch(bool reset) {
  fg::Dispatched d;
  d.depth = this_of(1);
  d.vectors = this_of(2);
  d.render[0] = 1280;
  d.render[1] = 720;
  d.upscale[0] = 2560;
  d.upscale[1] = 1440;
  d.vectors_at_output = true;
  d.reset = reset;
  return d;
}

}  // namespace

TEST(dlssfg_a_discarded_recording_has_no_inputs_when_its_list_is_reused) {
  std::vector<std::pair<usize, std::string>> pending{{1, "discarded recording"}, {2, "another list"}};
  CK(fg::take_pending(pending, 1) == std::optional<std::string>("discarded recording"));
  CK(fg::take_pending(pending, 1) == std::nullopt);
  CK(fg::take_pending(pending, 2) == std::optional<std::string>("another list"));
}

TEST(dlssfg_a_dispatchs_inputs_go_from_its_list_to_the_present) {
  Calls calls;
  g_released.clear();
  g_next = 1000;
  const auto* list = reinterpret_cast<const gpu::list::HostList*>(uintptr_t{7});
  fg::detail::InputState& s = fg::detail::inputs_state();
  // Nothing asked: nothing copied.
  fg::dispatched(list, this_of(50), dispatch(true));
  CK(s.pending.empty() && !s.pending_any.load() && g_held.empty());
  fg::detail::state().generated_each.store(1);
  fg::dispatched(list, this_of(50), dispatch(true));
  CK(s.pending.size() == 1 && s.pending_any.load() && g_held.size() == 1);
  CK(s.copies_made.load() == 1 && s.copied.load() == 1);
  CK(s.pending[0].second.vectors_size == (std::array<u32, 2>{2560, 1440}));
  // A second in-flight dispatch with the same textures gets a distinct ring slot so GPU copies cannot race.
  fg::dispatched(list, this_of(51), dispatch(false));
  CK(s.pending.size() == 2 && s.copies_made.load() == 2);
  CK(s.pending[0].second.copies.get() != s.pending[1].second.copies.get());
  fg::discard_recording(this_of(51));
  CK(s.pending.size() == 1);
  const gpu::object::This lists[] = {this_of(9), this_of(50)};
  fg::submitted(lists);
  CK(s.pending.empty() && !s.pending_any.load() && s.submitted && s.submitted->reset);
  // A dispatch no present took: its reset still counts.
  fg::dispatched(list, this_of(52), dispatch(false));
  const gpu::object::This next[] = {this_of(52)};
  fg::submitted(next);
  CK(s.submitted && s.submitted->reset);
  // Released with the last share, depth first.
  g_held.clear();
  CK(g_released.empty());
  fg::detail::reset_inputs_for_tests();
  CK(g_released == (std::vector<uintptr_t>{1000, 1001, 1002, 1003, 1004, 1005}));
}

TEST(dlssfg_input_copies_ring_reuses_idle_slots_and_resets_on_key_change) {
  Calls calls;
  g_released.clear();
  g_next = 2000;
  const auto* list = reinterpret_cast<const gpu::list::HostList*>(uintptr_t{7});
  fg::detail::InputState& s = fg::detail::inputs_state();
  fg::detail::state().generated_each.store(1);

  std::set<const fg::InputCopies*> unique;
  for (usize i = 0; i < fg::kInputRingSize; ++i) {
    fg::dispatched(list, this_of(100 + i), dispatch(false));
    unique.insert(s.pending.back().second.copies.get());
  }
  CK(unique.size() == fg::kInputRingSize);
  CK(s.copies_made.load() == fg::kInputRingSize);

  // Release all pending and command-list holds so every ring slot drops to use_count == 1.
  for (usize i = 0; i < fg::kInputRingSize; ++i) fg::discard_recording(this_of(100 + i));
  g_held.clear();
  CK(g_released.empty());

  // Subsequent dispatches reuse existing slots without allocating new textures.
  for (usize i = 0; i < fg::kInputRingSize; ++i) {
    fg::dispatched(list, this_of(200 + i), dispatch(false));
    CK(unique.contains(s.pending.back().second.copies.get()));
    fg::discard_recording(this_of(200 + i));
    g_held.clear();
  }
  CK(s.copies_made.load() == fg::kInputRingSize);

  // Key change drops the previous ring and allocates a fresh slot.
  fg::DlssfgCalls c = fg::dlssfg_calls();
  c.desc = [](ID3D12Resource*, D3D12_RESOURCE_DESC* out) {
    *out = D3D12_RESOURCE_DESC{};
    out->Width = 128;
    out->Height = 64;
    out->Format = DXGI_FORMAT_R32_FLOAT;
  };
  fg::set_dlssfg_calls(c);
  fg::dispatched(list, this_of(300), dispatch(false));
  CK(s.copies_made.load() == fg::kInputRingSize + 1);
  CK(g_released.size() == fg::kInputRingSize * 2);
}

TEST(dlssfg_input_copies_ring_exhaustion_skips_instead_of_overwriting) {
  Calls calls;
  g_released.clear();
  g_next = 3000;
  const auto* list = reinterpret_cast<const gpu::list::HostList*>(uintptr_t{7});
  fg::detail::InputState& s = fg::detail::inputs_state();
  fg::detail::state().generated_each.store(1);

  const fg::InputCopies* first_slot = nullptr;
  for (usize i = 0; i < fg::kInputRingSize; ++i) {
    fg::dispatched(list, this_of(100 + i), dispatch(false));
    if (i == 0) first_slot = s.pending.front().second.copies.get();
    const gpu::object::This one[] = {this_of(100 + i)};
    fg::submitted(one);
  }
  CK(s.copied.load() == fg::kInputRingSize);
  CK(s.copies_made.load() == fg::kInputRingSize);
  CK(g_held.size() == fg::kInputRingSize);
  CK(s.pending.empty());

  // Ring is full (all 12 slots held by g_held): next dispatch must be skipped rather than overwriting an in-flight slot.
  fg::dispatched(list, this_of(200), dispatch(false));
  CK(s.copied.load() == fg::kInputRingSize);
  CK(s.copies_made.load() == fg::kInputRingSize);
  CK(g_held.size() == fg::kInputRingSize);
  CK(s.pending.empty());
  CK(s.ring_exhausted_said.load());

  // Free slot 0's command-list hold and verify the next dispatch succeeds and reuses slot 0.
  g_held.erase(g_held.begin());
  fg::dispatched(list, this_of(201), dispatch(false));
  CK(s.copied.load() == fg::kInputRingSize + 1);
  CK(s.copies_made.load() == fg::kInputRingSize);
  CK(s.pending.back().second.copies.get() == first_slot);
}

TEST(dlssfg_install_inputs_sets_only_its_three_entries) {
  const gpu::list::ListHooks list_before = gpu::list::list_hooks();
  const gpu::queue::QueueHooks queue_before = gpu::queue::queue_hooks();
  const gpu::hudless::HudlessHooks hudless_before = gpu::hudless::hudless_hooks();
  fg::install_inputs();
  const gpu::list::ListHooks l = gpu::list::list_hooks();
  const gpu::queue::QueueHooks q = gpu::queue::queue_hooks();
  const gpu::hudless::HudlessHooks h = gpu::hudless::hudless_hooks();
  CK(l.dlssfg_discard_recording != nullptr && q.dlssfg_submitted != nullptr && h.dlssfg_texture != nullptr);
  CK(l.cardzones_own_start == list_before.cardzones_own_start);
  CK(l.framewaits_happened_draw == list_before.framewaits_happened_draw);
  CK(q.framewaits_call == queue_before.framewaits_call && q.list_cut == queue_before.list_cut);
  CK(h.dlssfg_generated_each == hudless_before.dlssfg_generated_each);
  // No host: the texture is refused.
  {
    Calls calls;
    fg::DlssfgCalls c = fg::dlssfg_calls();
    c.create_texture = nullptr;
    fg::set_dlssfg_calls(c);
    const D3D12_RESOURCE_DESC desc{};
    CK(h.dlssfg_texture(&desc, 0x40) == nullptr);
  }
  gpu::list::set_list_hooks(list_before);
  gpu::queue::set_queue_hooks(queue_before);
  gpu::hudless::set_hudless_hooks(hudless_before);
}
