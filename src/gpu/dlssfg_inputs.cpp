// dlssfg.rs (larp-gpu 06c7b857), part 2: the frame's inputs (746-983). See dlssfg.h.
#include <d3d12.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <utility>

#include "larp/core/log.h"
#include "larp/gpu/dlssfg.h"
#include "larp/gpu/hudless.h"
#include "larp/gpu/list.h"
#include "larp/gpu/queue.h"

namespace larp::gpu::dlssfg {

namespace {

constexpr auto kRelaxed = std::memory_order_relaxed;
constexpr std::string_view kModule = "larp_gpu::dlssfg";
// D3D12_RESOURCE_STATE_COPY_DEST, COPY_SOURCE.
constexpr i32 kCopyDest = 0x400;
constexpr u32 kCopySource = 0x800;

const DlssfgCalls& calls() { return dlssfg_calls(); }

void say(int level, const std::string& text) {
  if (calls().log) {
    calls().log(level, text);
    return;
  }
  const Level l = level >= 3 ? Level::Error : level == 2 ? Level::Warn : level == 1 ? Level::Info : Level::Debug;
  log_text(l, kModule, text);
}

void release(ID3D12Resource* texture) {
  if (texture != nullptr && calls().release) calls().release(texture);
}

std::pair<D3D12_RESOURCE_DESC, TextureKey> describe(ID3D12Resource* texture) {
  D3D12_RESOURCE_DESC desc{};
  if (calls().desc) calls().desc(texture, &desc);
  return {desc, TextureKey{desc.Width, desc.Height, static_cast<i32>(desc.Format)}};
}

// As the title's, less what only its own use needs: a copy is written by copies and read by the feature.
D3D12_RESOURCE_DESC like(D3D12_RESOURCE_DESC desc) {
  desc.Alignment = 0;
  desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(static_cast<i32>(desc.Flags) &
                                                 static_cast<i32>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL));
  return desc;
}

// Our copies for a depth and a motion vector texture of the title: an idle ring slot if the key matches, else a new
// allocation (resetting the ring on key change).
std::shared_ptr<InputCopies> input_copies(ID3D12Resource* depth, ID3D12Resource* vectors) {
  const auto [depth_desc, depth_key] = describe(depth);
  const auto [vectors_desc, vectors_key] = describe(vectors);
  const std::array<TextureKey, 2> key{depth_key, vectors_key};
  detail::InputState& s = detail::inputs_state();
  std::array<std::shared_ptr<InputCopies>, kInputRingSize> dropped{};
  std::shared_ptr<InputCopies> picked;
  bool warn_exhausted = false;
  {
    std::lock_guard held(s.copies_lock);
    if (s.copies_key != key) {
      dropped.swap(s.copies_ring);
      s.copies_key = key;
      s.copies_next = 0;
    }
    std::optional<usize> free_idx;
    for (usize offset = 0; offset < kInputRingSize; ++offset) {
      const usize idx = (s.copies_next + offset) % kInputRingSize;
      if (!s.copies_ring[idx] || s.copies_ring[idx].use_count() == 1) {
        free_idx = idx;
        break;
      }
    }
    if (free_idx) {
      const usize idx = *free_idx;
      if (!s.copies_ring[idx]) {
        auto made = std::make_shared<InputCopies>();
        made->depth = texture(like(depth_desc), kInputRest);
        if (made->depth == nullptr) return nullptr;
        made->vectors = texture(like(vectors_desc), kInputRest);
        if (made->vectors == nullptr) return nullptr;  // the depth copy is let go with `made`
        made->made_for = key;
        s.copies_made.fetch_add(1, kRelaxed);
        say(0, std::format("frame generation: copies of the frame's depth and motion vectors made slot={} depth={}x{} "
                           "format {} motion_vectors={}x{} format {}",
                           idx, depth_key.width, depth_key.height, depth_key.format, vectors_key.width, vectors_key.height,
                           vectors_key.format));
        s.copies_ring[idx] = std::move(made);
      }
      picked = s.copies_ring[idx];
      s.copies_next = (idx + 1) % kInputRingSize;
    } else {
      warn_exhausted = !s.ring_exhausted_said.exchange(true, kRelaxed);
    }
  }
  if (warn_exhausted) {
    say(2, std::format("frame generation: InputCopies ring exhausted ({} slots in flight; said once)", kInputRingSize));
  }
  return picked;
}

void push_submitted(detail::InputState& s, Inputs&& inputs) {
  std::lock_guard held_submitted(s.submitted_lock);
  while (s.submitted.size() >= kSubmittedCap) {
    // Propagate reset from an evicted unconsumed entry to the next oldest entry.
    const bool dropped_reset = s.submitted.front().reset;
    s.submitted.pop_front();
    if (dropped_reset && !s.submitted.empty()) s.submitted.front().reset = true;
  }
  s.submitted.push_back(std::move(inputs));
}

}  // namespace

