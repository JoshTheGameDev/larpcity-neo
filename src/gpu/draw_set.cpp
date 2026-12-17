// See gpu/draw.h. Port of larp-gpu draw.rs at 06c7b857, gpu-draw-4: what the
// title sets on a list (the quad sample mask and what it does to a draw, the
// heaps, the root arguments, the vertex and index buffers, the targets), what
// a new or foreign-touched host list is given again (`replay`,
// `after_foreign`), the user-data values of the root arguments, and the small
// helpers of the dispatch and table paths (`groups_of`, `group_base`,
// `entry_kind`, `walked`, `Built::owe`).
#include <algorithm>
#include <array>
#include <bit>
#include <format>
#include <mutex>
#include <span>
#include <string>

#include "larp/core/log.h"
#include "larp/gpu/descriptor.h"
#include "larp/gpu/draw.h"
#include "larp/gpu/host_shader.h"
#include "larp/gpu/pipeline.h"
#include "larp/gpu/resource.h"
#include "larp/gpu/rr.h"
#include "larp/shader/emit/shader.h"

namespace larp::gpu::draw {

namespace {

constexpr const char* kModule = "larp_gpu::draw";

object::This as_this(usize p) noexcept { return reinterpret_cast<object::This>(p); }

// The Rust's `once!`: said the first time only, per call site.
void once(std::once_flag& flag, const std::string& text) {
  std::call_once(flag, [&] { log_text(Level::Warn, kModule, text); });
}

bool host_present() {
  const auto& h = draw_hooks();
  return h.host_present != nullptr && h.host_present();
}

}  // namespace

// ---- The quad sample mask ----

void State::set_quad_mask(u64 mask) {
  quad_mask = mask;
  quad_classed.reset();
}

Quad State::quad_class(const pipeline::HostPipeline& p) {
  if (!quad_mask) return Quad{};
  // The mask and the pipeline's samples and sample mask say it all: kept
  // until the title sets either.
  const usize key = reinterpret_cast<usize>(&p);
  if (quad_classed && quad_classed->first == key) return quad_classed->second;
  const Quad c = quad_class_of(*quad_mask, p.samples, p.sample_mask);
  quad_classed = std::pair<usize, Quad>{key, c};
  return c;
}

Quad quad_class_of(u64 mask, u32 samples, u32 sample_mask) noexcept {
  // Only the target's samples count: bit 0 alone for one sample.
  const u32 all = samples >= 16 ? 0xffffu : (u32{1} << samples) - 1;
  std::array<u32, 4> fields{};
  for (u32 i = 0; i < 4; ++i) fields[i] = static_cast<u32>(mask >> (16 * i)) & all;
  if (std::ranges::all_of(fields, [&](u32 f) { return f == (sample_mask & all); })) return Quad{};
  u32 pixels = 0;
  bool partial = false;
  for (u32 i = 0; i < 4; ++i) {
    pixels |= u32{fields[i] != 0} << i;
    partial = partial || (fields[i] != 0 && fields[i] != all);
  }
  return Quad{false, pixels, partial};
}

bool State::masked_out() {
  if (!quad_mask) return false;
  return masked_out_of(pipeline::host_pipeline(as_this(pipeline)));
}

bool State::masked_out_of(const pipeline::HostPipeline* p) {
  if (!quad_mask || p == nullptr) return false;
  const Quad c = quad_class(*p);
  if (c.whole || c.pixels != 0) return false;
  if (p->stages.empty()) return true;
  const pipeline::Translated& t = p->stages.front().translated();
  return !(t.stores || t.stores_images);
}

const pipeline::HostPipeline& State::quad_pipeline(const pipeline::HostPipeline& p) {
  return quad_pipeline_by(p, [this] { return pipeline::quad_pipeline(as_this(pipeline)); });
}

const pipeline::HostPipeline& State::quad_take(const pipeline::HostPipeline& p, const Quad& c,
                                               const pipeline::HostPipeline* v) {
  // (the same geometry stage, or none, as the draw was checked for)
  if (v != nullptr && v->rects == p.rects && v->mesh == p.mesh) {
    quad_bits = c.pixels;
    return *v;
  }
  return p;
}

// ---- Heaps and root arguments ----

void State::set_heaps(std::span<const object::This> now) {
  heaps = {0, 0};
  heap_tables = {};
  for (const object::This h : now) {
    if (h != nullptr) heaps[descriptor::samplers(descriptor::heap_of(h)) ? 1 : 0] = reinterpret_cast<usize>(h);
  }
}

std::vector<Root>& State::roots(bool cs) noexcept { return cs ? this->compute : graphics; }
const std::vector<Root>& State::roots_ref(bool cs) const noexcept { return cs ? this->compute : graphics; }

void State::set_table(bool cs, u32 slot, u64 handle) {
  auto& slots = table_slots[cs ? 1 : 0];
  const usize s = slot;
  if (slots.size() <= s) slots.resize(s + 1);
  SlotTable& at = slots[s];
  const auto& h = draw_hooks();
  const std::optional<u64> layout = h.tablefill_noted != nullptr ? h.tablefill_noted(handle) : std::nullopt;
  // Production has a host list id hook; the refdiff/unit mocks keep the single list form.
  const bool cache_layouts = h.host_list_id != nullptr;
  const auto recycle = [&](std::unique_ptr<Built> old) {
    if (!old) return;
    old->reuse();
    if (built_pool.size() < kBuiltPoolMost) built_pool.push_back(std::move(old));
  };
  const auto take_pooled = [&]() -> std::unique_ptr<Built> {
    if (!built_pool.empty()) {
      std::unique_ptr<Built> b = std::move(built_pool.back());
      built_pool.pop_back();
      return b;
    }
    return std::make_unique<Built>();
  };
  const auto stash = [&](u64 old_layout, std::unique_ptr<Built> active, std::unique_ptr<Built>& reuse_into) {
    SlotTable::CachedLayout* cached = nullptr;
    for (SlotTable::CachedLayout& c : at.layout_cache) {
      if (c.layout == 0) {
        if (cached == nullptr || (!reuse_into && !cached->built && c.built)) cached = &c;
        if (reuse_into || cached->built) break;
      }
    }
    if (cached == nullptr) {
      cached = &at.layout_cache[at.layout_cache_next % SlotTable::kLayoutCache];
      ++at.layout_cache_next;
    }
    // A slot emptied by reset_built() or evicted holds a Built we can reuse or pool.
    if (cached->built) {
      if (!reuse_into) {
        cached->built->reuse();
        reuse_into = std::move(cached->built);
      } else {
        recycle(std::move(cached->built));
      }
    }
    cached->layout = old_layout;
    cached->built = std::move(active);
  };
  if (layout) {
    const u64 next_layout = *layout;
    if (cache_layouts && at.active_layout != next_layout) {
      // Keep the Built list of the layout being left, so alternating layouts at this root
      // slot can each carry from their own last fill.
      std::unique_ptr<Built> next = at.take_layout(next_layout);
      if (at.active_layout != 0 && at.built->made) {
        stash(at.active_layout, std::move(at.built), next);
        at.built = next ? std::move(next) : take_pooled();
      } else if (next) {
        recycle(std::move(at.built));
        at.built = std::move(next);
      } else {
        at.built->reuse();
      }
      at.active_layout = next_layout;
    }
    // (Whether the list of the fill before stands: a build from it.) With the
    // layout cache, a Built restored by take_layout can be from a fill several
    // binds ago, not the one just before: stand_by trusts none of it, carrying
    // only when layout, part, list, live, heap and counts.moved all match, and
    // then entry by entry only where the record is the same.
    at.built->prior = at.built->made;
    at.table = handle;
    at.described = Described{Described::Kind::Transient, next_layout};
    at.built->made = false;
  } else if (at.table != handle || at.described.kind == Described::Kind::None) {
    if (cache_layouts && at.active_layout != 0) {
      if (at.built->made) {
        std::unique_ptr<Built> spare;
        stash(at.active_layout, std::move(at.built), spare);
        at.built = spare ? std::move(spare) : take_pooled();
      }
      at.active_layout = 0;
    }
    at.table = handle;
    at.described = h.tablefill_unfilled != nullptr ? h.tablefill_unfilled(handle) : Described{};
    at.built->made = false;
  }
  set_root(roots(cs), slot, RootTable{handle});
}

void State::set_view(bool cs, u32 slot, u64 address, u64 size) {
  set_root(roots(cs), slot, RootView{address, size});
}

void State::set_constants(bool cs, u32 slot, std::span<const u32> values, u32 offset) {
  std::vector<Root>& r = roots(cs);
  const usize s = slot;
  if (s >= r.size() || !std::holds_alternative<RootConstants>(r[s])) set_root(r, slot, RootConstants{});
  if (auto* c = std::get_if<RootConstants>(&r[s])) {
    const usize end = usize{offset} + values.size();
    if (c->words.size() < end) c->words.resize(end, 0);
    std::ranges::copy(values, c->words.begin() + offset);
    if (cs && c->words.size() >= 51 && rr::ready()) rr::note_view(c->words);
  }
}

void State::set_vertex_buffers(u32 start, std::span<const VertexView> views) {
  input_vertex.reset();
  for (usize i = 0; i < views.size(); ++i) {
    const usize at = usize{start} + i;
    if (at < vertex.size()) vertex[at] = views[i];
  }
}

void State::clear_vertex_buffers(u32 start, u32 count) {
  input_vertex.reset();
  for (usize i = start; i < vertex.size() && i < usize{start} + count; ++i) vertex[i] = VertexView{};
}

void State::set_index_buffer(const IndexView* view) {
  input_index.reset();
  index = view != nullptr ? *view : IndexView{};
}

// ---- Targets ----

u32 depth_state(ID3D12Resource* texture, const std::array<u32, 6>* desc) {
  // D16_UNORM and D32_FLOAT: depth formats without a stencil plane.
  constexpr std::array<u32, 2> kOnePlane = {55, 40};
  if (desc == nullptr) return kDepthWrite;
  u32 format = (*desc)[0];
  if (format == 0) {
    // A view without a format has its texture's own.
    const auto& h = draw_hooks();
    format = h.texture_format != nullptr ? h.texture_format(texture) : 0;
  }
  // D3D12_DSV_FLAG_READ_ONLY_DEPTH and _STENCIL.
  u32 needed = 1;
  if (std::ranges::find(kOnePlane, format) == kOnePlane.end()) needed |= 2;
  return ((*desc)[2] & needed) == needed ? kDepthRead : kDepthWrite;
}

void State::set_targets(const HostList* list, std::span<const u64> handles, u64 depth_now) {
  if (!host_present()) return;
  target_handles.assign(handles.begin(), handles.end());
  depth_handle = depth_now;
  targets_set = true;
  target_views.clear();
  for (const u64 h : handles) {
    if (std::optional<descriptor::RtvRecord> record = descriptor::rtv_record(h)) {
      target_views.push_back(*record);
    } else {
      static std::once_flag flag;
      once(flag, std::format("render target: no recorded view handle={:#x}", h));
    }
  }
  depth_view = descriptor::dsv_record(depth_now);
  if (depth_view && resource::depth_and_unordered(depth_view->resource)) {
    resource::g_depth_unordered[1].fetch_add(1, std::memory_order_relaxed);
  }
  targets_viewed(list);
  if (list != nullptr && depth != 0 && rr::gbuffer::active()) {
    const usize want = rr::gbuffer::expected_slots();
    if (want > 0 && target_views.size() == want && want <= 8) {
      std::array<std::pair<usize, u32>, 8> slots{};
      for (usize i = 0; i < want; ++i) {
        const descriptor::RtvRecord& rec = target_views[i];
        const auto words = rec.target_words();
        slots[i] = {reinterpret_cast<usize>(rec.resource), words ? (*words)[0] : 0u};
      }
      rr::gbuffer::bound(std::span<const std::pair<usize, u32>>(slots.data(), want), depth);
    }
  }
  if (targets.size() == 1 && depth != 0 && list != nullptr && rr::ready()) {
    rr::snapshot_before_transparency(*list, targets[0], depth);
  }
}

void State::targets_viewed(const HostList* list) {
  if (!host_present()) return;
  const auto& h = draw_hooks();
  targets_noted.reset();
  targets.clear();
  std::vector<usize> rtvs = std::move(scratch.rtvs);
  rtvs.clear();
  for (const descriptor::RtvRecord& record : target_views) {
    ID3D12Resource* const texture = resource::host_resource(record.resource);
    if (texture == nullptr) {
      // A typed null view (or a target without a host copy) still takes its
      // slot: left out, the next live target would move into it and the
      // pixel shader's outputs reach the wrong targets.
      // shortcut: a view without a description or a format has no null view
      // to stand for it and is left out, as before.
      const std::optional<std::array<u32, 6>> null = record.target_words();
      if (null && (*null)[0] != 0 && (*null)[1] != 0) {
        rtvs.push_back(h.host_rtv(static_cast<u32>(rtvs.size()), nullptr, &*null));
      }
      continue;
    }
    targets.push_back(reinterpret_cast<usize>(record.resource));
    const std::optional<std::array<u32, 6>> desc = record.target_words();
    rtvs.push_back(h.host_rtv(static_cast<u32>(rtvs.size()), texture, desc ? &*desc : nullptr));
  }
  depth = 0;
  depth_state = kDepthWrite;
  std::optional<usize> dsv;
  if (depth_view) {
    if (ID3D12Resource* const texture = resource::host_resource(depth_view->resource)) {
      depth = reinterpret_cast<usize>(depth_view->resource);
      const std::optional<std::array<u32, 6>> desc = depth_view->depth_words();
      depth_state = draw::depth_state(texture, desc ? &*desc : nullptr);
      dsv = h.host_dsv(texture, desc ? &*desc : nullptr);
    }
  }
  u64 key = depth;
  for (const usize t : targets) key = std::rotl(key, 17) ^ t;
  targets_key = key << 2 | 2;
  if (h.targets != nullptr) h.targets(list, rtvs, dsv ? &*dsv : nullptr);
  scratch.rtvs = std::move(rtvs);
}

// ---- A new host list, or one something else recorded into ----

void State::replay(const HostList* list) {
  const auto& h = draw_hooks();
  if (h.cardzones_own_start != nullptr) h.cardzones_own_start(list);
  part += 1;
  for (UploadBlock& block : upload_blocks) block.copy.reset();
  set_again(list);
}

void State::after_foreign(const HostList* list) { set_again(list); }

void State::set_again(const HostList* list) {
  host_pipeline = 0;
  host_roots = {0, 0};
  host_heaps = {0, 0};
  input_vertex.reset();
  input_index.reset();
  if (targets_set) {
    targets_viewed(list);
  } else {
    // The title set none: none of ours stays set (the depth target of the
    // pass that draws a twin into its depth plane).
    if (draw_hooks().targets != nullptr) draw_hooks().targets(list, {}, nullptr);
  }
  if (topology_set) emit_topology(list, topology);
  if (!viewports.empty()) draw::viewports(list, viewports);
  if (!scissors.empty()) draw::scissors(list, scissors);
  if (blend) draw::blend_factor(list, &*blend);
  if (stencil) draw::stencil_ref(list, *stencil);
  if (depth_bounds) draw::depth_bounds(list, (*depth_bounds)[0], (*depth_bounds)[1]);
}

// ---- User data ----

u32 State::user_value(bool cs, u8 slot, shader::RootType root, u32 dword) const {
  const std::vector<Root>& r = roots_ref(cs);
  const Root* at = slot < r.size() ? &r[slot] : nullptr;
  const bool other = root != shader::RootType::Constants && root != shader::RootType::Descriptor &&
                     root != shader::RootType::Table && root != shader::RootType::ImmediateSampler &&
                     root != shader::RootType::ResourceHeap && root != shader::RootType::SamplerHeap;
  if (at != nullptr && root == shader::RootType::Table) {
    if (const auto* t = std::get_if<RootTable>(at)) {
      if (const std::optional<u64> start = heap_start_of(t->handle)) return static_cast<u32>(t->handle - *start);
      static std::once_flag flag;
      once(flag, std::format("descriptor table: outside the bound heaps, read as 0 handle={:#x}", t->handle));
      return 0;
    }
  }
  if (at != nullptr && root == shader::RootType::Constants) {
    if (const auto* c = std::get_if<RootConstants>(at)) return dword < c->words.size() ? c->words[dword] : 0;
  }
  // The host's own (host_word): no root argument.
  if (other) return 0;
  static std::once_flag flag;
  once(flag, std::format("root argument: a shader reads one the title did not set, it reads 0 slot={}", slot));
  return 0;
}

std::optional<u64> State::heap_start_of(u64 handle) const {
  for (const usize h : heaps) {
    if (h == 0) continue;
    const descriptor::Heap& heap = descriptor::heap_of(as_this(h));
    if (descriptor::index_of(heap, handle)) return descriptor::start_of(heap);
  }
  return std::nullopt;
}

// ---- Dispatch and table helpers ----

std::array<u32, 3> groups_of(const pipeline::HostPipeline& p, std::array<u32, 3> threads) {
  if (p.stages.empty()) return threads;
  const std::optional<std::array<u32, 3>>& group = p.stages.front().translated().threads;
  if (!group || std::ranges::find(*group, 0u) != group->end()) {
    static std::once_flag flag;
    once(flag, std::format("dispatch: counted in threads, of a program without a thread-group size; the counts are "
                           "dispatched as groups pipeline={}",
                           p.name));
    return threads;
  }
  std::array<u32, 3> out{};
  for (usize d = 0; d < 3; ++d) out[d] = threads[d] / (*group)[d] + (threads[d] % (*group)[d] != 0 ? 1 : 0);
  return out;
}

std::optional<std::pair<u32, u32>> group_base(const pipeline::HostPipeline& p) {
  if (!p.compute || p.stages.empty()) return std::nullopt;
  const pipeline::Stage& stage = p.stages.front();
  if (!stage.user_data) return std::nullopt;
  const u32 param = stage.user_data->first;
  const auto base = static_cast<shader::RootType>(larp::shader::emit::shader::kUserGroupBase);
  for (const UserData& u : stage.translated().host.user_data) {
    if (u.root == base) return std::pair<u32, u32>{param, u.index};
  }
  return std::nullopt;
}

ViewKind entry_kind(u32 entry) noexcept {
  switch (entry >> kTableClassShift & 3) {
    case kTableSrv: return ViewKind::Srv;
    case kTableUav: return ViewKind::Uav;
    default: return ViewKind::Cbv;
  }
}

u32 walked(u32 entry, const Entry& found) noexcept {
  return (entry & ~(u32{3} << kOwnShift | kOwed | u32{3} << kLastsShift)) |
         static_cast<u32>(found.own) << kOwnShift | (found.owed ? kOwed : 0) |
         static_cast<u32>(found.lasts) << kLastsShift;
}

void Built::owe() {
  owing.assign((words.size() + 63) / 64, 0);
  owed = 0;
  for (const u32 e : entries) {
    if ((e & kOwed) != 0) {
      const usize k = e & kTableIndex;
      owing[k / 64] |= u64{1} << (k % 64);
      owed += 1;
    }
  }
}

bool Built::owes(u32 k) const noexcept { return k / 64 < owing.size() && (owing[k / 64] & u64{1} << (k % 64)) != 0; }

}  // namespace larp::gpu::draw
