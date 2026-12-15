// dlss.rs (rel-src 06c7b857), part 2: see gpu/dlss_ngx.h.
#include "larp/gpu/dlss_ngx.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <limits>
#include <tuple>
#include <vector>

#include "larp/core/log.h"
#include "larp/gpu/cardzones.h"
#include "larp/gpu/dlss.h"

namespace larp::gpu::dlss {

namespace {

using object::This;

constexpr std::string_view kModule = "larp_gpu::dlss";

constexpr u32 kFfxOk = 0;
constexpr u32 kFfxError = 1;
constexpr u32 kFfxUnknownDesctype = 2;
constexpr u32 kFfxParameter = 6;
constexpr u64 kCreateUpscale = 0x0001'0000;
constexpr u64 kDispatchUpscale = 0x0001'0001;
constexpr u64 kQueryPhaseCount = 0x0001'0004;
constexpr u64 kQueryJitterOffset = 0x0001'0005;
constexpr u64 kQueryGpuMemory = 0x0001'0008;
constexpr u32 kFfxHdr = 1u << 0;
constexpr u32 kFfxDisplayResolutionMv = 1u << 1;
constexpr u32 kFfxMvJittered = 1u << 2;
constexpr u32 kFfxDepthInverted = 1u << 3;
constexpr u32 kFfxAutoExposure = 1u << 5;
constexpr u32 kNgxVersionApi = 0x15;
constexpr i32 kNgxEngineCustom = 0;
constexpr i32 kNgxFeatureSuperSampling = 1;
constexpr i32 kNgxFeatureSuperSamplingDenoising = 13;
constexpr i32 kDlssIsHdr = 1 << 0;
constexpr i32 kDlssMvLowRes = 1 << 1;
constexpr i32 kDlssMvJittered = 1 << 2;
constexpr i32 kDlssDepthInverted = 1 << 3;
constexpr i32 kDlssAutoExposure = 1 << 6;

NgxCalls g_calls;
std::atomic<const Ngx*> g_ngx{nullptr};
std::mutex g_lock;

std::atomic<u64> g_created{0};
std::atomic<u64> g_released{0};
std::atomic<u64> g_evaluated{0};
std::atomic<u64> g_failed{0};
std::atomic<u64> g_resets{0};
std::atomic<u64> g_skipped{0};
std::atomic<u64> g_no_exposure{0};
std::array<std::atomic<u64>, 4> g_queries{};
// The last dispatch's render and output size; the jitter passed, x and y, least and most.
std::array<std::atomic<u32>, 4> g_sizes{};
std::mutex g_jitter_lock;
std::optional<std::array<f32, 4>> g_jitter;

void add(std::atomic<u64>& counter, u64 n = 1) noexcept { counter.fetch_add(n, std::memory_order_relaxed); }
bool once(std::atomic<bool>& said) noexcept { return !said.exchange(true, std::memory_order_relaxed); }

void say(int level, const std::string& text) {
  if (dlss_calls().log) {
    dlss_calls().log(level, text);
    return;
  }
  const Level l = level >= 3 ? Level::Error : level == 2 ? Level::Warn : level == 1 ? Level::Info : Level::Debug;
  log_text(l, kModule, text);
}

std::optional<std::string> env(const char* name) {
  if (dlss_calls().env) return dlss_calls().env(name);
  const char* v = std::getenv(name);  // NOLINT(concurrency-mt-unsafe): read at NGX's start
  if (!v) return std::nullopt;
  return std::string(v);
}

std::string yes(bool v) { return v ? "true" : "false"; }
std::string hex(u64 v) { return std::format("{:#x}", v); }
std::string size_text(u32 w, u32 h) { return std::format("{}x{}", w, h); }

// Rust's Display of an f32: the shortest digits that read back, never an exponent; NaN, inf, -inf.
std::string f32_text(f32 v) {
  if (std::isnan(v)) return "NaN";
  if (std::isinf(v)) return v < 0 ? "-inf" : "inf";
  std::array<char, 64> buf{};
  const auto r = std::to_chars(buf.data(), buf.data() + buf.size(), v, std::chars_format::scientific);
  const std::string_view sci(buf.data(), static_cast<usize>(r.ptr - buf.data()));
  const usize e_at = sci.find('e');
  std::string_view mant = sci.substr(0, e_at);
  int exp = 0;
  (void)std::from_chars(sci.data() + e_at + 1 + (sci[e_at + 1] == '+' ? 1 : 0), sci.data() + sci.size(), exp);
  std::string out;
  if (!mant.empty() && mant.front() == '-') {
    out += '-';
    mant.remove_prefix(1);
  }
  std::string digits;
  for (const char c : mant)
    if (c != '.') digits += c;
  const int point = 1 + exp;
  if (point <= 0) {
    out += "0.";
    out.append(static_cast<usize>(-point), '0');
    out += digits;
  } else if (static_cast<usize>(point) >= digits.size()) {
    out += digits;
    out.append(static_cast<usize>(point) - digits.size(), '0');
  } else {
    out += digits.substr(0, static_cast<usize>(point));
    out += '.';
    out += digits.substr(static_cast<usize>(point));
  }
  return out;
}

// Rust's `{:?}` of an Option<i32>.
std::string option_text(std::optional<i32> v) { return v ? std::format("Some({})", *v) : std::string("None"); }

// Rust's `as i32` of an f32: saturating, NaN 0.
i32 to_i32(f32 v) noexcept {
  if (std::isnan(v)) return 0;
  if (v >= 2147483648.0f) return std::numeric_limits<i32>::max();
  if (v <= -2147483648.0f) return std::numeric_limits<i32>::min();
  return static_cast<i32>(v);
}

// String::from_utf8_lossy: each maximal prefix of a sequence that cannot complete is one U+FFFD.
std::string utf8_lossy(std::string_view s) {
  std::string out;
  usize i = 0;
  const auto byte = [&](usize k) { return static_cast<u8>(s[k]); };
  while (i < s.size()) {
    const u8 b = byte(i);
    if (b < 0x80) {
      out += static_cast<char>(b);
      ++i;
      continue;
    }
    usize need = 0;
    u8 lo = 0x80, hi = 0xBF;
    if (b >= 0xC2 && b <= 0xDF) {
      need = 1;
    } else if (b >= 0xE0 && b <= 0xEF) {
      need = 2;
      if (b == 0xE0) lo = 0xA0;
      if (b == 0xED) hi = 0x9F;
    } else if (b >= 0xF0 && b <= 0xF4) {
      need = 3;
      if (b == 0xF0) lo = 0x90;
      if (b == 0xF4) hi = 0x8F;
    }
    usize k = i + 1;
    usize got = 0;
    while (got < need && k < s.size()) {
      const u8 c = byte(k);
      const u8 l = got == 0 ? lo : u8{0x80};
      const u8 h = got == 0 ? hi : u8{0xBF};
      if (c < l || c > h) break;
      ++k;
      ++got;
    }
    if (need != 0 && got == need) {
      out.append(s.substr(i, k - i));
    } else {
      out += "\xEF\xBF\xBD";
    }
    i = (need == 0) ? i + 1 : k;
  }
  return out;
}

bool white_space(u32 c) noexcept {
  return (c >= 0x09 && c <= 0x0D) || c == 0x20 || c == 0x85 || c == 0xA0 || c == 0x1680 ||
         (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

// str::trim_end on valid UTF-8: Unicode White_Space.
std::string trim_end(std::string s) {
  while (!s.empty()) {
    usize at = s.size() - 1;
    while (at > 0 && (static_cast<u8>(s[at]) & 0xC0) == 0x80) --at;
    const auto* p = reinterpret_cast<const u8*>(s.data() + at);
    const usize n = s.size() - at;
    u32 c = p[0];
    if (n == 2) c = ((p[0] & 0x1Fu) << 6) | (p[1] & 0x3Fu);
    if (n == 3) c = ((p[0] & 0x0Fu) << 12) | ((p[1] & 0x3Fu) << 6) | (p[2] & 0x3Fu);
    if (n == 4) c = ((p[0] & 0x07u) << 18) | ((p[1] & 0x3Fu) << 12) | ((p[2] & 0x3Fu) << 6) | (p[3] & 0x3Fu);
    if (!white_space(c)) break;
    s.resize(at);
  }
  return s;
}

// A UTF-16 string, terminated.
std::u16string wide(std::string_view s) {
  std::u16string out;
  usize i = 0;
  while (i < s.size()) {
    const auto b = static_cast<u8>(s[i]);
    u32 c = b;
    usize n = 1;
    if (b >= 0xF0) {
      n = 4;
      c = b & 0x07u;
    } else if (b >= 0xE0) {
      n = 3;
      c = b & 0x0Fu;
    } else if (b >= 0xC0) {
      n = 2;
      c = b & 0x1Fu;
    }
    for (usize k = 1; k < n && i + k < s.size(); ++k) c = (c << 6) | (static_cast<u8>(s[i + k]) & 0x3Fu);
    i += n;
    if (c >= 0x10000) {
      c -= 0x10000;
      out += static_cast<char16_t>(0xD800 + (c >> 10));
      out += static_cast<char16_t>(0xDC00 + (c & 0x3FF));
    } else {
      out += static_cast<char16_t>(c);
    }
  }
  return out;
}

template <class T>
T read(const u8* desc, usize offset) noexcept {
  T v;
  std::memcpy(&v, desc + offset, sizeof(T));
  return v;
}
u64 header_type(const u8* desc) noexcept { return read<u64>(desc, 0); }

// The folders the registry names for NGX's core, in the order NVIDIA's own loader reads them.
std::vector<std::string> core_folders() {
  static constexpr std::array<std::pair<const char*, const char*>, 3> kKeys{{
      {R"(SYSTEM\CurrentControlSet\Services\nvlddmkm\Parameters\NGXCore)", "NGXPath"},
      {R"(SYSTEM\CurrentControlSet\Services\nvlddmkm\NGXCore)", "NGXPath"},
      {R"(SOFTWARE\NVIDIA Corporation\Global\NGXCore)", "FullPath"},
  }};
  std::vector<std::string> out;
  for (const auto& [key, value] : kKeys) {
    if (!g_calls.registry_text) continue;
    if (std::optional<std::string> t = g_calls.registry_text(key, value)) out.push_back(std::move(*t));
  }
  return out;
}

// Loads NGX's core: from the registry's folders, else by name.
std::expected<std::pair<usize, std::string>, std::string> load_core() {
  std::vector<std::string> paths;
  for (std::string folder : core_folders()) {
    while (!folder.empty() && folder.back() == '\\') folder.pop_back();
    paths.push_back(folder + "\\_nvngx.dll");
  }
  paths.emplace_back("_nvngx.dll");
  paths.emplace_back("nvngx.dll");
  std::string tried;
  for (const std::string& path : paths) {
    const usize module = g_calls.load_library ? g_calls.load_library(path) : 0;
    if (module != 0) return std::pair{module, path};
    if (!tried.empty()) tried += ", ";
    tried += path;
  }
  return std::unexpected(std::format("no NGX core ({})", tried));
}

std::expected<usize, std::string> export_of(usize module, const char* name) {
  const usize f = g_calls.get_proc ? g_calls.get_proc(module, name) : 0;
  if (f == 0) return std::unexpected(std::format("the NGX core has no {}", name));
  return f;
}

template <class F>
F fn(usize address) noexcept {
  return std::bit_cast<F>(address);
}

void own(const list::HostList* list, const char* name) {
  if (g_calls.cardzones_own) g_calls.cardzones_own(list, name);
}

// A DLSS feature and the parameter map it is evaluated with, released when the last share goes: the context's, and
// each host list's that evaluated it.
struct Feature {
  usize handle = 0;
  usize params = 0;
  History history;
  std::array<u32, 2> render{};
  std::array<u32, 2> output{};
  bool auto_exposure = false;
  Feature() = default;
  Feature(const Feature&) = delete;
  Feature& operator=(const Feature&) = delete;
  ~Feature() {
    const Ngx* n = ngx();
    if (!n) return;
    const std::unique_lock<std::mutex> held = lock();
    const u32 result = n->release(reinterpret_cast<void*>(handle));
    if (!succeeded(result)) say(2, "DLSS: a feature could not be released result=" + result_text(result));
    (void)n->destroy(reinterpret_cast<Params*>(params));
    add(g_released);
  }
};

using Asked = std::tuple<std::array<u32, 2>, std::array<u32, 2>, bool>;

enum class FeatureKind : u8 { SuperResolution, RayReconstruction };

struct FeatureRequest {
  std::array<u32, 2> render{};
  std::array<u32, 2> output{};
  bool auto_exposure = false;

  [[nodiscard]] Asked key() const noexcept { return {render, output, auto_exposure}; }
};

struct Refusals {
  std::optional<Asked> super_resolution;
  std::optional<Asked> ray_reconstruction;

  [[nodiscard]] bool blocks(FeatureKind kind, const FeatureRequest& req) const noexcept {
    const auto& r = kind == FeatureKind::SuperResolution ? super_resolution : ray_reconstruction;
    return r && *r == req.key();
  }

  void set(FeatureKind kind, std::optional<Asked> value) noexcept {
    if (kind == FeatureKind::SuperResolution)
      super_resolution = std::move(value);
    else
      ray_reconstruction = std::move(value);
  }
};

// A context the title made.
struct Context {
  u32 flags = 0;
  std::array<u32, 2> max_render{};
  std::array<u32, 2> max_upscale{};
  std::mutex feature_lock;
  std::shared_ptr<Feature> feature;
  std::mutex rr_feature_lock;
  std::shared_ptr<Feature> rr_feature;
  std::atomic<u64> dispatches{0};
  std::mutex refused_lock;
  Refusals refused;
  // Made for FSR: the runtime's side; none, for DLSS.
  std::optional<fsr::Context> fsr;
};

void once_unknown(const char* call, u64 kind) {
  static std::atomic<bool> said{false};
  if (once(said))
    say(2, std::format("DLSS: a FidelityFX description of a kind not answered (said once) call={} kind={}", call,
                       hex(kind)));
}

void once_failed(const char* what, u32 result) {
  add(g_failed);
  static std::atomic<bool> said{false};
  if (once(said))
    say(3, std::format("DLSS: a call failed; the title's upscaled picture is not written (said once; counted) what={} "
                       "result={}",
                       what, result_text(result)));
}

std::pair<fsr::Context, u32> fsr_create(ffx::Library library, const u8* desc) {
  return g_calls.fsr_create ? g_calls.fsr_create(library, desc) : fsr::create(library, desc);
}
std::optional<u32> fsr_query(const fsr::Context& ctx, u8* desc) {
  return g_calls.fsr_query ? g_calls.fsr_query(ctx, desc) : fsr::query(ctx, desc);
}
u32 fsr_dispatch(const fsr::Context& ctx, u32 flags, const u8* desc, This title_list) {
  return g_calls.fsr_dispatch ? g_calls.fsr_dispatch(ctx, flags, desc, title_list)
                              : fsr::dispatch(ctx, flags, desc, title_list);
}

// Makes a feature on `list` for a render size up to `render` and an output of `output`.
// When `packed` has a value, creates DLSS Ray Reconstruction (`NVSDK_NGX_Feature_SuperSamplingDenoising = 13`).
std::shared_ptr<Feature> make_feature(const Ngx& n, const Context& ctx, void* list, std::array<u32, 2> render,
                                      std::array<u32, 2> output, bool auto_exposure, std::optional<bool> packed) {
  Params* params = nullptr;
  const u32 allocated = n.allocate(&params);
  if (!succeeded(allocated) || params == nullptr) {
    once_failed("allocating a parameter map", allocated);
    return nullptr;
  }
  const Map map{params, n.layout};
  const i32 quality = perf_quality(static_cast<f32>(render[0]) / static_cast<f32>(std::max(output[0], 1u)));
  i32 flags = 0;
  if ((ctx.flags & kFfxHdr) != 0) flags |= kDlssIsHdr;
  if ((ctx.flags & kFfxDisplayResolutionMv) == 0) flags |= kDlssMvLowRes;
  if ((ctx.flags & kFfxMvJittered) != 0) flags |= kDlssMvJittered;
  if ((ctx.flags & kFfxDepthInverted) != 0) flags |= kDlssDepthInverted;
  if (auto_exposure) flags |= kDlssAutoExposure;
  map.set_u32("CreationNodeMask", 1);
  map.set_u32("VisibilityNodeMask", 1);
  map.set_u32("Width", render[0]);
  map.set_u32("Height", render[1]);
  map.set_u32("OutWidth", output[0]);
  map.set_u32("OutHeight", output[1]);
  map.set_i32("PerfQualityValue", quality);
  map.set_i32("DLSS.Feature.Create.Flags", flags);
  map.set_i32("DLSS.Enable.Output.Subrects", 0);
  map.set_i32("FreeMemOnReleaseFeature", 1);

  i32 feature_id = kNgxFeatureSuperSampling;
  u32 preset_val = n.preset;
  std::array<const char*, 6> hints{
      "DLSS.Hint.Render.Preset.DLAA",
      "DLSS.Hint.Render.Preset.Quality",
      "DLSS.Hint.Render.Preset.Balanced",
      "DLSS.Hint.Render.Preset.Performance",
      "DLSS.Hint.Render.Preset.UltraPerformance",
      "DLSS.Hint.Render.Preset.UltraQuality",
  };
  if (packed.has_value()) {
    map.set_i32("DLSS.Denoise.Mode", 1);
    map.set_i32("DLSS.Roughness.Mode", *packed ? 1 : 0);
    map.set_i32("DLSS.Use.HW.Depth", 1);
    feature_id = kNgxFeatureSuperSamplingDenoising;
    preset_val = g_calls.rr_preset ? g_calls.rr_preset() : 6u;
    hints = {
        "RayReconstruction.Hint.Render.Preset.DLAA",
        "RayReconstruction.Hint.Render.Preset.Quality",
        "RayReconstruction.Hint.Render.Preset.Balanced",
        "RayReconstruction.Hint.Render.Preset.Performance",
        "RayReconstruction.Hint.Render.Preset.UltraPerformance",
        "RayReconstruction.Hint.Render.Preset.UltraQuality",
    };
  }
  for (const char* hint : hints) map.set_u32(hint, preset_val);

  void* handle = nullptr;
  if (g_calls.log_video_memory) {
    g_calls.log_video_memory(packed ? "right before the DLSS Ray Reconstruction feature is made"
                                    : "right before the DLSS feature is made");
  }
  const auto attempt = detail::create_feature(n.create, list, feature_id, params, &handle);
  if (g_calls.log_video_memory) {
    g_calls.log_video_memory(packed ? "right after the DLSS Ray Reconstruction feature is made"
                                    : "right after the DLSS feature is made");
  }
  attempt.report(packed ? "ray_reconstruction" : "super_resolution", say);
  const u32 result = attempt.result;
  if (!succeeded(result) || handle == nullptr) {
    (void)n.destroy(params);
    once_failed(packed ? "creating Ray Reconstruction feature" : "creating the feature", result);
    return nullptr;
  }
  add(g_created);
  say(1, std::format("DLSS: feature made render={} output={} perf_quality={} preset={} flags={} rr={} packed={}",
                     size_text(render[0], render[1]), size_text(output[0], output[1]), quality, preset_name(preset_val),
                     hex(static_cast<u32>(flags)), yes(packed.has_value()), packed ? yes(*packed) : "n/a"));
  auto feature = std::make_shared<Feature>();
  feature->handle = reinterpret_cast<usize>(handle);
  feature->params = reinterpret_cast<usize>(params);
  feature->render = render;
  feature->output = output;
  feature->auto_exposure = auto_exposure;
  return feature;
}

std::pair<std::shared_ptr<Feature>, bool> ensure_feature(const Ngx& n, Context& ctx, std::mutex& slot_mu,
                                                         std::shared_ptr<Feature>& slot_ref,
                                                         const list::HostList* list, void* raw_list,
                                                         const FeatureRequest& request, std::optional<bool> packed,
                                                         FeatureKind kind) {
  std::shared_ptr<Feature> out;
  std::shared_ptr<Feature> old;
  bool made_here = false;
  {
    const std::lock_guard<std::mutex> slot_held(slot_mu);
    const std::shared_ptr<Feature>& f = slot_ref;
    const bool fits = f && f->output == request.output && request.render[0] <= f->render[0] &&
                      request.render[1] <= f->render[1] && (f->auto_exposure || !request.auto_exposure);
    if (fits) {
      return {f, false};
    }
    bool blocked = false;
    {
      const std::lock_guard<std::mutex> refused_held(ctx.refused_lock);
      blocked = ctx.refused.blocks(kind, request);
    }
    if (blocked) {
      old = std::move(slot_ref);
      slot_ref = nullptr;
    } else {
      made_here = true;
      own(list, kCardUpscaling);
      std::shared_ptr<Feature> made;
      {
        const std::unique_lock<std::mutex> held = lock();
        made = make_feature(n, ctx, raw_list, request.render, request.output, request.auto_exposure, packed);
      }
      {
        const std::lock_guard<std::mutex> refused_held(ctx.refused_lock);
        ctx.refused.set(kind, made ? std::nullopt : std::optional<Asked>(request.key()));
      }
      out = made;
      old = std::exchange(slot_ref, std::move(made));
    }
  }
  old.reset();
  return {std::move(out), made_here};
}

bool release_idle(std::mutex& slot_mu, std::shared_ptr<Feature>& slot_ref) {
  std::shared_ptr<Feature> old;
  {
    const std::lock_guard<std::mutex> slot_held(slot_mu);
    old = std::move(slot_ref);
    slot_ref = nullptr;
  }
  const bool had = static_cast<bool>(old);
  old.reset();
  return had;
}

bool touches_list(bool creation_attempted, bool will_evaluate) noexcept {
  return creation_attempted || will_evaluate;
}

std::optional<std::array<std::array<f32, 4>, 4>> view_to_clip(std::array<f32, 2> planes, f32 fov, f32 aspect,
                                                              bool depth_inverted) noexcept {
  const f32 near_z = std::min(planes[0], planes[1]);
  const f32 far_z = std::max(planes[0], planes[1]);
  const f32 tan_half = std::tan(fov * 0.5f);
  if (!(std::isfinite(near_z) && std::isfinite(far_z) && near_z > 0.0f && far_z > near_z &&
        std::isfinite(fov) && fov > 0.01f && fov < 3.1f && std::isfinite(tan_half) && tan_half > 0.0f &&
        std::isfinite(aspect) && aspect > 0.0f)) {
    return std::nullopt;
  }
  const f32 a = depth_inverted ? (near_z / (far_z - near_z)) : (far_z / (near_z - far_z));
  const f32 b = (far_z * near_z) / (depth_inverted ? (far_z - near_z) : (near_z - far_z));
  return std::array<std::array<f32, 4>, 4>{{
      {1.0f / (aspect * tan_half), 0.0f, 0.0f, 0.0f},
      {0.0f, 1.0f / tan_half, 0.0f, 0.0f},
      {0.0f, 0.0f, a, -1.0f},
      {0.0f, 0.0f, b, 0.0f},
  }};
}

void set_eval_common(const Map& map, void* color, void* out, void* depth, void* vectors, void* exposure,
                     std::array<f32, 2> jitter, std::array<f32, 2> scale, bool reset_now, std::array<u32, 2> render,
                     f32 pre_exposure, f32 frame_ms) {
  map.set_resource("Color", color);
  map.set_resource("Output", out);
  map.set_resource("Depth", depth);
  map.set_resource("MotionVectors", vectors);
  map.set_resource("ExposureTexture", exposure);
  map.set_f32("Jitter.Offset.X", jitter[0]);
  map.set_f32("Jitter.Offset.Y", jitter[1]);
  map.set_f32("MV.Scale.X", scale[0] == 0.0f ? 1.0f : scale[0]);
  map.set_f32("MV.Scale.Y", scale[1] == 0.0f ? 1.0f : scale[1]);
  map.set_i32("Reset", reset_now ? 1 : 0);
  map.set_f32("Sharpness", 0.0f);
  map.set_u32("DLSS.Render.Subrect.Dimensions.Width", render[0]);
  map.set_u32("DLSS.Render.Subrect.Dimensions.Height", render[1]);
  map.set_f32("DLSS.Pre.Exposure", pre_exposure == 0.0f ? 1.0f : pre_exposure);
  map.set_f32("DLSS.Exposure.Scale", 1.0f);
  map.set_f32("FrameTimeDeltaInMsec", frame_ms);
}

std::array<std::pair<const char*, void*>, 9> guide_bindings(const RrGuides& guides) noexcept {
  return {{
      {"DLSS.Input.DiffuseAlbedo", guides.albedo},
      {"DLSS.Input.SpecularAlbedo", guides.specular},
      {"GBuffer.Normals", guides.normals},
      {"GBuffer.Roughness", guides.roughness},
      {"DLSSD.SpecularHitDistance", guides.hit},
      {"DLSS.Input.Bias.Current.Color.Mask", guides.reactive},
      {"GBuffer.SpecularMvec", guides.specular_mv},
      {"MotionVectorsReflection", guides.specular_mv},
      {"DLSSD.ColorBeforeTransparency", guides.before_transparency},
  }};
}

}  // namespace

// --- Map ---

namespace {
usize slot(const Map& m, usize index) noexcept { return m.params->vtable[index]; }
}  // namespace

void Map::set_u32(const char* name, u32 value) const {
  fn<void (*)(Params*, const char*, u32)>(slot(*this, layout.set_u32))(params, name, value);
}
void Map::set_i32(const char* name, i32 value) const {
  fn<void (*)(Params*, const char*, i32)>(slot(*this, layout.set_i32))(params, name, value);
}
void Map::set_f32(const char* name, f32 value) const {
  fn<void (*)(Params*, const char*, f32)>(slot(*this, layout.set_f32))(params, name, value);
}
void Map::set_resource(const char* name, void* value) const {
  fn<void (*)(Params*, const char*, void*)>(slot(*this, layout.set_d3d12))(params, name, value);
}
void Map::set_pointer(const char* name, const void* value) const {
  fn<void (*)(Params*, const char*, const void*)>(slot(*this, layout.set_pointer))(params, name, value);
}
std::optional<u64> Map::get(usize index, const char* name) const {
  u64 out = 0;
  const u32 result = fn<u32 (*)(const Params*, const char*, u64*)>(slot(*this, index))(params, name, &out);
  if (!succeeded(result)) return std::nullopt;
  return out;
}
std::optional<i32> Map::get_i32(const char* name) const {
  const std::optional<u64> v = get(layout.get_i32, name);
  if (!v) return std::nullopt;
  return static_cast<i32>(static_cast<u32>(*v));
}
std::optional<u32> Map::get_u32(const char* name) const {
  const std::optional<u64> v = get(layout.get_u32, name);
  if (!v) return std::nullopt;
  return static_cast<u32>(*v);
}

const Ngx* ngx() noexcept { return g_ngx.load(std::memory_order_acquire); }
bool rr_available() noexcept {
  const Ngx* const n = ngx();
  return n != nullptr && n->rr_available;
}
std::unique_lock<std::mutex> lock() { return std::unique_lock<std::mutex>(g_lock); }

const NgxCalls& ngx_calls() noexcept { return g_calls; }
void set_ngx_calls(const NgxCalls& calls) noexcept { g_calls = calls; }

std::optional<std::string> model_folder() {
  if (std::optional<std::string> f = folder_of(env("LARP_DLSS_PATH"))) return f;
  return g_calls.beside_exe ? g_calls.beside_exe() : std::nullopt;
}

std::optional<Layout> probe(GetParams allocate, DestroyParams destroy) {
  for (const Layout& layout : kLayouts) {
    Params* params = nullptr;
    if (!succeeded(allocate(&params)) || params == nullptr) return std::nullopt;
    const Map map{params, layout};
    map.set_u32("larp.probe.u32", 0x1234'5678u);
    map.set_f32("larp.probe.f32", 2.5f);
    bool whole = map.get_u32("larp.probe.u32") == std::optional<u32>(0x1234'5678u);
    if (whole) {
      const std::optional<u64> f = map.get(layout.get_f32, "larp.probe.f32");
      whole = f && static_cast<u32>(*f) == std::bit_cast<u32>(2.5f);
    }
    (void)destroy(params);
    if (whole) return layout;
  }
  return std::nullopt;
}

std::expected<std::string, std::string> prepare() {
  void* device = g_calls.host_device ? g_calls.host_device() : nullptr;
  if (device == nullptr) return std::unexpected(std::string("no host D3D12 device"));
  auto loaded = load_core();
  if (!loaded) return std::unexpected(loaded.error());
  const auto [module, core] = *loaded;
  std::array<usize, 7> f{};
  constexpr std::array<const char*, 7> kNames{
      "NVSDK_NGX_D3D12_Init_ProjectID",        "NVSDK_NGX_D3D12_GetCapabilityParameters",
      "NVSDK_NGX_D3D12_AllocateParameters",    "NVSDK_NGX_D3D12_DestroyParameters",
      "NVSDK_NGX_D3D12_CreateFeature",         "NVSDK_NGX_D3D12_EvaluateFeature",
      "NVSDK_NGX_D3D12_ReleaseFeature"};
  for (usize i = 0; i < f.size(); ++i) {
    auto e = export_of(module, kNames[i]);
    if (!e) return std::unexpected(e.error());
    f[i] = *e;
  }
  const auto init = fn<InitProjectId>(f[0]);
  const auto get_capability = fn<GetParams>(f[1]);
  const auto allocate = fn<GetParams>(f[2]);
  const auto destroy = fn<DestroyParams>(f[3]);
  const auto create = fn<CreateFeature>(f[4]);
  const auto evaluate = fn<EvaluateFeature>(f[5]);
  const auto release = fn<ReleaseFeature>(f[6]);
  const std::optional<std::string> model = model_folder();
  // Kept for the run: NGX may look in the folder after init returns.
  const char16_t* const* paths = nullptr;
  u32 path_count = 0;
  if (model) {
    auto* text = new std::u16string(wide(*model));  // NOLINT(cppcoreguidelines-owning-memory): kept for the run
    auto* list = new const char16_t*[1]{text->c_str()};  // NOLINT(cppcoreguidelines-owning-memory)
    paths = list;
    path_count = 1;
  }
  const std::optional<std::string> log_value = env("LARP_DLSS_LOG");
  const bool log = log_value && *log_value == "1";
  auto* info = new CommonInfo{paths, path_count, nullptr, log ? &detail::ngx_log : nullptr,  // NOLINT: kept
                              log ? 1u : 0u, false};
  // NGX writes its own files (logs) under this folder.
  const std::u16string data = wide(g_calls.temp_dir ? g_calls.temp_dir() : std::string());
  // A project identifier of ours (GUID form), engine "custom".
  const u32 initialised =
      init("6e0c1f52-5b0a-4c1e-9d63-2f1a7c9b4d10", kNgxEngineCustom, "1.0", data.c_str(), device, kNgxVersionApi, info);
  if (!succeeded(initialised))
    return std::unexpected(std::format("NGX init refused ({}; core {})", result_text(initialised), core));
  const std::optional<Layout> layout = probe(allocate, destroy);
  if (!layout) return std::unexpected(std::string("NGX's parameter maps have neither known layout"));
  Params* caps = nullptr;
  const u32 asked = get_capability(&caps);
  if (!succeeded(asked) || caps == nullptr)
    return std::unexpected(std::format("NGX gave no capability parameters ({})", result_text(asked)));
  const Map map{caps, *layout};
  const std::optional<i32> available = map.get_i32("SuperSampling.Available");
  const std::optional<i32> old_driver = map.get_i32("SuperSampling.NeedsUpdatedDriver");
  const std::optional<i32> init_result = map.get_i32("SuperSampling.FeatureInitResult");
  const bool rr_capable = map.get_i32("SuperSamplingDenoising.Available") == std::optional<i32>(1);
  const bool rr_ready =
      rr_capable && g_calls.rr_runtime_present && g_calls.rr_runtime_present(model ? model->c_str() : nullptr);
  (void)destroy(caps);
  if (old_driver && *old_driver != 0) return std::unexpected(std::string("DLSS needs a newer driver"));
  if (available != std::optional<i32>(1))
    return std::unexpected(std::format(
        "DLSS is not available (SuperSampling.Available {}, FeatureInitResult {}; model folder {})",
        option_text(available), init_result_text(init_result), model ? *model : "none: LARP_DLSS_PATH unset"));
  const u32 asked_preset = preset();
  const std::optional<std::string> jitter = env("LARP_DLSS_JITTER");
  const bool negate_jitter = parse_negate_jitter(jitter ? std::optional<std::string_view>(*jitter) : std::nullopt);
  auto* made = new Ngx{get_capability, allocate, destroy, create, evaluate, release,  // NOLINT: kept for the run
                       *layout, asked_preset, negate_jitter, rr_ready};
  const Ngx* none = nullptr;
  if (!g_ngx.compare_exchange_strong(none, made, std::memory_order_acq_rel)) delete made;
  return std::format("NGX core {}, model folder {}, preset {}, parameter maps with {}{}{}", core,
                     model ? *model : "none (the program's own)", preset_name(asked_preset), layout->name,
                     negate_jitter ? ", jitter negated (LARP_DLSS_JITTER=negate)" : "",
                     rr_ready ? ", Ray Reconstruction available" : "");
}

u32 create_context(void** context, const u8* desc, const void* /*alloc*/) {
  if (context == nullptr || desc == nullptr) return kFfxParameter;
  if (header_type(desc) != kCreateUpscale) {
    once_unknown("create", header_type(desc));
    return kFfxUnknownDesctype;
  }
  u32 upscaler = detail::taken_upscaler();
  if (upscaler == kOwn) {
    upscaler = kDlss;
    for (const u32 u : {kDlss, kFsr, kDitto}) {
      if (detail::ready(u)) {
        upscaler = u;
        break;
      }
    }
  }
  auto* ctx = new Context;  // NOLINT(cppcoreguidelines-owning-memory): the title's until destroy_context
  u32 code = kFfxOk;
  if (upscaler == kFsr || upscaler == kDitto) {
    auto [made, c] = fsr_create(upscaler == kDitto ? ffx::Library::Ditto : ffx::Library::Amd, desc);
    ctx->fsr = std::move(made);
    code = c;
  }
  ctx->flags = read<u32>(desc, 0x10);
  ctx->max_render = {read<u32>(desc, 0x14), read<u32>(desc, 0x18)};
  ctx->max_upscale = {read<u32>(desc, 0x1C), read<u32>(desc, 0x20)};
  say(1, std::format("upscaler: the title made its FidelityFX context upscaler={} flags={} hdr={} depth_inverted={} "
                     "auto_exposure={} max_render={} max_upscale={}",
                     detail::name(upscaler), hex(ctx->flags), yes((ctx->flags & kFfxHdr) != 0),
                     yes((ctx->flags & kFfxDepthInverted) != 0), yes((ctx->flags & kFfxAutoExposure) != 0),
                     size_text(ctx->max_render[0], ctx->max_render[1]),
                     size_text(ctx->max_upscale[0], ctx->max_upscale[1])));
  *context = ctx;
  return code;
}

u32 destroy_context(void** context, const void* /*alloc*/) {
  if (context == nullptr) return kFfxParameter;
  void* ctx = *context;
  if (ctx == nullptr) return kFfxParameter;
  delete static_cast<Context*>(ctx);  // NOLINT(cppcoreguidelines-owning-memory)
  *context = nullptr;
  say(0, "upscaler: the title destroyed its FidelityFX context");
  return kFfxOk;
}

u32 query(void** context, u8* desc) {
  if (desc == nullptr) return kFfxParameter;
  void* raw = context == nullptr ? nullptr : *context;
  if (raw != nullptr) {
    const auto* ctx = static_cast<const Context*>(raw);
    if (ctx->fsr) {
      if (const std::optional<u32> code = fsr_query(*ctx->fsr, desc)) {
        const u64 kind = header_type(desc);
        const usize i = kind == kQueryPhaseCount ? 0 : kind == kQueryJitterOffset ? 1 : 2;
        add(g_queries[i]);
        return *code;
      }
    }
  }
  const u64 kind = header_type(desc);
  if (kind == kQueryPhaseCount) {
    add(g_queries[0]);
    const auto render = read<u32>(desc, 0x10);
    const auto display = read<u32>(desc, 0x14);
    auto* out = read<i32*>(desc, 0x18);
    if (render == 0 || out == nullptr) return kFfxParameter;
    // As FSR: 8 times the ratio of pixel areas.
    const f32 ratio = static_cast<f32>(display) / static_cast<f32>(render);
    const i32 count = to_i32(8.0f * std::pow(ratio, 2.0f));
    std::memcpy(out, &count, sizeof count);
    return kFfxOk;
  }
  if (kind == kQueryJitterOffset) {
    add(g_queries[1]);
    const auto index = read<i32>(desc, 0x10);
    const auto count = read<i32>(desc, 0x14);
    auto* x = read<f32*>(desc, 0x18);
    auto* y = read<f32*>(desc, 0x20);
    if (count <= 0 || x == nullptr || y == nullptr) return kFfxParameter;
    i32 rem = index % count;
    if (rem < 0) rem += count;
    const i32 i = rem + 1;
    const f32 jx = halton(i, 2) - 0.5f;
    const f32 jy = halton(i, 3) - 0.5f;
    std::memcpy(x, &jx, sizeof jx);
    std::memcpy(y, &jy, sizeof jy);
    return kFfxOk;
  }
  if (kind == kQueryGpuMemory) {
    add(g_queries[2]);
    auto* out = read<u8*>(desc, 0x10);
    if (out == nullptr) return kFfxParameter;
    const std::array<u64, 2> zero{};
    std::memcpy(out, zero.data(), sizeof zero);
    return kFfxOk;
  }
  add(g_queries[3]);
  once_unknown("query", kind);
  return kFfxUnknownDesctype;
}

ID3D12Resource* input_resource(const list::HostList* list, This resource) {
  constexpr u32 kNonPixelShaderResource = 0x40;
  if (resource == nullptr) return nullptr;
  const This source = g_calls.alias_of ? g_calls.alias_of(resource) : nullptr;
  if (source != nullptr && g_calls.texture_alias) (void)g_calls.texture_alias(list, resource, source);
  if (g_calls.list_uses) g_calls.list_uses(list, resource, kNonPixelShaderResource);
  return g_calls.host_resource ? g_calls.host_resource(resource) : nullptr;
}

ID3D12Resource* output_resource(const list::HostList* list, This resource) {
  constexpr u32 kUnorderedAccess = 0x8;
  if (resource == nullptr) return nullptr;
  if (g_calls.list_uses) g_calls.list_uses(list, resource, kUnorderedAccess);
  return g_calls.host_resource ? g_calls.host_resource(resource) : nullptr;
}

u32 dispatch(void** context, const u8* desc) {
  if (context == nullptr || desc == nullptr) return kFfxParameter;
  if (header_type(desc) != kDispatchUpscale) {
    once_unknown("dispatch", header_type(desc));
    return kFfxUnknownDesctype;
  }
  void* raw_ctx = *context;
  if (raw_ctx == nullptr) return kFfxParameter;
  auto& ctx = *static_cast<Context*>(raw_ctx);
  const auto title_list = reinterpret_cast<This>(read<usize>(desc, 0x10));
  // `FfxApiResource`: the resource first, 0x30 bytes each.
  const auto resource = [&](usize offset) { return reinterpret_cast<This>(read<usize>(desc, offset)); };
  const This color = resource(0x18);
  const This depth = resource(0x48);
  const This vectors = resource(0x78);
  const This exposure = resource(0xA8);
  const This out = resource(0x138);
  std::array<f32, 2> jitter{read<f32>(desc, 0x168), read<f32>(desc, 0x16C)};
  const Ngx* n = ngx();
  if (!ctx.fsr && n != nullptr && n->negate_jitter) jitter = {-jitter[0], -jitter[1]};
  const std::array<f32, 2> scale{read<f32>(desc, 0x170), read<f32>(desc, 0x174)};
  const std::array<u32, 2> render{read<u32>(desc, 0x178), read<u32>(desc, 0x17C)};
  const std::array<u32, 2> upscale{read<u32>(desc, 0x180), read<u32>(desc, 0x184)};
  const auto frame_ms = read<f32>(desc, 0x190);
  const auto pre_exposure = read<f32>(desc, 0x194);
  const bool reset = read<u8>(desc, 0x198) != 0;
  const auto dispatch_flags = read<u32>(desc, 0x1AC);
  if (dispatch_flags != 0 && !ctx.fsr) {
    static std::atomic<bool> said{false};
    if (once(said))
      say(2, "DLSS: a dispatch has FidelityFX flags DLSS has no input for (said once) flags=" + hex(dispatch_flags));
  }
  g_sizes[0].store(render[0], std::memory_order_relaxed);
  g_sizes[1].store(render[1], std::memory_order_relaxed);
  g_sizes[2].store(upscale[0], std::memory_order_relaxed);
  g_sizes[3].store(upscale[1], std::memory_order_relaxed);
  {
    const std::lock_guard<std::mutex> held(g_jitter_lock);
    if (!g_jitter)
      g_jitter = std::array<f32, 4>{std::numeric_limits<f32>::max(), std::numeric_limits<f32>::lowest(),
                                    std::numeric_limits<f32>::max(), std::numeric_limits<f32>::lowest()};
    auto& j = *g_jitter;
    j = {std::fmin(j[0], jitter[0]), std::fmax(j[1], jitter[0]), std::fmin(j[2], jitter[1]),
         std::fmax(j[3], jitter[1])};
  }
  {
    static std::atomic<bool> said{false};
    if (once(said))
      say(0, std::format("upscaler: the title's first upscaler dispatch render={} upscale={} jitter={} {} "
                         "motion_scale={} {} frame_ms={} pre_exposure={} reset={} exposure_given={} upscaler={}",
                         size_text(render[0], render[1]), size_text(upscale[0], upscale[1]), f32_text(jitter[0]),
                         f32_text(jitter[1]), f32_text(scale[0]), f32_text(scale[1]), f32_text(frame_ms),
                         f32_text(pre_exposure), yes(reset), yes(exposure != nullptr), ctx.fsr ? "FSR" : "DLSS"));
  }
  if (ctx.fsr) return fsr_dispatch(*ctx.fsr, ctx.flags, desc, title_list);
  if (n == nullptr) return kFfxError;
  const u64 dispatch_no = ctx.dispatches.fetch_add(1, std::memory_order_relaxed) + 1;
  u32 code = kFfxError;
  bool ran = false;
  const fsr::StateBody body = [&](const list::HostList* list, list::RecordState* state) {
    ran = true;
    ID3D12Resource* const in_color = input_resource(list, color);
    ID3D12Resource* const in_depth = input_resource(list, depth);
    ID3D12Resource* const in_vectors = input_resource(list, vectors);
    ID3D12Resource* const in_out = output_resource(list, out);
    if (!in_color || !in_depth || !in_vectors || !in_out) {
      add(g_skipped);
      static std::atomic<bool> said{false};
      if (once(said))
        say(2, std::format("DLSS: a dispatch recorded nothing; a resource the title named has no host copy (false), "
                           "and the output keeps what it had (said once; counted) colour={} depth={} "
                           "motion_vectors={} output={}",
                           yes(in_color != nullptr), yes(in_depth != nullptr), yes(in_vectors != nullptr),
                           yes(in_out != nullptr)));
      return;
    }
    ID3D12Resource* const in_exposure = input_resource(list, exposure);
    if (in_exposure == nullptr) add(g_no_exposure);
    void* const raw = g_calls.command_list ? g_calls.command_list(list) : nullptr;
    const std::array<u32, 2> wanted_render{std::max(ctx.max_render[0], render[0]),
                                           std::max(ctx.max_render[1], render[1])};
    // With no exposure texture the feature finds the exposure.
    const bool auto_exposure = (ctx.flags & kFfxAutoExposure) != 0 || in_exposure == nullptr;
    const FeatureRequest request{wanted_render, upscale, auto_exposure};
    bool foreign_state = false;
    std::shared_ptr<Feature> feature;
    std::shared_ptr<void> rr_keep;
    bool rr_used = false;
    bool final_reset = reset;

    const bool rr_want = g_calls.rr_ready && g_calls.rr_ready();
    if (rr_want && g_calls.rr_gather) {
      const RrDispatchInputs rr_inputs{
          .render = render,
          .flags = ctx.flags,
          .mv_scale = scale,
          .planes = {read<f32>(desc, 0x19C), read<f32>(desc, 0x1A0)},
          .fov = read<f32>(desc, 0x1A4),
          .reset = reset,
          .color_title = reinterpret_cast<usize>(color),
          .depth_title = reinterpret_cast<usize>(depth),
          .color = in_color,
          .depth = in_depth,
          .vectors = in_vectors,
      };
      if (std::optional<RrGuides> guides = g_calls.rr_gather(list, rr_inputs)) {
        foreign_state |= guides->converted;
        rr_keep = std::move(guides->keep);
        auto [made, made_now] = ensure_feature(*n, ctx, ctx.rr_feature_lock, ctx.rr_feature, list, raw, request,
                                               guides->packed, FeatureKind::RayReconstruction);
        foreign_state |= touches_list(made_now, static_cast<bool>(made));
        if (made) {
          const Map map{reinterpret_cast<Params*>(made->params), n->layout};
          std::optional<std::array<std::array<f32, 4>, 4>> clip;
          if (guides->has_view) {
            const f32 aspect = static_cast<f32>(render[0]) / static_cast<f32>(std::max(render[1], 1u));
            clip = view_to_clip({read<f32>(desc, 0x19C), read<f32>(desc, 0x1A0)}, read<f32>(desc, 0x1A4), aspect,
                                (ctx.flags & kFfxDepthInverted) != 0);
          }
          u32 result = 0;
          bool reset_now = false;
          {
            const std::unique_lock<std::mutex> held = lock();
            const bool switch_reset = g_calls.rr_switching && g_calls.rr_switching(true);
            reset_now = made->history.needs_reset(dispatch_no, reset || switch_reset);
            set_eval_common(map, in_color, in_out, in_depth, in_vectors, in_exposure, jitter, scale, reset_now, render,
                            pre_exposure, frame_ms);
            for (const auto& [name, val] : guide_bindings(*guides)) map.set_resource(name, val);
            const void* const wtv_ptr = clip ? static_cast<const void*>(guides->world_to_view.data()) : nullptr;
            const void* const vtc_ptr = clip ? static_cast<const void*>(clip->data()) : nullptr;
            map.set_pointer("WorldToViewMatrix", wtv_ptr);
            map.set_pointer("ViewToClipMatrix", vtc_ptr);
            result = n->evaluate(raw, reinterpret_cast<const void*>(made->handle), map.params, nullptr);
            made->history.evaluated(dispatch_no, result);
          }
          if (succeeded(result)) {
            if (g_calls.rr_eval_succeeded) g_calls.rr_eval_succeeded();
            final_reset = reset_now;
            feature = std::move(made);
            rr_used = true;
          } else {
            if (g_calls.rr_eval_failed) g_calls.rr_eval_failed(result);
          }
        } else {
          if (g_calls.rr_creation_failed) g_calls.rr_creation_failed();
        }
      }
    }
    if (!rr_want && release_idle(ctx.rr_feature_lock, ctx.rr_feature)) {
      if (g_calls.after_foreign) g_calls.after_foreign(state, list);
      foreign_state = true;
    }

    if (!feature) {
      auto [made, made_now] = ensure_feature(*n, ctx, ctx.feature_lock, ctx.feature, list, raw, request, std::nullopt,
                                             FeatureKind::SuperResolution);
      foreign_state |= touches_list(made_now, static_cast<bool>(made));
      if (made) {
        const Map map{reinterpret_cast<Params*>(made->params), n->layout};
        u32 result = 0;
        bool reset_now = false;
        {
          const std::unique_lock<std::mutex> held = lock();
          if (made->history.skipped(dispatch_no) && !reset) {
            static std::atomic<u64> said{0};
            if (said.fetch_add(1, std::memory_order_relaxed) < 3)
              say(1, std::format("DLSS: history restarted, the upscaler did not get the dispatch before this one "
                                 "(said 3 times at most) dispatch={}",
                                 dispatch_no));
          }
          const bool switch_reset = g_calls.rr_switching && g_calls.rr_switching(false);
          reset_now = made->history.needs_reset(dispatch_no, reset || switch_reset);
          set_eval_common(map, in_color, in_out, in_depth, in_vectors, in_exposure, jitter, scale, reset_now, render,
                          pre_exposure, frame_ms);
          result = n->evaluate(raw, reinterpret_cast<const void*>(made->handle), map.params, nullptr);
          made->history.evaluated(dispatch_no, result);
        }
        if (succeeded(result)) {
          final_reset = reset_now;
          feature = std::move(made);
        } else {
          once_failed("evaluating", result);
        }
      }
    }

    if (!feature) {
      if (g_calls.hold && rr_keep) g_calls.hold(list, std::move(rr_keep));
      if (foreign_state) {
        // Failed creation, conversion or evaluation may have set heaps, a root signature or a pipeline of NGX's.
        if (g_calls.after_foreign) g_calls.after_foreign(state, list);
        own(list, cardzones::kAfterUpscaler);
      }
      return;
    }
    own(list, rr_used ? "layer: upscaler (DLSS Ray Reconstruction)" : "layer: upscaler (DLSS)");
    own(list, kCardUpscaling);
    // NGX left the list in a state of its own.
    if (g_calls.after_foreign) g_calls.after_foreign(state, list);
    // The list's run needs the feature: released only after it.
    if (g_calls.hold) {
      g_calls.hold(list, std::shared_ptr<void>(std::move(feature)));
      if (rr_keep) g_calls.hold(list, std::move(rr_keep));
    }
    if (g_calls.rr_took) g_calls.rr_took(rr_used);
    add(g_evaluated);
    if (!rr_used) add(g_resets, final_reset ? 1 : 0);
    code = kFfxOk;
    if (g_calls.sharpen_record) g_calls.sharpen_record(list, state, in_out, (ctx.flags & kFfxHdr) != 0);
    // The frame's depth, motion vectors and camera, for the frame generated at its present.
    if (g_calls.dlssfg_dispatched) {
      fsr::Dispatched d;
      d.depth = depth;
      d.vectors = vectors;
      d.render[0] = render[0];
      d.render[1] = render[1];
      d.upscale[0] = upscale[0];
      d.upscale[1] = upscale[1];
      d.vectors_scale[0] = scale[0];
      d.vectors_scale[1] = scale[1];
      d.jitter[0] = jitter[0];
      d.jitter[1] = jitter[1];
      d.reset = final_reset;
      d.planes[0] = read<f32>(desc, 0x19C);
      d.planes[1] = read<f32>(desc, 0x1A0);
      d.fov = read<f32>(desc, 0x1A4);
      d.depth_inverted = (ctx.flags & kFfxDepthInverted) != 0;
      d.vectors_jittered = (ctx.flags & kFfxMvJittered) != 0;
      d.vectors_at_output = (ctx.flags & kFfxDisplayResolutionMv) != 0;
      g_calls.dlssfg_dispatched(list, title_list, d);
    }
    own(list, cardzones::kAfterUpscaler);
  };
  if (g_calls.with_state) g_calls.with_state(title_list, body);
  if (!ran) {
    add(g_skipped);
    static std::atomic<bool> said{false};
    if (once(said))
      say(2, std::format("DLSS: a dispatch recorded nothing; the list the title named has no host list, and the "
                         "output keeps what it had (said once; counted) list={}",
                         hex(reinterpret_cast<usize>(title_list))));
  }
  return code;
}

namespace detail {

Creation create_feature(CreateFeature create, void* list, i32 feature, Params* params, void** handle) {
  const auto now = g_calls.create_clock;
  if (!now) return {create(list, feature, params, handle), std::nullopt};
  const auto begin = now();
  const u32 result = create(list, feature, params, handle);
  return {result, std::chrono::duration_cast<std::chrono::microseconds>(now() - begin).count()};
}

void Creation::report(const char* feature, void (*log)(int, const std::string&)) const noexcept {
  if (!host_us || !log) return;
  try {
    log(1, std::format("NGX CreateFeature feature={} host_us={} result={:#x}", feature, *host_us, result));
  } catch (...) {
    // A diagnostic failure must leave NGX ownership and error handling intact.
  }
}

void ngx_log(const char* message, u32 /*level*/, i32 /*feature*/) {
  if (message == nullptr) return;
  say(1, "NGX: the library says: " + trim_end(utf8_lossy(message)));
}

Counts counts() noexcept {
  const auto get = [](const std::atomic<u64>& c) { return c.load(std::memory_order_relaxed); };
  return Counts{get(g_created),     get(g_released), get(g_evaluated), get(g_failed),
                get(g_resets),      get(g_skipped),  get(g_no_exposure),
                {get(g_queries[0]), get(g_queries[1]), get(g_queries[2]), get(g_queries[3])}};
}

void forget_ngx_for_tests() noexcept { g_ngx.store(nullptr, std::memory_order_release); }

}  // namespace detail

}  // namespace larp::gpu::dlss
