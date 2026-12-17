#include "larp/gpu/rr.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <expected>
#include <format>
#include <mutex>
#include <numbers>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "larp/core/log.h"
#include "larp/gpu/dlss_ngx.h"
#include "larp/gpu/host_list.h"
#include "larp/gpu/queue.h"

namespace larp::gpu::rr {
namespace {

constexpr const char* kModule = "larp_gpu::rr";
constexpr u32 kFfxHdr = 1u << 0;
constexpr u32 kFfxDepthInverted = 1u << 3;
constexpr u64 kFreshFrames = 4;
constexpr u64 kGiveUpAfter = 30;
constexpr usize kMaxCachedSizes = 8;
constexpr usize kMaxPreTransEntries = 8;

// Override from settings: 0 = unset (use env), 1 = off, 2 = on.
std::atomic<u8> g_asked_override{0};
std::atomic<u8> g_shadow_bypass_override{0};
std::atomic<u8> g_holefill_bypass_override{0};
std::atomic<bool> g_sr_half_res{false};
std::array<std::atomic<u8>, 3> g_rt_area_override{{0, 0, 0}};
std::atomic<bool> g_given_up{false};
std::atomic<u64> g_failed_in_a_row{0};
std::atomic<u64> g_used{0};
std::atomic<u64> g_fell_back{0};
std::atomic<u8> g_last_taken{0};
std::atomic<u64> g_switches{0};

constexpr usize kMaxHitCandidates = 4;
struct HitSlot {
  usize resource = 0;
  u64 frame = 0;
};
std::mutex g_hit_mu;
std::optional<HitSlot> g_hit_primary;
std::array<HitSlot, kMaxHitCandidates> g_hit_fallbacks{};
usize g_hit_fallback_count = 0;
u64 g_hit_fallback_frame = 0;

std::mutex g_view_mu;
std::optional<View> g_view;
u64 g_view_shader_frame = 0;

std::string_view trim_view(std::string_view s) noexcept {
  const auto is_blank = [](char c) { return c == ' ' || (c >= '\t' && c <= '\r'); };
  while (!s.empty() && is_blank(s.front())) s.remove_prefix(1);
  while (!s.empty() && is_blank(s.back())) s.remove_suffix(1);
  return s;
}

bool iequals(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (usize i = 0; i < a.size(); ++i) {
    const unsigned char ca = static_cast<unsigned char>(a[i]);
    const unsigned char cb = static_cast<unsigned char>(b[i]);
    if (std::tolower(ca) != std::tolower(cb)) return false;
  }
  return true;
}

std::string ascii_lower(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

std::optional<std::string> env_var(const char* name) {
  const char* const raw = std::getenv(name);  // NOLINT(concurrency-mt-unsafe)
  if (raw == nullptr) return std::nullopt;
  return std::string(raw);
}

std::optional<bool> parse_flag(std::optional<std::string_view> value) noexcept {
  if (!value) return std::nullopt;
  const std::string_view t = trim_view(*value);
  if (iequals(t, "1") || iequals(t, "on") || iequals(t, "true") || iequals(t, "yes")) return true;
  if (iequals(t, "0") || iequals(t, "off") || iequals(t, "false") || iequals(t, "no")) return false;
  return std::nullopt;
}

std::optional<bool> env_flag(const char* name) {
  const auto raw = env_var(name);
  if (!raw) return std::nullopt;
  return parse_flag(std::string_view(*raw));
}

bool srgb_format(u32 f) noexcept {
  return f == 29 || f == 72 || f == 75 || f == 78 || f == 91 || f == 93 || f == 99;
}

enum class RoughnessKind : u8 { Packed, Slot, Gloss };
enum class NormalsKind : u8 { Plain, Oct24 };
enum class SpecularKind : u8 { Albedo, F0, F0Squared };

struct Map {
  std::vector<u32> pass;
  usize albedo = 0;
  usize specular = 0;
  SpecularKind specular_kind = SpecularKind::Albedo;
  usize normals = 0;
  NormalsKind normals_kind = NormalsKind::Plain;
  RoughnessKind roughness_kind = RoughnessKind::Packed;
  usize roughness_slot_val = 0;
  std::optional<usize> specular_motion;

  [[nodiscard]] std::vector<std::pair<const char*, usize>> slots() const {
    std::vector<std::pair<const char*, usize>> out = {
        {"albedo", albedo},
        {"specular", specular},
        {"normals", normals},
    };
    if (roughness_kind == RoughnessKind::Slot || roughness_kind == RoughnessKind::Gloss) {
      out.emplace_back("roughness", roughness_slot_val);
    }
    if (specular_motion) out.emplace_back("specmv", *specular_motion);
    return out;
  }

  [[nodiscard]] usize roughness_slot() const noexcept {
    return roughness_kind == RoughnessKind::Packed ? normals : roughness_slot_val;
  }

  [[nodiscard]] bool converts() const noexcept {
    return normals_kind != NormalsKind::Plain || specular_kind != SpecularKind::Albedo ||
           roughness_kind == RoughnessKind::Gloss ||
           (roughness_slot() == normals && roughness_kind != RoughnessKind::Packed) ||
           (albedo < pass.size() && srgb_format(pass[albedo]));
  }

  [[nodiscard]] detail::Kinds kinds() const noexcept {
    return detail::Kinds{
        .oct24 = normals_kind == NormalsKind::Oct24,
        .rough_channel = roughness_kind == RoughnessKind::Packed ? 3u : 0u,
        .gloss = roughness_kind == RoughnessKind::Gloss,
        .specular = specular_kind == SpecularKind::Albedo     ? 0u
                    : specular_kind == SpecularKind::F0       ? 1u
                                                              : 2u,
    };
  }

  [[nodiscard]] std::optional<std::string> plain_normals_refused(u32 fmt) const {
    if (normals_kind == NormalsKind::Plain && fmt != 2 && fmt != 6 && fmt != 10) {
      return std::format("format {} is not RGB16F, RGBA16F or RGBA32F", fmt);
    }
    return std::nullopt;
  }
};

std::expected<u32, std::string> parse_u32(std::string_view s, std::string_view what) {
  s = trim_view(s);
  if (s.empty()) return std::unexpected(std::format("{}: `{}` is not a number", what, s));
  u64 v = 0;
  for (const char c : s) {
    if (c < '0' || c > '9') return std::unexpected(std::format("{}: `{}` is not a number", what, s));
    v = v * 10 + static_cast<u64>(c - '0');
    if (v > 0xFFFF'FFFFull) return std::unexpected(std::format("{}: `{}` overflows", what, s));
  }
  return static_cast<u32>(v);
}

std::expected<std::pair<usize, std::string>, std::string> slot_and_suffix(std::string_view key,
                                                                          std::string_view value) {
  usize digits = 0;
  while (digits < value.size() && std::isdigit(static_cast<unsigned char>(value[digits]))) ++digits;
  if (digits == 0) return std::unexpected(std::format("{}: `{}` is not a slot number", key, value));
  u64 slot = 0;
  for (usize i = 0; i < digits; ++i) {
    slot = slot * 10 + static_cast<u64>(value[i] - '0');
    if (slot > 64) return std::unexpected(std::format("{}: `{}` is not a slot number", key, value));
  }
  return std::pair{static_cast<usize>(slot), ascii_lower(trim_view(value.substr(digits)))};
}

std::expected<Map, std::string> parse_map(std::string_view spec) {
  std::optional<std::vector<u32>> pass;
  std::optional<usize> albedo;
  std::optional<std::pair<usize, SpecularKind>> specular;
  std::optional<std::pair<usize, NormalsKind>> normals;
  std::optional<std::pair<usize, std::string>> roughness;
  std::optional<usize> specular_motion;

  while (!spec.empty()) {
    const usize comma = spec.find(',');
    const std::string_view part = trim_view(spec.substr(0, comma));
    spec.remove_prefix(comma == std::string_view::npos ? spec.size() : comma + 1);
    if (part.empty()) continue;

    const usize colon = part.find(':');
    if (colon == std::string_view::npos) return std::unexpected(std::format("`{}` is not key:value", part));
    const std::string key = ascii_lower(trim_view(part.substr(0, colon)));
    const std::string_view value = trim_view(part.substr(colon + 1));

    const auto plain = [&](std::string_view v) -> std::expected<usize, std::string> {
      const auto parsed = slot_and_suffix(key, v);
      if (!parsed) return std::unexpected(parsed.error());
      if (!parsed->second.empty()) {
        return std::unexpected(std::format("{}: `{}` after the slot means nothing here", key, parsed->second));
      }
      return parsed->first;
    };

    if (key == "pass") {
      std::vector<u32> formats;
      std::string_view rest = value;
      while (true) {
        const usize slash = rest.find('/');
        const std::string_view f = trim_view(rest.substr(0, slash));
        if (f == "_") {
          formats.push_back(0);
        } else {
          const auto num = parse_u32(f, "pass");
          if (!num) return std::unexpected(std::format("pass: `{}` is not a format number", f));
          formats.push_back(*num);
        }
        if (slash == std::string_view::npos) break;
        rest.remove_prefix(slash + 1);
      }
      pass = std::move(formats);
    } else if (key == "albedo") {
      const auto p = plain(value);
      if (!p) return std::unexpected(p.error());
      albedo = *p;
    } else if (key == "specular") {
      const auto parsed = slot_and_suffix(key, value);
      if (!parsed) return std::unexpected(parsed.error());
      SpecularKind kind = SpecularKind::Albedo;
      if (parsed->second == "f0")
        kind = SpecularKind::F0;
      else if (parsed->second == "f0sq")
        kind = SpecularKind::F0Squared;
      else if (!parsed->second.empty())
        return std::unexpected(std::format("specular: `{}` is not f0 or f0sq", parsed->second));
      specular = std::pair{parsed->first, kind};
    } else if (key == "normals") {
      const auto parsed = slot_and_suffix(key, value);
      if (!parsed) return std::unexpected(parsed.error());
      NormalsKind kind = NormalsKind::Plain;
      if (parsed->second == "oct24")
        kind = NormalsKind::Oct24;
      else if (!parsed->second.empty())
        return std::unexpected(std::format("normals: `{}` is not oct24", parsed->second));
      normals = std::pair{parsed->first, kind};
    } else if (key == "roughness") {
      const auto parsed = slot_and_suffix(key, value);
      if (!parsed) return std::unexpected(parsed.error());
      if (parsed->second != "" && parsed->second != "a" && parsed->second != "gloss") {
        return std::unexpected(std::format("roughness: `{}` is not a or gloss", parsed->second));
      }
      roughness = *parsed;
    } else if (key == "specmv") {
      const auto p = plain(value);
      if (!p) return std::unexpected(p.error());
      specular_motion = *p;
    } else {
      return std::unexpected(std::format("unknown key `{}`", key));
    }
  }

  if (!pass) return std::unexpected(std::string("no pass"));
  if (!albedo) return std::unexpected(std::string("no albedo"));
  if (!specular) return std::unexpected(std::string("no specular"));
  if (!normals) return std::unexpected(std::string("no normals"));
  if (!roughness) return std::unexpected(std::string("no roughness"));

  const bool red_free = normals->second == NormalsKind::Oct24;
  RoughnessKind rkind = RoughnessKind::Slot;
  if (roughness->second == "a") {
    if (roughness->first != normals->first) {
      return std::unexpected(std::format("roughness:{}a must match normals slot ({})", roughness->first, normals->first));
    }
    if (red_free) return std::unexpected(std::format("roughness:{}a conflicts with oct24 normals", roughness->first));
    rkind = RoughnessKind::Packed;
  } else {
    if (roughness->first == normals->first && !red_free) {
      return std::unexpected(std::format("roughness:{} collides with plain normals", roughness->first));
    }
    rkind = roughness->second == "gloss" ? RoughnessKind::Gloss : RoughnessKind::Slot;
  }

  Map map;
  map.pass = std::move(*pass);
  map.albedo = *albedo;
  map.specular = specular->first;
  map.specular_kind = specular->second;
  map.normals = normals->first;
  map.normals_kind = normals->second;
  map.roughness_kind = rkind;
  map.roughness_slot_val = roughness->first;
  map.specular_motion = specular_motion;

  for (const auto& [name, slot] : map.slots()) {
    if (slot >= map.pass.size()) {
      return std::unexpected(std::format("{}:{}: slot past pass length {}", name, slot, map.pass.size()));
    }
    if (map.pass[slot] == 0) {
      return std::unexpected(std::format("{}:{}: null slot", name, slot));
    }
  }
  return map;
}

const std::optional<std::expected<Map, std::string>>& configured_map() {
  static const auto* const cell = [] {
    auto* m = new std::optional<std::expected<Map, std::string>>();
    const auto raw = env_var("LARP_RR_GBUFFER");
    const std::string_view spec = trim_view(raw ? std::string_view(*raw) : std::string_view(kBuiltIn));
    if (!iequals(spec, "none")) *m = parse_map(spec);
    return m;
  }();
  return *cell;
}

std::optional<View> current_view() {
  if (env_flag("LARP_RR_CAMERA") == false) return std::nullopt;
  std::optional<View> v;
  {
    std::lock_guard lock(g_view_mu);
    v = g_view;
  }
  if (v && env_flag("LARP_RR_TRANSLATION") == false) {
    v->world_to_view[3] = {0.0f, 0.0f, 0.0f, 1.0f};
  }
  return v;
}

void log_fallback(std::string_view why) {
  g_fell_back.fetch_add(1, std::memory_order_relaxed);
  static std::mutex last_mu;
  static std::string last;
  std::lock_guard lock(last_mu);
  if (last == why) return;
  last = std::string(why);
  LARP_LOG(Warn, kModule, "Ray Reconstruction: fallback; DLSS SR upscales this frame",
           log_arg("why", std::string(why)), log_arg("used", g_used.load(std::memory_order_relaxed)),
           log_arg("fell_back", g_fell_back.load(std::memory_order_relaxed)));
}

// ---- G-buffer pass tracker ----

struct SlotInfo {
  usize resource = 0;
  u32 view_format = 0;
  u32 format = 0;
  u64 width = 0;
  u32 height = 0;
};

struct BoundPass {
  u64 frame = 0;
  usize depth = 0;
  std::vector<usize> slots;
  std::array<u32, 2> size{};
};

std::mutex g_latest_mu;
std::vector<BoundPass> g_latest_entries;
std::atomic<usize> g_last_gbuffer_depth{0};

struct PreTransEntry {
  usize color = 0;
  usize depth = 0;
  u64 frame = 0;
  ID3D12Resource* snap = nullptr;
};

std::mutex g_pre_trans_mu;
std::vector<PreTransEntry> g_pre_trans_ring;

struct PrevCam {
  View view{};
  std::array<f32, 2> planes{};
  f32 fov = 0.0f;
  f32 aspect = 1.0f;
  bool depth_inverted = false;
};

std::mutex g_prev_cam_mu;
std::optional<PrevCam> g_prev_cam;

bool gbuffer_has_depth(usize depth) {
  std::lock_guard lock(g_latest_mu);
  for (const BoundPass& e : g_latest_entries) {
    if (e.depth == depth) return true;
  }
  return false;
}

std::optional<std::array<std::array<f32, 4>, 4>> compute_prev_clip(const View& curr, const PrevCam& prev) noexcept {
  const f32 near_z = std::min(prev.planes[0], prev.planes[1]);
  const f32 far_z = std::max(prev.planes[0], prev.planes[1]);
  const f32 tan_half = std::tan(prev.fov * 0.5f);
  if (!(std::isfinite(near_z) && std::isfinite(far_z) && near_z > 0.0f && far_z > near_z &&
        std::isfinite(prev.fov) && prev.fov > 0.01f && prev.fov < 3.1f && std::isfinite(tan_half) &&
        tan_half > 0.0f && std::isfinite(prev.aspect) && prev.aspect > 0.0f)) {
    return std::nullopt;
  }
  const f32 sx = prev.view.scale[0] > 0.0f ? prev.view.scale[0] : (1.0f / (prev.aspect * tan_half));
  const f32 sy = prev.view.scale[1] > 0.0f ? prev.view.scale[1] : (1.0f / tan_half);
  const f32 a = prev.depth_inverted ? (near_z / (far_z - near_z)) : (far_z / (near_z - far_z));
  const f32 b = (far_z * near_z) / (prev.depth_inverted ? (far_z - near_z) : (near_z - far_z));
  const std::array<std::array<f32, 4>, 4> c_prev = {{
      {sx, 0.0f, 0.0f, 0.0f},
      {0.0f, sy, 0.0f, 0.0f},
      {0.0f, 0.0f, a, -1.0f},
      {0.0f, 0.0f, b, 0.0f},
  }};
  const std::array<f32, 3> delta = {
      curr.position[0] - prev.view.position[0],
      curr.position[1] - prev.view.position[1],
      curr.position[2] - prev.view.position[2],
  };
  std::array<std::array<f32, 4>, 4> m_view{};
  for (usize r = 0; r < 3; ++r) {
    m_view[r] = {prev.view.world_to_view[r][0], prev.view.world_to_view[r][1], prev.view.world_to_view[r][2], 0.0f};
  }
  for (usize c = 0; c < 3; ++c) {
    m_view[3][c] = delta[0] * prev.view.world_to_view[0][c] + delta[1] * prev.view.world_to_view[1][c] +
                   delta[2] * prev.view.world_to_view[2][c];
  }
  m_view[3][3] = 1.0f;

  std::array<std::array<f32, 4>, 4> out{};
  for (usize r = 0; r < 4; ++r) {
    for (usize c = 0; c < 4; ++c) {
      f32 sum = 0.0f;
      for (usize k = 0; k < 4; ++k) sum += m_view[r][k] * c_prev[k][c];
      if (!std::isfinite(sum)) return std::nullopt;
      out[r][c] = sum;
    }
  }
  return out;
}

ID3D12Resource* take_before_transparency(const list::HostList& list, usize color, usize depth, u64 now) {
  if (color == 0 || depth == 0) return nullptr;
  ID3D12Resource* snap = nullptr;
  {
    std::lock_guard lock(g_pre_trans_mu);
    for (usize i = g_pre_trans_ring.size(); i-- > 0;) {
      const PreTransEntry& e = g_pre_trans_ring[i];
      if (e.color == color && e.depth == depth && (now <= e.frame || (now - e.frame) <= kFreshFrames)) {
        snap = e.snap;
        g_pre_trans_ring.erase(g_pre_trans_ring.begin() + static_cast<std::ptrdiff_t>(i));
        break;
      }
    }
  }
  if (snap != nullptr) {
    list.keep_resource(snap);
    detail::release_resource(snap);
  }
  return snap;
}

void record_bound_pass(BoundPass&& b) {
  g_last_gbuffer_depth.store(b.depth, std::memory_order_relaxed);
  std::lock_guard lock(g_latest_mu);
  for (BoundPass& existing : g_latest_entries) {
    if (existing.size == b.size) {
      existing = std::move(b);
      return;
    }
  }
  if (g_latest_entries.size() >= kMaxCachedSizes) {
    auto oldest = std::ranges::min_element(g_latest_entries, {}, &BoundPass::frame);
    if (oldest != g_latest_entries.end()) {
      *oldest = std::move(g_latest_entries.back());
      g_latest_entries.pop_back();
    }
  }
  g_latest_entries.push_back(std::move(b));
}

std::optional<BoundPass> latest_for(std::array<u32, 2> render) {
  std::lock_guard lock(g_latest_mu);
  for (const BoundPass& e : g_latest_entries) {
    if (e.size == render) return e;
  }
  return std::nullopt;
}

std::optional<BoundPass> latest_any() {
  std::lock_guard lock(g_latest_mu);
  const auto it = std::ranges::max_element(g_latest_entries, {}, &BoundPass::frame);
  if (it == g_latest_entries.end()) return std::nullopt;
  return *it;
}

std::string pass_key(std::span<const u32> formats) {
  std::string out = "pass:";
  for (usize i = 0; i < formats.size(); ++i) {
    if (i != 0) out += '/';
    out += formats[i] == 0 ? "_" : std::to_string(formats[i]);
  }
  return out;
}

std::optional<std::array<u32, 2>> fits(std::span<const SlotInfo> slots, const Map& map, bool has_depth) {
  if (!has_depth || slots.size() != map.pass.size()) return std::nullopt;
  for (usize i = 0; i < slots.size(); ++i) {
    const SlotInfo& s = slots[i];
    const u32 expected = map.pass[i];
    const bool ok = (s.resource == 0 && expected == 0) || (s.resource != 0 && s.view_format == expected);
    if (!ok) return std::nullopt;
  }
  std::optional<std::array<u32, 2>> size;
  for (const auto& [name, slot] : map.slots()) {
    (void)name;
    if (slot >= slots.size()) return std::nullopt;
    const SlotInfo& s = slots[slot];
    if (s.resource == 0 || s.width > 0xFFFF'FFFFull) return std::nullopt;
    const std::array<u32, 2> target{static_cast<u32>(s.width), s.height};
    if (!size)
      size = target;
    else if (*size != target)
      return std::nullopt;
  }
  return size;
}

std::expected<ID3D12Resource*, std::string> prepared_texture(const list::HostList& list, usize resource,
                                                            std::string_view name,
                                                            std::vector<resource::TextureHold>& held,
                                                            std::array<u32, 2> least) {
  resource::TextureHold pinned(resource);
  if (!pinned) return std::unexpected(std::format("{}: texture released", name));
  const object::This self = pinned.get();
  held.push_back(std::move(pinned));
  ID3D12Resource* const tex = dlss::input_resource(&list, self);
  if (tex == nullptr) return std::unexpected(std::format("{}: no host copy", name));
  const auto [width, height] = detail::resource_size(tex);
  if (width < u64{least[0]} || height < least[1]) {
    return std::unexpected(
        std::format("{} is {}x{}, smaller than render {}x{}", name, width, height, least[0], least[1]));
  }
  list.keep_resource(tex);
  return tex;
}

}  // namespace

std::optional<View> View::of_constants(std::span<const u32> words) noexcept {
  if (words.size() < 51) return std::nullopt;
  const auto w = [&](usize i) { return std::bit_cast<f32>(words[i]); };
  const auto block = [&](usize at) {
    std::array<std::array<f32, 4>, 4> m{};
    for (usize r = 0; r < 4; ++r) {
      for (usize c = 0; c < 4; ++c) m[r][c] = w(at + r * 4 + c);
    }
    return m;
  };
  const auto rotation = block(0);
  const auto inverse = block(32);
  const auto dot = [](const std::array<f32, 4>& a, const std::array<f32, 4>& b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
  };
  for (usize i = 0; i < 3; ++i) {
    if (rotation[i][3] != 0.0f) return std::nullopt;
    for (usize j = 0; j < 3; ++j) {
      const f32 expected = i == j ? 1.0f : 0.0f;
      if (std::fabs(dot(rotation[i], rotation[j]) - expected) >= 1e-3f) return std::nullopt;
      if (std::fabs(rotation[i][j] - inverse[j][i]) >= 1e-4f) return std::nullopt;
    }
  }
  if (rotation[3] != std::array<f32, 4>{0.0f, 0.0f, 0.0f, 1.0f} ||
      inverse[3] != std::array<f32, 4>{0.0f, 0.0f, 0.0f, 1.0f}) {
    return std::nullopt;
  }
  // Title CB words 48..50 store -camera_world_pos; negate to recover camera world coordinates.
  const std::array<f32, 3> pos{-w(48), -w(49), -w(50)};
  for (const f32 p : pos) {
    if (!std::isfinite(p)) return std::nullopt;
  }
  const auto clean_scale = [](f32 s) { return std::isfinite(s) && s > 0.0f ? s : 0.0f; };
  View v;
  v.world_to_view = rotation;
  for (usize j = 0; j < 3; ++j) {
    v.world_to_view[3][j] = -(pos[0] * rotation[0][j] + pos[1] * rotation[1][j] + pos[2] * rotation[2][j]);
  }
  v.world_to_view[3][3] = 1.0f;
  v.view_to_world = inverse;
  v.position = pos;
  v.scale = {clean_scale(w(16)), clean_scale(w(21))};
  return v;
}

void ask(std::optional<bool> on) {
  const u8 code = !on ? 0u : (*on ? 2u : 1u);
  g_asked_override.store(code, std::memory_order_relaxed);
  if (!asked()) release_guides();
}

bool asked() {
  switch (g_asked_override.load(std::memory_order_relaxed)) {
    case 1: return false;
    case 2: return true;
    default: {
      static const bool env_on = [] {
        if (const auto v = env_flag("LARP_RR")) return *v;
        if (const auto v = env_flag("LARP_DLSS_RR")) return *v;
        return false;
      }();
      return env_on;
    }
  }
}

bool ready() {
  return asked() && dlss::rr_available() && !g_given_up.load(std::memory_order_relaxed);
}

bool diag_enabled() {
  static const bool env_diag = [] {
    if (env_flag("LARP_RR_DIAG") == true) return true;
    if (const auto raw = env_var("LARP_LOG")) {
      const std::string low = ascii_lower(*raw);
      if (low.find("larp_gpu::draw=debug") != std::string::npos ||
          low.find("larp_gpu::rr=debug") != std::string::npos) {
        return true;
      }
    }
    return false;
  }();
  return env_diag || log_cap() >= Level::Debug;
}

u32 preset() {
  static const u32 cached = []() -> u32 {
    auto raw = env_var("LARP_RR_PRESET");
    if (!raw || trim_view(*raw).empty()) raw = env_var("LARP_DLSS_RR_PRESET");
    if (!raw) return 6u;  // Preset F (DLSS 4.5 2nd-gen Transformer RR)
    const std::string t = ascii_lower(trim_view(*raw));
    if (t == "default") return 0u;
    if (t.size() == 1 && t[0] >= 'a' && t[0] <= 'o') {
      return static_cast<u32>(t[0] - 'a') + 1u;
    }
    if (const auto n = parse_u32(t, "LARP_RR_PRESET"); n && *n <= 15u) return *n;
    return 6u;
  }();
  return cached;
}

std::string status() {
  if (!dlss::rr_available()) {
    return "Unavailable (NGX SuperSamplingDenoising missing; check bin/dlss/nvngx_dlssd.dll).";
  }
  if (g_given_up.load(std::memory_order_relaxed)) {
    return "Fell back to DLSS SR after driver refusals.";
  }
  if (!asked()) {
    return "Off (DLSS Super Resolution active).";
  }
  const u64 used = g_used.load(std::memory_order_relaxed);
  const u64 fell = g_fell_back.load(std::memory_order_relaxed);
  const u32 p = preset();
  const std::string preset_label =
      (p >= 1 && p <= 15) ? std::string(1, static_cast<char>('A' + (p - 1))) : std::to_string(p);
  const char* const shadow_label = shadow_bypass_wanted() ? "on" : "off";
  const char* const holefill_label = holefill_bypass_wanted() ? "on" : "off";
  if (used > 0) {
    return std::format("Active (Preset {}, shadow bypass {}, hole-fill skip {}, {} upscalings, {} SR fallbacks).",
                       preset_label, shadow_label, holefill_label, used, fell);
  }
  return std::format("On (Preset {}, shadow bypass {}, hole-fill skip {}, waiting for G-buffer pass).", preset_label,
                     shadow_label, holefill_label);
}

bool switching(bool by_rr) noexcept {
  const u8 want = by_rr ? 2u : 1u;
  const u8 last = g_last_taken.load(std::memory_order_relaxed);
  return last != 0u && last != want;
}

void took(bool by_rr) {
  const u8 want = by_rr ? 2u : 1u;
  const u8 before = g_last_taken.exchange(want, std::memory_order_relaxed);
  if (before != 0u && before != want) {
    const u64 switches = g_switches.fetch_add(1, std::memory_order_relaxed) + 1;
    if (switches <= 10 || switches % 100 == 0) {
      LARP_LOG(Info, kModule, "DLSS: switched denoiser", log_arg("switches", switches),
               log_arg("to", by_rr ? "Ray Reconstruction" : "DLSS SR"));
    }
  }
}

void eval_succeeded() noexcept {
  g_failed_in_a_row.store(0, std::memory_order_relaxed);
  g_used.fetch_add(1, std::memory_order_relaxed);
}

void eval_failed(u32 result) {
  log_fallback(std::format("NGX EvaluateFeature refused Ray Reconstruction ({:#x})", result));
  if (g_failed_in_a_row.fetch_add(1, std::memory_order_relaxed) + 1 >= kGiveUpAfter &&
      !g_given_up.exchange(true, std::memory_order_relaxed)) {
    LARP_LOG(Warn, kModule, "Ray Reconstruction: consecutive NGX refusals; falling back to DLSS SR for this run",
             log_arg("limit", kGiveUpAfter));
  }
}

void creation_failed() { log_fallback("NGX could not create the Ray Reconstruction feature"); }

void release_guides() noexcept {
  {
    std::lock_guard lock(g_pre_trans_mu);
    for (const PreTransEntry& e : g_pre_trans_ring) detail::release_resource(e.snap);
    g_pre_trans_ring.clear();
  }
  {
    std::lock_guard lock(g_prev_cam_mu);
    g_prev_cam.reset();
  }
  {
    std::lock_guard lock(g_hit_mu);
    g_hit_primary.reset();
    g_hit_fallback_count = 0;
    g_hit_fallback_frame = 0;
  }
  {
    std::lock_guard lock(g_view_mu);
    g_view_shader_frame = 0;
  }
  detail::release_targets();
  detail::release_pre_trans();
}

void note_view(std::span<const u32> words) {
  if (const auto view = View::of_constants(words)) {
    static std::atomic<bool> said{false};
    if (!said.exchange(true, std::memory_order_relaxed)) {
      LARP_LOG(Info, kModule, "Ray Reconstruction: captured camera view",
               log_arg("forward", std::format("[{:.3f}, {:.3f}, {:.3f}]", view->view_to_world[2][0],
                                              view->view_to_world[2][1], view->view_to_world[2][2])),
               log_arg("position", std::format("[{:.2f}, {:.2f}, {:.2f}]", view->position[0], view->position[1],
                                               view->position[2])));
    }
    std::lock_guard lock(g_view_mu);
    g_view = *view;
    g_view_shader_frame = queue::presented() + 1;
  }
}

void note_camera(const std::array<std::array<f32, 4>, 4>& camera_matrix, f32 fov_degrees, f32 aspect) noexcept {
  const auto axis = [&](usize r) -> std::array<f32, 3> {
    return {camera_matrix[r][0], camera_matrix[r][1], camera_matrix[r][2]};
  };
  const std::array<f32, 3> right = axis(0);
  const std::array<f32, 3> up = axis(1);
  const std::array<f32, 3> back = axis(2);
  const std::array<f32, 3> pos = axis(3);
  for (const auto& a : {right, up, back, pos}) {
    for (const f32 v : a) {
      if (!std::isfinite(v)) return;
    }
  }
  const auto dot = [](const std::array<f32, 3>& a, const std::array<f32, 3>& b) noexcept {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
  };
  const auto unit = [&](const std::array<f32, 3>& a) noexcept { return std::fabs(dot(a, a) - 1.0f) < 0.02f; };
  const auto square = [&](const std::array<f32, 3>& a, const std::array<f32, 3>& b) noexcept {
    return std::fabs(dot(a, b)) < 0.02f;
  };
  if (!(unit(right) && unit(up) && unit(back) && square(right, up) && square(up, back) && square(back, right))) return;

  const f32 fov_rad = fov_degrees * (std::numbers::pi_v<f32> / 180.0f);
  if (!(std::isfinite(fov_rad) && fov_rad > 0.01f && fov_rad < 3.1f && std::isfinite(aspect) && aspect > 0.1f &&
        aspect < 10.0f)) {
    return;
  }
  const f32 half = std::tan(fov_rad * 0.5f);
  if (!(std::isfinite(half) && half > 0.0f)) return;

  View v;
  v.view_to_world = {{
      {right[0], right[1], right[2], 0.0f},
      {up[0], up[1], up[2], 0.0f},
      {back[0], back[1], back[2], 0.0f},
      {0.0f, 0.0f, 0.0f, 1.0f},
  }};
  v.world_to_view = {{
      {right[0], up[0], back[0], 0.0f},
      {right[1], up[1], back[1], 0.0f},
      {right[2], up[2], back[2], 0.0f},
      {-dot(pos, right), -dot(pos, up), -dot(pos, back), 1.0f},
  }};
  v.position = pos;
  v.scale = {1.0f / (half * aspect), 1.0f / half};

  const u64 now = queue::presented() + 1;
  {
    std::lock_guard lock(g_view_mu);
    if (g_view_shader_frame == now) return;
    g_view = v;
  }
  static std::atomic<bool> said{false};
  if (!said.exchange(true, std::memory_order_relaxed)) {
    LARP_LOG(Info, kModule, "Ray Reconstruction: captured camera view", log_arg("source", "viewport"),
             log_arg("forward", std::format("[{:.3f}, {:.3f}, {:.3f}]", v.view_to_world[2][0],
                                            v.view_to_world[2][1], v.view_to_world[2][2])),
             log_arg("position", std::format("[{:.2f}, {:.2f}, {:.2f}]", v.position[0], v.position[1],
                                             v.position[2])));
  }
}

void note_hit_distance(usize resource) {
  if (resource == 0) return;
  const u64 frame = queue::presented() + 1;
  std::lock_guard lock(g_hit_mu);
  g_hit_primary = HitSlot{resource, frame};
}

void note_hit_distance_fallback(usize resource) {
  if (resource == 0) return;
  const u64 frame = queue::presented() + 1;
  std::lock_guard lock(g_hit_mu);
  if (frame > g_hit_fallback_frame) {
    g_hit_fallback_frame = frame;
    g_hit_fallback_count = 0;
  }
  for (usize i = 0; i < g_hit_fallback_count; ++i) {
    if (g_hit_fallbacks[i].resource == resource) {
      g_hit_fallbacks[i].frame = frame;
      return;
    }
  }
  if (g_hit_fallback_count < kMaxHitCandidates) {
    g_hit_fallbacks[g_hit_fallback_count++] = HitSlot{resource, frame};
  }
}

void ask_shadow_bypass(std::optional<bool> on) noexcept {
  const u8 code = !on ? 0u : (*on ? 2u : 1u);
  g_shadow_bypass_override.store(code, std::memory_order_relaxed);
}

void ask_holefill_bypass(std::optional<bool> on) noexcept {
  const u8 code = !on ? 0u : (*on ? 2u : 1u);
  g_holefill_bypass_override.store(code, std::memory_order_relaxed);
}

void set_sr_half_res(bool half_res) noexcept {
  g_sr_half_res.store(half_res, std::memory_order_release);
}

bool sr_half_res() noexcept {
  return g_sr_half_res.load(std::memory_order_acquire);
}

bool holefill_bypass_wanted() {
  if (!ready()) return false;
  switch (g_holefill_bypass_override.load(std::memory_order_relaxed)) {
    case 1: return false;
    case 2: return true;
    default: {
      static const bool env_skip = env_flag("LARP_RR_SKIP_HOLEFILL") == true;
      return env_skip;
    }
  }
}

void ask_rt_area(RtArea area, bool enabled) noexcept {
  const usize idx = static_cast<usize>(area);
  if (idx >= 3) return;
  const u8 code = enabled ? 2u : 1u;
  const u8 prev = g_rt_area_override[idx].exchange(code, std::memory_order_relaxed);
  if (prev != code && (prev != 0u || !enabled)) {
    const char* name = area == RtArea::Gi ? "rtgi" : (area == RtArea::Reflections ? "reflections" : "shadows");
    LARP_LOG(Info, kModule, "RT pass gate updated", log_arg("area", name), log_arg("enabled", enabled));
  }
}

bool rt_area_enabled(RtArea area) noexcept {
  const usize idx = static_cast<usize>(area);
  if (idx >= 3) return true;
  switch (g_rt_area_override[idx].load(std::memory_order_relaxed)) {
    case 1: return false;
    case 2: return true;
    default: {
      static const std::array<bool, 3> env_defaults = {
          env_flag("LARP_RT_GI_TRACE") != false,
          env_flag("LARP_RT_REFLECTIONS_TRACE") != false,
          env_flag("LARP_RT_SHADOWS_TRACE") != false,
      };
      return env_defaults[idx];
    }
  }
}

bool any_rt_area_disabled() noexcept {
  return !rt_area_enabled(RtArea::Gi) || !rt_area_enabled(RtArea::Reflections) || !rt_area_enabled(RtArea::Shadows);
}

bool shadow_bypass_wanted() {
  if (!ready()) return false;
  switch (g_shadow_bypass_override.load(std::memory_order_relaxed)) {
    case 1: return false;
    case 2: return true;
    default: break;
  }
  static const std::optional<bool> override_val = []() -> std::optional<bool> {
    if (const auto v = env_flag("LARP_RR_SHADOW_BYPASS")) return *v;
    if (const auto raw = env_var("LARP_DLSS_RR_SHADOW_DENOISER")) {
      const std::string_view t = trim_view(*raw);
      if (iequals(t, "0") || iequals(t, "off") || iequals(t, "bypass") || iequals(t, "raw") || iequals(t, "false") ||
          iequals(t, "no")) {
        return true;
      }
      if (iequals(t, "1") || iequals(t, "on") || iequals(t, "stock") || iequals(t, "true") || iequals(t, "yes")) {
        return false;
      }
    }
    return std::nullopt;
  }();
  return override_val.value_or(false);
}

bool skip_denoiser_dispatch(std::string_view shader_hash) {
  if (!ready() || shader_hash.size() != 16) return false;
  const char c = shader_hash[0];
  if (c != '0' && c != 'd' && c != '6') return false;
  if (shader_hash == "0ea6fac38d096770" && shadow_bypass_wanted()) {
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true, std::memory_order_relaxed)) {
      LARP_LOG(Info, kModule,
               "Ray Reconstruction: bypassing spatial shadow mask denoiser (0ea6fac38d096770 DenoiseShadowMaskLDSPacked)");
    }
    return true;
  }
  if ((shader_hash == "dce085c07b9414b6" || shader_hash == "6fad2980c2774c90") && holefill_bypass_wanted()) {
    if (sr_half_res()) {
      static std::atomic<bool> suppressed_logged{false};
      if (!suppressed_logged.exchange(true, std::memory_order_relaxed)) {
        LARP_LOG(Info, kModule,
                 "Ray Reconstruction: suppressing RT reflection hole-fill bypass while half-res SR is active",
                 log_arg("shader", shader_hash));
      }
      return false;
    }
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true, std::memory_order_relaxed)) {
      LARP_LOG(Info, kModule,
               "Ray Reconstruction: bypassing RT reflection hole-fill/post pass (LARP_RR_SKIP_HOLEFILL=1)");
    }
    return true;
  }
  return false;
}

