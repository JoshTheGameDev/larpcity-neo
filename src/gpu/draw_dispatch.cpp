// draw.rs's State::dispatch and State::dispatch_mesh (gpu-draw-8c) with the
// layer's modules. See draw_dispatch.h.
#include "larp/gpu/draw_dispatch.h"

#include <atomic>
#include <cstring>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include "larp/core/log.h"
#include "larp/gpu/barriers.h"
#include "larp/gpu/descriptor.h"
#include "larp/gpu/descriptor_host.h"
#include "larp/gpu/descriptor_stage.h"
#include "larp/gpu/dof.h"
#include "larp/gpu/draw_bind.h"
#include "larp/gpu/pipeline.h"
#include "larp/gpu/resource.h"
#include "larp/gpu/rr.h"

namespace larp::gpu::draw {

namespace {

constexpr const char* kModule = "larp_gpu::draw";

// The Rust's `once!`: said the first time only, per call site.
void warn_once(std::once_flag& flag, const std::string& text) {
  std::call_once(flag, [&] { log_text(Level::Warn, kModule, text); });
}

object::This as_this(usize p) noexcept { return reinterpret_cast<object::This>(p); }

// The asks of dispatch and dispatch_mesh: the layer's modules, and the hooks
// of the commands and of those not ported yet (host.rs's HostList, query.rs's
// recording half).
struct DispatchReal {
  using Mesh = ID3D12GraphicsCommandList6*;
  const DrawHooks& h = draw_hooks();