bool Inputs::valid_sampling_inputs() const noexcept {
  if (!copies || !copies->depth || !copies->vectors) return false;
  const auto fits = [](const std::array<u32, 2>& used, const TextureKey& made) {
    return used[0] != 0 && used[1] != 0 && used[0] <= made.width && used[1] <= made.height;
  };
  return fits(render, copies->made_for[0]) && fits(vectors_size, copies->made_for[1]) &&
         std::isfinite(jitter[0]) && std::isfinite(jitter[1]) &&
         std::isfinite(vectors_scale[0]) && std::isfinite(vectors_scale[1]);
}

InputCopies::~InputCopies() {
  release(depth);
  release(vectors);
}

namespace detail {
InputState& inputs_state() noexcept {
  static InputState s;
  return s;
}

void reset_inputs_for_tests() {
  InputState& s = inputs_state();
  {
    std::lock_guard held(s.pending_lock);
    while (!s.pending.empty()) s.pending.erase(s.pending.begin());
  }
  s.pending_any.store(false, kRelaxed);
  {
    std::deque<Inputs> taken;
    {
      std::lock_guard held(s.submitted_lock);
      taken.swap(s.submitted);
    }
  }
  {
    std::array<std::shared_ptr<InputCopies>, kInputRingSize> taken{};
    {
      std::lock_guard held(s.copies_lock);
      taken.swap(s.copies_ring);
      s.copies_key = {};
      s.copies_next = 0;
    }
    for (auto& slot : taken) slot.reset();
  }
  s.copied.store(0, kRelaxed);
  s.unsubmitted.store(0, kRelaxed);
  s.copies_made.store(0, kRelaxed);
  s.texture_said.store(false, kRelaxed);
  s.ring_exhausted_said.store(false, kRelaxed);
}
}  // namespace detail

ID3D12Resource* texture(const D3D12_RESOURCE_DESC& desc, i32 state) {
  if (!calls().create_texture) return nullptr;
  std::optional<std::expected<ID3D12Resource*, std::string>> made = calls().create_texture(&desc, state);
  if (!made) return nullptr;  // no host
  if (!made->has_value()) {
    if (!detail::inputs_state().texture_said.exchange(true, kRelaxed)) {
      say(2, std::format("frame generation: a texture of ours could not be made (said once) error={} width={} "
                         "height={} format={}",
                         made->error(), desc.Width, desc.Height, static_cast<i32>(desc.Format)));
    }
    return nullptr;
  }
  ID3D12Resource* t = **made;
  if (t != nullptr && calls().texture_made) calls().texture_made(t);
  return t;
}

void dispatched(const list::HostList* list, object::This title_list, const Dispatched& d) {
  // Streamline's frame generation (slfg) tags the same copies.
  if (generated_each() == 0) {
    const bool live = calls().slfg_live && calls().slfg_live();
    if (!(live && asked() != 0)) return;
  }
  ID3D12Resource* depth = calls().host_resource ? calls().host_resource(d.depth) : nullptr;
  ID3D12Resource* vectors = calls().host_resource ? calls().host_resource(d.vectors) : nullptr;
  if (depth == nullptr || vectors == nullptr) return;
  std::shared_ptr<InputCopies> copies = input_copies(depth, vectors);
  if (!copies) return;
  if (calls().uses) {
    calls().uses(list, d.depth, kCopySource);
    calls().uses(list, d.vectors, kCopySource);
  }
  if (calls().cardzones_own) calls().cardzones_own(list, kCardInputs);
  std::vector<barriers::Texture> before_copy;
  std::vector<barriers::Texture> after_copy;
  if (calls().layout_now && calls().list_record_textures) {
    const auto check_layout = [&](object::This res_obj, ID3D12Resource* res) {
      if (const std::optional<u32> layout = calls().layout_now(list, res_obj);
          layout && !barriers::detail::holds(*layout, barriers::kAccessCopySource)) {
        const auto [to, from] = barriers::around(res, barriers::kWhole, *layout, barriers::kAccessCopySource);
        before_copy.push_back(to);
        after_copy.push_back(from);
      }
    };
    check_layout(d.depth, depth);
    check_layout(d.vectors, vectors);
  }
  if (!before_copy.empty()) calls().list_record_textures(list, before_copy);
  // The title's two textures in the layouts it hands them to its upscaler in, which shaders read and so a copy may
  // (barriers); our two, which every list leaves in their state of rest.
  if (calls().transitions) calls().transitions(list, copies->depth, copies->vectors, kInputRest, kCopyDest);
  if (calls().copy_resource) {
    calls().copy_resource(list, copies->depth, depth);
    calls().copy_resource(list, copies->vectors, vectors);
  }
  if (calls().transitions) calls().transitions(list, copies->depth, copies->vectors, kCopyDest, kInputRest);
  if (!after_copy.empty()) calls().list_record_textures(list, after_copy);
  if (calls().hold) calls().hold(list, std::shared_ptr<void>(copies));
  detail::InputState& s = detail::inputs_state();
  s.copied.fetch_add(1, kRelaxed);
  Inputs inputs;
  inputs.copies = std::move(copies);
  inputs.render = {d.render[0], d.render[1]};
  inputs.vectors_size = d.vectors_at_output ? std::array<u32, 2>{d.upscale[0], d.upscale[1]}
                                            : std::array<u32, 2>{d.render[0], d.render[1]};
  inputs.vectors_scale = {d.vectors_scale[0], d.vectors_scale[1]};
  inputs.jitter = {d.jitter[0], d.jitter[1]};
  inputs.reset = d.reset;
  inputs.planes = {d.planes[0], d.planes[1]};
  inputs.fov = d.fov;
  inputs.depth_inverted = d.depth_inverted;
  inputs.vectors_jittered = d.vectors_jittered;
  inputs.vectors_at_output = d.vectors_at_output;
  if (const CameraSource read = camera_source()) inputs.camera = read();
  const usize key = reinterpret_cast<usize>(title_list);
  std::lock_guard held(s.pending_lock);
  // A list may record another upscaler dispatch before it is submitted.
  for (auto it = s.pending.begin(); it != s.pending.end();) {
    if (it->first == key) {
      it = s.pending.erase(it);
    } else {
      ++it;
    }
  }
  if (s.pending.size() >= 8) {
    s.pending.erase(s.pending.begin());
    s.unsubmitted.fetch_add(1, kRelaxed);
  }
  s.pending.emplace_back(key, std::move(inputs));
  s.pending_any.store(true, kRelaxed);
}