namespace detail {

std::vector<u64> parse_skip_list(std::string_view value, std::vector<std::string>* bad) {
  std::vector<u64> out;
  while (!value.empty()) {
    const usize comma = value.find(',');
    const std::string_view item = trim_view(value.substr(0, comma));
    value = comma == std::string_view::npos ? std::string_view{} : value.substr(comma + 1);
    if (item.empty()) continue;
    u64 h = 0;
    const auto [end, ec] = std::from_chars(item.data(), item.data() + item.size(), h, 16);
    if (item.size() == 16 && ec == std::errc{} && end == item.data() + item.size()) {
      if (std::ranges::find(out, h) == out.end()) out.push_back(h);
    } else if (bad) {
      bad->emplace_back(item);
    }
  }
  return out;
}

}  // namespace detail

namespace {

// LARP_SKIP_COMPUTE=<hex16>[,<hex16>...]: compute programs whose dispatches (direct and indirect) are dropped, read
// once. A diagnostic, for finding which pass makes an artifact by skipping one at a time; unlike the RT area gates
// it does not need Ray Reconstruction. At most kSkipMax hashes. Each hash logs once, the first time it is dropped.
constexpr usize kSkipMax = 16;
struct SkipList {
  std::array<u64, kSkipMax> hashes{};
  std::array<std::atomic<bool>, kSkipMax> logged{};
  usize len = 0;
};

SkipList& skip_list() {
  static SkipList& s = *[] {
    auto* list = new SkipList;  // (never destroyed: recording threads can outlive static destruction)
    const auto raw = env_var("LARP_SKIP_COMPUTE");
    if (!raw) return list;
    std::vector<std::string> bad;
    const std::vector<u64> parsed = detail::parse_skip_list(*raw, &bad);
    for (const std::string& item : bad)
      LARP_LOG(Warn, kModule, "LARP_SKIP_COMPUTE: ignoring an item that is not 16 hex digits", log_arg("item", item));
    std::string names;
    for (const u64 h : parsed) {
      if (list->len == kSkipMax) {
        LARP_LOG(Warn, kModule, "LARP_SKIP_COMPUTE: too many hashes, the rest are ignored", log_arg("max", kSkipMax));
        break;
      }
      list->hashes[list->len++] = h;
      names += std::format("{}{:016x}", names.empty() ? "" : ",", h);
    }
    if (list->len != 0)
      log_text(Level::Info, kModule, std::format("LARP_SKIP_COMPUTE: dropping dispatches of {}", names));
    return list;
  }();
  return s;
}

// Whether `shader_hash` (16 hex digits) is on the skip list; logs the first drop of each.
bool skip_listed(std::string_view shader_hash) {
  SkipList& list = skip_list();
  u64 h = 0;
  const auto [end, ec] = std::from_chars(shader_hash.data(), shader_hash.data() + shader_hash.size(), h, 16);
  if (ec != std::errc{} || end != shader_hash.data() + shader_hash.size()) return false;
  for (usize i = 0; i < list.len; ++i) {
    if (list.hashes[i] != h) continue;
    if (!list.logged[i].exchange(true, std::memory_order_relaxed))
      log_text(Level::Info, kModule, std::format("LARP_SKIP_COMPUTE: dropped compute pass {}", shader_hash));
    return true;
  }
  return false;
}

}  // namespace