  static bool is_skipped(usize p) { return pipeline::is_skipped(as_this(p)); }
  static bool is_builder(usize p) { return pipeline::is_builder(as_this(p)); }
  static const pipeline::HostPipeline* host_pipeline(usize p) { return pipeline::host_pipeline(as_this(p)); }
  static void dropped() noexcept { counters::dropped.fetch_add(1, std::memory_order_relaxed); }
  static void dispatched() noexcept { counters::dispatched.fetch_add(1, std::memory_order_relaxed); }
  static void drawn() noexcept { counters::drawn.fetch_add(1, std::memory_order_relaxed); }
  static bool bind(State& st, const HostList* list, const pipeline::HostPipeline& p, bool compute) {
    return draw::bind(st, list, p, compute);
  }
  static void exposure_wait(const HostList* list, const pipeline::HostPipeline& p) {
    for (const auto& stage : p.stages)
      if (stage.shader) barriers::exposure_wait(list, stage.shader->hash);
  }
  static std::array<u32, 3> groups_of(const pipeline::HostPipeline& p, std::array<u32, 3> threads) {
    return draw::groups_of(p, threads);
  }
  static std::optional<std::pair<u32, u32>> group_base(const pipeline::HostPipeline& p) {
    return draw::group_base(p);
  }
  template <class F>
  void note_program(const HostList* list, F&& what) const {
    if (h.host_list_note_program == nullptr) return;
    using Fn = std::remove_reference_t<F>;
    h.host_list_note_program(list, [](const void* c) -> std::string { return (*static_cast<const Fn*>(c))(); },
                             &what);
  }
  void compute_root_constant(const HostList* list, u32 param, u32 value, u32 dword) const {
    if (h.compute_root_constant != nullptr) h.compute_root_constant(list, param, value, dword);
  }
  void dispatch(const HostList* list, u32 x, u32 y, u32 z) const {
    if (h.dispatch != nullptr) h.dispatch(list, x, y, z);
  }
  std::optional<Mesh> mesh_commands(const HostList* list) const {
    Mesh l6 = h.mesh_commands != nullptr ? h.mesh_commands(list) : nullptr;
    if (l6 == nullptr) return std::nullopt;
    return l6;
  }
  void dispatch_mesh(Mesh l6, u32 x, u32 y, u32 z) const {
    if (h.dispatch_mesh != nullptr) h.dispatch_mesh(l6, x, y, z);
  }
  bool queries_open(const HostList* list) const {
    return h.host_list_queries_open != nullptr && h.host_list_queries_open(list);
  }
  void query_drawn(const HostList* list, bool ran) const {
    if (h.query_drawn != nullptr) h.query_drawn(list, ran);
  }
  static void once_builder() {
    static std::once_flag flag;
    warn_once(flag,
              "ray-tracing structure builder: a stage of the console's is dispatched (its calls are not hooked), not "
              "run");
  }
  static void once_no_pipeline(usize p) {
    static std::once_flag flag;
    warn_once(flag, std::format("dispatch: dropped, no host pipeline pipeline={:#x}", p));
  }
  static void once_graphics() {
    static std::once_flag flag;
    warn_once(flag, "dispatch: dropped, with a graphics pipeline");
  }
  static void once_mesh_cut(u32 groups) {
    static std::once_flag flag;
    warn_once(flag, std::format("a mesh dispatch over 65,535 groups is cut to 65,535 groups={}", groups));
  }
};

std::optional<descriptor::View> resolve_table_view(const State& state, bool compute, u8 slot, u32 offset_dwords) {
  const auto& r = state.roots_ref(compute);
  if (slot >= r.size()) return std::nullopt;
  const auto* tbl = std::get_if<RootTable>(&r[slot]);
  if (tbl == nullptr || tbl->handle == 0) return std::nullopt;
  const u64 handle = tbl->handle + u64{offset_dwords} * 4ull;
  auto v = descriptor::view(handle);
  if (!v) {
    if (const auto rec = descriptor::staged_record(handle)) {
      const auto got = descriptor::stage::take(*rec, state.live);
      if (got.kind == descriptor::stage::Got::Kind::Staged && got.taken) {
        v = got.taken->view();
      } else if ((got.kind == descriptor::stage::Got::Kind::Direct ||
                  got.kind == descriptor::stage::Got::Kind::Other) &&
                 got.view) {
        v = *got.view;
      }
    }
  }
  return v;
}

bool probe_view_words(const State& state, bool compute, u8 slot, u32 table_offset_dwords, u64 byte_offset,
                      std::span<u32> out) {
  const auto v = resolve_table_view(state, compute, slot, table_offset_dwords);
  if (!v) return false;
  const u64 want = u64{out.size()} * 4ull;
  u64 addr = 0;
  if (const auto* c = std::get_if<descriptor::Constant>(&*v)) {
    if (byte_offset + want > u64{c->size}) return false;
    addr = c->address;
  } else {
    const auto range = descriptor::host::buffer_range(*v);
    if (!range || byte_offset + want > range->second) return false;
    addr = range->first;
  }
  const auto& h = draw_hooks();
  if (h.host_read_into == nullptr) return false;
  return h.host_read_into(addr + byte_offset, std::span<u8>(reinterpret_cast<u8*>(out.data()), out.size_bytes()));
}

std::optional<usize> resolve_table_resource(const State& state, bool compute, u8 slot, u32 offset_dwords) {
  auto v = resolve_table_view(state, compute, slot, offset_dwords);
  if (!v) return std::nullopt;
  if (auto placed = descriptor::host::placed_texture(*v)) v = *placed;
  if (const auto* s = std::get_if<descriptor::Shader>(&*v)) return s->resource;
  if (const auto* u = std::get_if<descriptor::Unordered>(&*v)) return u->resource;
  return std::nullopt;
}

std::string summarize_compute_roots(const State& state) {
  const auto& r = state.roots_ref(true);
  std::string out = "roots=[";
  for (usize i = 0; i < r.size(); ++i) {
    if (i != 0) out += ',';
    if (const auto* tbl = std::get_if<RootTable>(&r[i])) {
      out += std::format("{}:T({:#x})", i, tbl->handle);
    } else if (const auto* rv = std::get_if<RootView>(&r[i])) {
      out += std::format("{}:V({:#x})", i, rv->address);
    } else if (const auto* rc = std::get_if<RootConstants>(&r[i])) {
      out += std::format("{}:C({})", i, rc->words.size());
    } else {
      out += std::format("{}:-", i);
    }
  }
  out += ']';
  return out;
}

std::string inspect_table_slot(const State& state, u8 slot, u32 offset_dwords) {
  const auto& r = state.roots_ref(true);
  if (slot >= r.size()) return std::format("slot {} out_of_range({})", slot, r.size());
  const auto* tbl = std::get_if<RootTable>(&r[slot]);
  if (tbl == nullptr) return std::format("slot {} not_table", slot);
  if (tbl->handle == 0) return std::format("slot {} null_handle", slot);
  const u64 handle = tbl->handle + u64{offset_dwords} * 4ull;
  const bool has_view = descriptor::view(handle).has_value();
  const bool has_staged = descriptor::staged_record(handle).has_value();
  return std::format("view={} staged={}", has_view, has_staged);
}

struct ProbedSlot {
  usize resource = 0;
  bool is_uav = false;
  bool has_hold = false;
  bool has_copy = false;
  u32 fmt = 0;
  u64 w = 0;
  u64 h = 0;
  const char* kind = "none";
};

bool is_hit_distance_format(u32 fmt) noexcept {
  return fmt == 39u || fmt == 41u || fmt == 53u || fmt == 54u;
}

ProbedSlot probe_hit_texture_slot(const State& state, u8 root_slot, u32 offset_dwords) {
  ProbedSlot out;
  auto v = resolve_table_view(state, true, root_slot, offset_dwords);
  if (!v) return out;
  if (auto placed = descriptor::host::placed_texture(*v)) v = *placed;
  if (const auto* u = std::get_if<descriptor::Unordered>(&*v)) {
    out.kind = "U";
    out.is_uav = true;
    out.resource = u->resource;
  } else if (const auto* s = std::get_if<descriptor::Shader>(&*v)) {
    out.kind = "S";
    out.resource = s->resource;
  } else if (std::holds_alternative<descriptor::Constant>(*v)) {
    out.kind = "C";
    return out;
  } else if (std::holds_alternative<descriptor::Placed>(*v)) {
    out.kind = "P";
    return out;
  } else {
    out.kind = "O";
    return out;
  }
  if (out.resource == 0) return out;
  resource::TextureHold pinned(out.resource);
  if (!pinned) return out;
  out.has_hold = true;
  const auto copy = resource::host_copy_made(pinned.get());
  if (!copy || copy->texture == nullptr) return out;
  out.has_copy = true;
  out.fmt = rr::detail::resource_format(copy->texture);
  const auto [w, h] = rr::detail::resource_size(copy->texture);
  out.w = w;
  out.h = h;
  return out;
}

std::optional<usize> probe_cached_or_scan_hit(const State& state, std::atomic<i32>& cached_slot,
                                              bool skip_tlas_offsets) {
  const i32 cached = cached_slot.load(std::memory_order_relaxed);
  if (cached >= 0) {
    const u8 root_slot = static_cast<u8>(cached >> 16);
    const u32 off = static_cast<u32>(cached & 0xFFFF);
    const ProbedSlot p = probe_hit_texture_slot(state, root_slot, off);
    if (p.has_copy && is_hit_distance_format(p.fmt)) return p.resource;
  }
  std::optional<usize> srv_candidate;
  i32 srv_slot = -1;
  for (u32 off = 0; off <= 248u; off += 8u) {
    if (skip_tlas_offsets && (off == 8u || off == 32u || off == 56u)) continue;
    const ProbedSlot p = probe_hit_texture_slot(state, 1, off);
    if (!p.has_copy || !is_hit_distance_format(p.fmt)) continue;
    if (p.is_uav) {
      cached_slot.store(static_cast<i32>((1 << 16) | static_cast<i32>(off)), std::memory_order_relaxed);
      return p.resource;
    }
    if (!srv_candidate) {
      srv_candidate = p.resource;
      srv_slot = static_cast<i32>((1 << 16) | static_cast<i32>(off));
    }
  }
  if (srv_candidate) {
    cached_slot.store(srv_slot, std::memory_order_relaxed);
  }
  return srv_candidate;
}

std::string summarize_table_textures(const State& state, u8 root_slot, u32 max_dwords) {
  std::string out;
  for (u32 off = 0; off <= max_dwords; off += 8u) {
    const ProbedSlot p = probe_hit_texture_slot(state, root_slot, off);
    if (p.resource == 0) continue;
    if (!out.empty()) out += ' ';
    if (p.has_copy) {
      out += std::format("{}/{}:{}:{:#x}:f{}:{}x{}", root_slot, off, p.kind, p.resource, p.fmt, p.w, p.h);
    } else {
      out += std::format("{}/{}:{}:{:#x}:hold={}", root_slot, off, p.kind, p.resource, p.has_hold);
    }
  }
  return out.empty() ? std::string("none") : out;
}

}  // namespace

void observe_rr_dispatch(const State& state, const pipeline::HostPipeline& p) {
  if (!rr::ready()) return;
  for (const pipeline::Stage& s : p.stages) {
    if (!s.shader) continue;
    const std::string_view hash = s.shader->hash;
    if (hash.size() != 16 || (hash[0] != '7' && hash[0] != '6' && hash[0] != 'f' && hash[0] != 'd')) continue;
    if (hash == "71883e40620a567a") {
      std::array<u32, 120> words{};
      const bool read_ok = probe_view_words(state, true, 1, 152, 0, words);
      const std::span<const u32> view_words = read_ok ? std::span<const u32>(words) : std::span<const u32>{};
      const bool has_cam = !view_words.empty() && rr::View::of_constants(view_words).has_value();
      if (!view_words.empty()) rr::note_view(view_words);
      const ProbedSlot hit_probe = probe_hit_texture_slot(state, 1, 16);
      const std::optional<usize> resource =
          (hit_probe.has_copy && is_hit_distance_format(hit_probe.fmt)) ? std::optional<usize>{hit_probe.resource}
                                                                        : std::nullopt;
      if (resource) {
        rr::note_hit_distance_fallback(*resource);
      }
      static std::atomic<bool> diag_7188{false};
      if (rr::diag_enabled() && !diag_7188.exchange(true, std::memory_order_relaxed)) {
        const bool has_read = draw_hooks().host_read_into != nullptr;
        log_text(Level::Info, kModule,
                 std::format("rr observe {}: {} cam_slot=({}) words={} cam={} read_hook={} hit_slot=({}) hit_res={}",
                             hash, summarize_compute_roots(state), inspect_table_slot(state, 1, 152), view_words.size(),
                             has_cam, has_read, inspect_table_slot(state, 1, 16),
                             resource ? std::format("{:#x}", *resource) : std::string("none")));
      }
    } else if (hash == "63381c3250b287fa" || hash == "ff6fdf23ce0b9048") {
      const auto resource = resolve_table_resource(state, true, 1, 56);
      if (resource) {
        rr::note_hit_distance(*resource);
      }
      static std::atomic<bool> diag_6338{false};
      static std::atomic<bool> diag_ff6f{false};
      std::atomic<bool>& diag_flag = (hash[0] == '6') ? diag_6338 : diag_ff6f;
      if (rr::diag_enabled() && !diag_flag.exchange(true, std::memory_order_relaxed)) {
        log_text(Level::Info, kModule,
                 std::format("rr observe {}: {} hit_slot=({}) hit_res={}", hash, summarize_compute_roots(state),
                             inspect_table_slot(state, 1, 56),
                             resource ? std::format("{:#x}", *resource) : std::string("none")));
      }
    } else if (hash == "6d7fe7745ab9c6d8") {
      std::array<u32, 120> words{};
      const bool read_ok = probe_view_words(state, true, 1, 152, 0, words);
      const std::span<const u32> view_words = read_ok ? std::span<const u32>(words) : std::span<const u32>{};
      const bool has_cam = !view_words.empty() && rr::View::of_constants(view_words).has_value();
      if (has_cam) rr::note_view(view_words);
      static std::atomic<i32> hit_slot_6d7f{-1};
      const auto hit = probe_cached_or_scan_hit(state, hit_slot_6d7f, true);
      if (hit) rr::note_hit_distance_fallback(*hit);
      static std::atomic<bool> diag_6d7f{false};
      if (rr::diag_enabled() && !diag_6d7f.exchange(true, std::memory_order_relaxed)) {
        const ProbedSlot p16 = probe_hit_texture_slot(state, 1, 16);
        log_text(Level::Info, kModule,
                 std::format("rr observe {}: {} cam_slot=({}) words={} cam={} hit16=({}:res={:#x},hold={},copy={},"
                             "fmt={},size={}x{}) scanned_hit={} t0=[{}] t1=[{}]",
                             hash, summarize_compute_roots(state), inspect_table_slot(state, 1, 152), view_words.size(),
                             has_cam, p16.kind, p16.resource, p16.has_hold, p16.has_copy, p16.fmt, p16.w, p16.h,
                             hit ? std::format("{:#x}", *hit) : std::string("none"),
                             summarize_table_textures(state, 0, 120), summarize_table_textures(state, 1, 248)));
      }
    } else if (hash == "7168dd781ca7efb9" || hash == "dce085c07b9414b6" || hash == "6fad2980c2774c90") {
      static std::atomic<i32> hit_slot_7168{-1};
      static std::atomic<i32> hit_slot_dce0{-1};
      static std::atomic<i32> hit_slot_6fad{-1};
      std::atomic<i32>& cached = (hash[0] == '7') ? hit_slot_7168 : (hash[0] == 'd' ? hit_slot_dce0 : hit_slot_6fad);
      const auto hit = probe_cached_or_scan_hit(state, cached, false);
      if (hit) rr::note_hit_distance_fallback(*hit);
      static std::atomic<bool> diag_7168{false};
      static std::atomic<bool> diag_dce0{false};
      static std::atomic<bool> diag_6fad{false};
      std::atomic<bool>& diag_flag = (hash[0] == '7') ? diag_7168 : (hash[0] == 'd' ? diag_dce0 : diag_6fad);
      if (rr::diag_enabled() && !diag_flag.exchange(true, std::memory_order_relaxed)) {
        log_text(Level::Info, kModule,
                 std::format("rr observe {}: {} scanned_hit={} t1=[{}]", hash, summarize_compute_roots(state),
                             hit ? std::format("{:#x}", *hit) : std::string("none"),
                             summarize_table_textures(state, 1, 248)));
      }
    }
  }
}

void observe_rr_shadow_diag(const State& state, const pipeline::HostPipeline& p, bool indirect) {
  if (!rr::diag_enabled()) return;
  for (const pipeline::Stage& s : p.stages) {
    if (!s.shader) continue;
    const std::string_view hash = s.shader->hash;
    if (hash == "559d9f0184e15fe3") {
      static std::atomic<bool> logged{false};
      if (!logged.exchange(true, std::memory_order_relaxed)) {
        log_text(Level::Info, kModule,
                 std::format("rr shadow diag {} (TraceShadowRays_Checkerboard): indirect={} {} t0=[{}] t1=[{}]",
                             hash, indirect, summarize_compute_roots(state), summarize_table_textures(state, 0, 120),
                             summarize_table_textures(state, 1, 248)));
      }
    } else if (hash == "0ea6fac38d096770") {
      static std::atomic<bool> logged{false};
      if (!logged.exchange(true, std::memory_order_relaxed)) {
        log_text(Level::Info, kModule,
                 std::format("rr shadow diag {} (DenoiseShadowMaskLDSPacked): indirect={} {} t0=[{}] t1=[{}]",
                             hash, indirect, summarize_compute_roots(state), summarize_table_textures(state, 0, 120),
                             summarize_table_textures(state, 1, 248)));
      }
    }
  }
}

void dispatch(State& state, const HostList* list, u32 x, u32 y, u32 z, bool threads) {
  DispatchReal a;
  if (dof::skip_enabled()) {
    if (const pipeline::HostPipeline* const p = a.host_pipeline(state.pipeline);
        p != nullptr && p->compute && !a.is_skipped(state.pipeline) && !a.is_builder(state.pipeline) &&
        !p->stages.empty() && p->stages.front().shader && dof::skip_program(p->stages.front().shader->hash)) {
      static std::atomic<bool> logged{false};
      if (!logged.exchange(true, std::memory_order_relaxed)) {
        const dof::Program* const dp = dof::program(p->stages.front().shader->hash);
        log_text(Level::Info, kModule,
                 std::format("DoF skip: dropping compute pass {} ({})", p->stages.front().shader->hash,
                             dp ? dp->name : "unknown"));
      }
      return;
    }
  }
  if (rr::ready() || rr::any_rt_area_disabled() || rr::diag_enabled() || rr::skip_list_active()) {
    if (const pipeline::HostPipeline* const p = a.host_pipeline(state.pipeline);
        p != nullptr && p->compute && !a.is_skipped(state.pipeline) && !a.is_builder(state.pipeline)) {
      if (!p->stages.empty() && p->stages.front().shader &&
          rr::skip_compute_dispatch(p->stages.front().shader->hash)) {
        return;
      }
      if (rr::ready()) observe_rr_dispatch(state, *p);
      if (rr::diag_enabled()) observe_rr_shadow_diag(state, *p, false);
    }
  }
  dispatch_by(a, state, list, x, y, z, threads);
}

void dispatch_mesh(State& state, const HostList* list, u32 x) {
  DispatchReal a;
  dispatch_mesh_by(a, state, list, x);
}

std::string program_text(const State& state, std::string_view kind) {
  DispatchReal a;
  return program_text_by(a, state, kind);
}

void queried(const State& state, const HostList* list, bool ran) {
  DispatchReal a;
  queried_by(a, state, list, ran);
}

}  // namespace larp::gpu::draw