void discard_recording(object::This list) {
  detail::InputState& s = detail::inputs_state();
  if (!s.pending_any.load(kRelaxed)) return;
  std::lock_guard held(s.pending_lock);
  (void)take_pending(s.pending, reinterpret_cast<usize>(list));
  s.pending_any.store(!s.pending.empty(), kRelaxed);
}

void submitted(std::span<const object::This> lists) {
  detail::InputState& s = detail::inputs_state();
  if (!s.pending_any.load(kRelaxed)) return;
  std::lock_guard held(s.pending_lock);
  for (object::This list : lists) {
    if (std::optional<Inputs> inputs = take_pending(s.pending, reinterpret_cast<usize>(list))) {
      push_submitted(s, std::move(*inputs));
    }
  }
  s.pending_any.store(!s.pending.empty(), kRelaxed);
}

std::shared_ptr<void> hold_submitted(std::span<const object::This> lists) {
  detail::InputState& s = detail::inputs_state();
  if (!s.pending_any.load(kRelaxed)) return nullptr;
  std::vector<Inputs> detached;
  {
    std::lock_guard held(s.pending_lock);
    for (object::This list : lists) {
      if (std::optional<Inputs> inputs = take_pending(s.pending, reinterpret_cast<usize>(list))) {
        detached.push_back(std::move(*inputs));
      }
    }
    s.pending_any.store(!s.pending.empty(), kRelaxed);
  }
  if (detached.empty()) return nullptr;
  return std::make_shared<std::vector<Inputs>>(std::move(detached));
}

void commit_held(std::shared_ptr<void> held) {
  if (!held) return;
  auto* detached = static_cast<std::vector<Inputs>*>(held.get());
  detail::InputState& s = detail::inputs_state();
  for (Inputs& inputs : *detached) {
    push_submitted(s, std::move(inputs));
  }
}

void install_inputs() noexcept {
  list::ListHooks l = list::list_hooks();
  l.dlssfg_discard_recording = [](object::This list) { discard_recording(list); };
  list::set_list_hooks(l);
  queue::QueueHooks q = queue::queue_hooks();
  q.dlssfg_submitted = [](std::span<const object::This> lists) { submitted(lists); };
  q.dlssfg_hold_submitted = [](std::span<const object::This> lists) { return hold_submitted(lists); };
  q.dlssfg_commit_held = [](std::shared_ptr<void> held) { commit_held(std::move(held)); };
  queue::set_queue_hooks(q);
  hudless::HudlessHooks h = hudless::hudless_hooks();
  h.dlssfg_texture = [](const D3D12_RESOURCE_DESC* desc, u32 state) -> ID3D12Resource* {
    return desc == nullptr ? nullptr : texture(*desc, static_cast<i32>(state));
  };
  hudless::set_hudless_hooks(h);
}

}  // namespace larp::gpu::dlssfg