bool skip_list_active() noexcept { return skip_list().len != 0; }

bool skip_compute_dispatch(std::string_view shader_hash) {
  if (shader_hash.size() != 16) return false;
  if (skip_list_active() && skip_listed(shader_hash)) return true;
  if (ready() && skip_denoiser_dispatch(shader_hash)) return true;
  if (!any_rt_area_disabled()) return false;
  if (!rt_area_enabled(RtArea::Gi) && (shader_hash == "f22a76fcb967ee59" || shader_hash == "2dc364df5d3278b8" ||
                                        shader_hash == "940c2635dc1312f4")) {
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true, std::memory_order_relaxed)) {
      LARP_LOG(Info, kModule, "RT pass gate: skipping RTGI ray-trace/gather pass", log_arg("shader", shader_hash));
    }
    return true;
  }
  if (!rt_area_enabled(RtArea::Reflections) && shader_hash == "6d7fe7745ab9c6d8") {
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true, std::memory_order_relaxed)) {
      LARP_LOG(Info, kModule, "RT pass gate: skipping RT reflections ray-trace pass", log_arg("shader", shader_hash));
    }
    return true;
  }
  if (!rt_area_enabled(RtArea::Shadows) && shader_hash == "559d9f0184e15fe3") {
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true, std::memory_order_relaxed)) {
      LARP_LOG(Info, kModule, "RT pass gate: skipping RT shadow ray-trace pass", log_arg("shader", shader_hash));
    }
    return true;
  }
  return false;
}

void snapshot_before_transparency(const list::HostList& list, usize color, usize depth) {
  if (!ready() || color == 0 || depth == 0) return;
  static const bool trans_on = env_flag("LARP_RR_TRANSPARENCY") != false;
  if (!trans_on) return;
  const usize last_depth = g_last_gbuffer_depth.load(std::memory_order_relaxed);
  if (last_depth == 0) return;
  if (last_depth != depth && !gbuffer_has_depth(depth)) return;

  const u64 frame = queue::presented() + 1;
  {
    std::lock_guard lock(g_pre_trans_mu);
    for (const PreTransEntry& e : g_pre_trans_ring) {
      if (e.color == color && e.depth == depth && e.frame == frame) return;
    }
  }

  resource::TextureHold color_held(color);
  resource::TextureHold depth_held(depth);
  if (!color_held || !depth_held) return;
  const auto color_copy = resource::host_copy_made(color_held.get());
  const auto depth_copy = resource::host_copy_made(depth_held.get());
  if (!color_copy || color_copy->texture == nullptr || !depth_copy || depth_copy->texture == nullptr) return;
  const auto layout = list.layout_now(*color_copy);
  if (!layout) return;

  ID3D12Resource* const snap = detail::copy_before_transparency(list, color_copy->texture, depth_copy->texture, *layout);
  if (snap == nullptr) return;

  {
    std::lock_guard lock(g_pre_trans_mu);
    bool updated = false;
    for (PreTransEntry& e : g_pre_trans_ring) {
      if (e.color == color && e.depth == depth) {
        detail::release_resource(e.snap);
        e.snap = snap;
        e.frame = frame;
        updated = true;
        break;
      }
    }
    if (!updated) {
      if (g_pre_trans_ring.size() >= kMaxPreTransEntries) {
        detail::release_resource(g_pre_trans_ring.front().snap);
        g_pre_trans_ring.erase(g_pre_trans_ring.begin());
      }
      g_pre_trans_ring.push_back(PreTransEntry{color, depth, frame, snap});
    }
  }

  static std::atomic<bool> logged{false};
  if (!logged.exchange(true, std::memory_order_relaxed)) {
    const auto [w, h] = detail::resource_size(color_copy->texture);
    LARP_LOG(Info, kModule, "Ray Reconstruction: captured pre-transparency HDR colour snapshot",
             log_arg("size", std::format("{}x{}", w, h)));
  }
}

std::optional<Guides> gather(const list::HostList& list, const DispatchInputs& inputs) {
  if (!ready()) return std::nullopt;
  const auto& map_opt = configured_map();
  if (!map_opt) {
    log_fallback("LARP_RR_GBUFFER=none disables G-buffer detection");
    return std::nullopt;
  }
  if (!*map_opt) {
    log_fallback(std::format("LARP_RR_GBUFFER invalid: {}", map_opt->error()));
    return std::nullopt;
  }
  const Map& map = **map_opt;
  if ((inputs.flags & kFfxHdr) == 0u) {
    log_fallback("colour input is not HDR");
    return std::nullopt;
  }

  const std::array<u32, 2> render = inputs.render;
  const u64 now = queue::presented() + 1;
  std::optional<BoundPass> bound = latest_for(render);
  if (!bound) {
    if (const auto other = latest_any()) {
      log_fallback(std::format("G-buffer size {}x{} != render {}x{}", other->size[0], other->size[1], render[0],
                               render[1]));
    } else {
      log_fallback(std::format("G-buffer {} not yet seen", pass_key(map.pass)));
    }
    return std::nullopt;
  }
  if (now > bound->frame && (now - bound->frame) > kFreshFrames) {
    log_fallback(std::format("G-buffer {} not bound in the last {} frames", pass_key(map.pass), kFreshFrames));
    return std::nullopt;
  }

  std::vector<resource::TextureHold> held;
  ID3D12Resource* hit_tex = nullptr;
  bool hit_noted = false;
  if (env_flag("LARP_RR_HIT") != false) {
    std::array<usize, 1 + kMaxHitCandidates> candidates{};
    usize candidate_count = 0;
    usize primary_res = 0;
    constexpr u64 kHitPrimaryFreshFrames = 8;
    const auto push_candidate = [&](const HitSlot& slot, u64 max_age) {
      if (slot.resource == 0) return;
      if (!(now <= slot.frame || (now - slot.frame) <= max_age)) return;
      for (usize i = 0; i < candidate_count; ++i) {
        if (candidates[i] == slot.resource) return;
      }
      if (candidate_count < candidates.size()) candidates[candidate_count++] = slot.resource;
    };
    {
      std::lock_guard lock(g_hit_mu);
      if (g_hit_primary) {
        primary_res = g_hit_primary->resource;
        push_candidate(*g_hit_primary, kHitPrimaryFreshFrames);
      }
      for (usize i = 0; i < g_hit_fallback_count; ++i) push_candidate(g_hit_fallbacks[i], kFreshFrames);
    }
    hit_noted = candidate_count > 0;

    u32 hit_fmt = 0;
    std::array<u64, 2> hit_size{};
    u32 reject_fmt = 0;
    std::array<u64, 2> reject_size{};
    std::string reject_err;
    for (usize i = 0; i < candidate_count; ++i) {
      std::vector<resource::TextureHold> try_held;
      if (auto tex = prepared_texture(list, candidates[i], "specular hit distance", try_held, {1u, 1u})) {
        const u32 fmt = detail::resource_format(*tex);
        const auto [w, h] = detail::resource_size(*tex);
        const bool fmt_ok = fmt == 39u || fmt == 41u || fmt == 53u || fmt == 54u;
        const bool size_ok =
            w >= u64{render[0] / 2u} && h >= u64{render[1] / 2u} && w <= u64{render[0]} && h <= u64{render[1]};
        if (fmt_ok && size_ok) {
          hit_tex = *tex;
          hit_fmt = fmt;
          hit_size = {w, h};
          for (auto& hld : try_held) held.push_back(std::move(hld));
          break;
        }
        reject_fmt = fmt;
        reject_size = {w, h};
      } else {
        if (candidates[i] == primary_res && !resource::TextureHold(candidates[i])) {
          std::lock_guard lock(g_hit_mu);
          if (g_hit_primary && g_hit_primary->resource == primary_res) g_hit_primary.reset();
        }
        if (reject_err.empty()) reject_err = tex.error();
      }
    }

    static std::mutex hit_log_mu;
    static u8 hit_state = 0;  // 0 = initial, 1 = bound, 2 = lost
    static u32 last_hit_fmt = 0;
    static std::array<u64, 2> last_hit_size{};
    std::lock_guard log_lock(hit_log_mu);
    if (hit_tex != nullptr) {
      if (hit_state != 1 || last_hit_fmt != hit_fmt || last_hit_size != hit_size) {
        hit_state = 1;
        last_hit_fmt = hit_fmt;
        last_hit_size = hit_size;
        LARP_LOG(Info, kModule, "Ray Reconstruction: bound specular hit distance guide", log_arg("format", hit_fmt),
                 log_arg("size", std::format("{}x{}", hit_size[0], hit_size[1])));
      }
    } else {
      if (hit_state == 1) {
        LARP_LOG(Info, kModule, "Ray Reconstruction: lost specular hit distance guide");
      }
      if (hit_noted && diag_enabled() && hit_state != 2) {
        if (reject_fmt != 0) {
          log_text(Level::Info, kModule,
                   std::format("Ray Reconstruction diag: rejected hit distance format={} size={}x{}", reject_fmt,
                               reject_size[0], reject_size[1]));
        } else if (!reject_err.empty()) {
          log_text(Level::Info, kModule, std::format("Ray Reconstruction diag: hit distance unavailable ({})", reject_err));
        }
      }
      if (hit_noted || hit_state == 1) hit_state = 2;
    }
  }

  const auto slot_tex = [&](usize slot, std::string_view name) -> std::expected<ID3D12Resource*, std::string> {
    if (slot >= bound->slots.size()) return std::unexpected(std::format("{}: slot {} missing", name, slot));
    return prepared_texture(list, bound->slots[slot], name, held, render);
  };

  const std::optional<View> view = current_view();
  ID3D12Resource* const pre_trans = take_before_transparency(list, inputs.color_title, inputs.depth_title, now);

  if (map.converts()) {
    std::vector<std::pair<usize, ID3D12Resource*>> slot_cache;
    const auto get_slot = [&](usize slot, std::string_view name) -> std::expected<ID3D12Resource*, std::string> {
      for (const auto& [s, t] : slot_cache) {
        if (s == slot) return t;
      }
      auto res = slot_tex(slot, name);
      if (!res) return std::unexpected(res.error());
      slot_cache.emplace_back(slot, *res);
      return *res;
    };

    const auto albedo_in = get_slot(map.albedo, "albedo");
    if (!albedo_in) {
      log_fallback(albedo_in.error());
      return std::nullopt;
    }
    const auto normals_in = get_slot(map.normals, "normals");
    if (!normals_in) {
      log_fallback(normals_in.error());
      return std::nullopt;
    }
    const auto rough_in = get_slot(map.roughness_slot(), "roughness");
    if (!rough_in) {
      log_fallback(rough_in.error());
      return std::nullopt;
    }
    const auto specular_in = get_slot(map.specular, "specular");
    if (!specular_in) {
      log_fallback(specular_in.error());
      return std::nullopt;
    }

    const std::array<detail::ConvertInput, 4> inputs4 = {{
        {*albedo_in, map.pass[map.albedo]},
        {*normals_in, map.pass[map.normals]},
        {*rough_in, map.pass[map.roughness_slot()]},
        {*specular_in, map.pass[map.specular]},
    }};
    if (const auto why = map.plain_normals_refused(detail::convert_view_format(inputs4[1]))) {
      log_fallback(std::format("normals: {}", *why));
      return std::nullopt;
    }

    ID3D12Resource* specular_mv = nullptr;
    if (map.specular_motion) {
      if (auto smv = slot_tex(*map.specular_motion, "specular motion vectors")) {
        const u32 fmt = detail::resource_format(*smv);
        if (fmt == 16u || fmt == 34u) specular_mv = *smv;
      }
    }

    const f32 aspect = static_cast<f32>(render[0]) / static_cast<f32>(std::max(render[1], 1u));
    const bool depth_inverted = (inputs.flags & kFfxDepthInverted) != 0u;
    std::optional<std::array<std::array<f32, 4>, 4>> prev_clip;
    {
      std::lock_guard lock(g_prev_cam_mu);
      if (!inputs.reset && view && g_prev_cam) {
        prev_clip = compute_prev_clip(*view, *g_prev_cam);
      }
      if (view) {
        g_prev_cam = PrevCam{*view, inputs.planes, inputs.fov, aspect, depth_inverted};
      } else {
        g_prev_cam.reset();
      }
    }

    static const bool reactive_on = env_flag("LARP_RR_REACTIVE") != false;
    static const bool spec_mv_on = env_flag("LARP_RR_SPEC_MV") != false;
    const bool want_reactive = reactive_on && inputs.color != nullptr;
    const bool want_spec_mv = spec_mv_on && specular_mv == nullptr && hit_tex != nullptr && inputs.depth != nullptr &&
                              inputs.vectors != nullptr && prev_clip.has_value();
    if (diag_enabled()) {
      static std::atomic<bool> gather_diag{false};
      if (!gather_diag.exchange(true, std::memory_order_relaxed)) {
        log_text(Level::Info, kModule,
                 std::format("Ray Reconstruction diag: view={} hit_noted={} hit_bound={} prev_clip={} spec_mv_on={} "
                             "want_spec_mv={} pre_trans={}",
                             view.has_value(), hit_noted, hit_tex != nullptr, prev_clip.has_value(), spec_mv_on,
                             want_spec_mv, pre_trans != nullptr));
      }
    }

    detail::ConvertParams cparams{
        .render = render,
        .kinds = map.kinds(),
        .inputs = inputs4,
        .hit = hit_tex,
        .color = inputs.color,
        .depth = inputs.depth,
        .vectors = inputs.vectors,
        .pre_trans = pre_trans,
        .view = view,
        .mv_scale = inputs.mv_scale,
        .planes = inputs.planes,
        .depth_inverted = depth_inverted,
        .has_prev_clip = prev_clip.has_value(),
        .prev_clip = prev_clip.value_or(std::array<std::array<f32, 4>, 4>{}),
        .want_reactive = want_reactive,
        .want_spec_mv = want_spec_mv,
    };

    const auto made = detail::convert_record(list, cparams);
    if (!made) {
      log_fallback(made.error());
      return std::nullopt;
    }
    const auto& out = *made;
    if (want_spec_mv) {
      static std::atomic<bool> smv_logged{false};
      if (!smv_logged.exchange(true, std::memory_order_relaxed)) {
        LARP_LOG(Info, kModule, "Ray Reconstruction: analytic parallax-delta SpecularMvec bound to NGX",
                 log_arg("size", std::format("{}x{}", render[0], render[1])));
      }
    }
    if (pre_trans != nullptr) {
      static std::atomic<bool> pt_logged{false};
      if (!pt_logged.exchange(true, std::memory_order_relaxed)) {
        LARP_LOG(Info, kModule, "Ray Reconstruction: ColorBeforeTransparency + transparency reactive mask bound to NGX",
                 log_arg("size", std::format("{}x{}", render[0], render[1])));
      }
    }
    return Guides{
        .albedo = out[0],
        .specular = out[1],
        .normals = out[2],
        .roughness = nullptr,
        .hit = hit_tex != nullptr ? out[3] : nullptr,
        .reactive = want_reactive ? out[4] : nullptr,
        .specular_mv = want_spec_mv ? out[5] : specular_mv,
        .before_transparency = pre_trans,
        .packed = true,
        .converted = true,
        .view = view,
        .held = std::move(held),
    };
  }

  const auto albedo = slot_tex(map.albedo, "albedo");
  if (!albedo) {
    log_fallback(albedo.error());
    return std::nullopt;
  }
  const auto specular = slot_tex(map.specular, "specular");
  if (!specular) {
    log_fallback(specular.error());
    return std::nullopt;
  }
  const auto normals = slot_tex(map.normals, "normals");
  if (!normals) {
    log_fallback(normals.error());
    return std::nullopt;
  }
  if (const auto why = map.plain_normals_refused(detail::resource_format(*normals))) {
    log_fallback(std::format("normals: {}", *why));
    return std::nullopt;
  }

  ID3D12Resource* roughness = nullptr;
  if (map.roughness_kind != RoughnessKind::Packed) {
    const auto r = slot_tex(map.roughness_slot_val, "roughness");
    if (!r) {
      log_fallback(r.error());
      return std::nullopt;
    }
    const u32 rf = detail::resource_format(*r);
    if (rf != 41u && rf != 54u && rf != 61u && rf != 10u) {
      log_fallback(std::format("roughness: format {} is not R32F/R16F/R8_UNORM/RGBA16F", rf));
      return std::nullopt;
    }
    roughness = *r;
  }

  ID3D12Resource* specular_mv = nullptr;
  if (map.specular_motion) {
    if (auto smv = slot_tex(*map.specular_motion, "specular motion vectors")) {
      const u32 fmt = detail::resource_format(*smv);
      if (fmt == 16u || fmt == 34u) specular_mv = *smv;
    }
  }

  if (hit_tex != nullptr) {
    const auto [hw, hh] = detail::resource_size(hit_tex);
    if (hw != u64{render[0]} || hh != render[1]) hit_tex = nullptr;
  }

  return Guides{
      .albedo = *albedo,
      .specular = *specular,
      .normals = *normals,
      .roughness = roughness,
      .hit = hit_tex,
      .reactive = nullptr,
      .specular_mv = specular_mv,
      .before_transparency = pre_trans,
      .packed = map.roughness_kind == RoughnessKind::Packed,
      .converted = false,
      .view = view,
      .held = std::move(held),
  };
}

namespace gbuffer {

bool active() { return rr::ready(); }

usize expected_slots() {
  const auto& m = configured_map();
  return (m && *m) ? (*m)->pass.size() : 0u;
}

void bound(std::span<const std::pair<usize, u32>> slots, usize depth) {
  if (!rr::ready() || depth == 0) return;
  const auto& map_opt = configured_map();
  if (!map_opt || !*map_opt) return;
  const Map& map = **map_opt;
  if (slots.size() != map.pass.size()) return;
  for (usize i = 0; i < slots.size(); ++i) {
    const auto [res_addr, fmt] = slots[i];
    const u32 expected = map.pass[i];
    if (res_addr == 0) {
      if (expected != 0) return;
    } else {
      if (expected == 0 || (fmt != 0 && fmt != expected)) return;
    }
  }

  std::vector<SlotInfo> resolved;
  resolved.reserve(slots.size());
  for (const auto& [res_addr, view_fmt] : slots) {
    resource::TextureHold held(res_addr);
    if (!held) {
      resolved.push_back(SlotInfo{});
      continue;
    }
    const auto copy = resource::host_copy_made(held.get());
    if (!copy || copy->texture == nullptr) {
      resolved.push_back(SlotInfo{});
      continue;
    }
    const u32 host_fmt = detail::resource_format(copy->texture);
    const auto [w, h] = detail::resource_size(copy->texture);
    if (h > 0xFFFF'FFFFull) {
      resolved.push_back(SlotInfo{});
      continue;
    }
    resolved.push_back(SlotInfo{
        .resource = res_addr,
        .view_format = view_fmt != 0 ? view_fmt : host_fmt,
        .format = host_fmt,
        .width = w,
        .height = static_cast<u32>(h),
    });
  }

  const auto size = fits(resolved, map, depth != 0);
  if (!size) return;

  static std::atomic<bool> logged{false};
  if (!logged.exchange(true, std::memory_order_relaxed)) {
    std::vector<u32> formats;
    formats.reserve(resolved.size());
    for (const SlotInfo& s : resolved) formats.push_back(s.resource == 0 ? 0u : s.view_format);
    LARP_LOG(Info, kModule, "Ray Reconstruction: G-buffer pass matched", log_arg("pass", pass_key(formats)),
             log_arg("size", std::format("{}x{}", (*size)[0], (*size)[1])));
  }

  std::vector<usize> bound_slots;
  bound_slots.reserve(resolved.size());
  for (const SlotInfo& s : resolved) bound_slots.push_back(s.resource);
  record_bound_pass(BoundPass{
      .frame = queue::presented() + 1,
      .depth = depth,
      .slots = std::move(bound_slots),
      .size = *size,
  });
}

}  // namespace gbuffer

namespace detail {

bool is_typeless(u32 f) noexcept {
  switch (f) {
    case 1:
    case 5:
    case 9:
    case 15:
    case 19:
    case 23:
    case 27:
    case 33:
    case 39:
    case 48:
    case 53:
    case 60:
    case 70:
    case 73:
    case 76:
    case 79:
    case 82:
    case 83:
    case 90:
    case 92:
    case 94:
    case 97: return true;
    default: return false;
  }
}

}  // namespace detail

}  // namespace larp::gpu::rr
