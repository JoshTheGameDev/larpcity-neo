#include "rt_ultra.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <mutex>
#include <span>
#include <string>
#include <string_view>

#include "larp/core/log.h"
#include "larp/game/builds.h"
#if defined(LARP_CPP_GPU)
#include "larp/gpu/indirect.h"
#include "larp/gpu/rr.h"
#endif
#include "larp/loader/detour.h"

namespace larp::app::rt_ultra {
namespace {

constexpr const char* kModule = "larp::rt_ultra";
constexpr std::string_view kRetailBuild = "b99f876b74d4a77f03af5f878223b27bd647b5c35a79d5decd9f716504239e93";

constexpr std::array<f32, 4> kQ3SafeRough = {1.0f, 2.0f, 1.0f, 1.0f};
constexpr std::array<f32, 4> kQ3SafeRemapQ2 = {0.0f, 0.25f, 0.0f, 0.0f};
constexpr std::array<f32, 2> kStockSrMinAlpha2 = {0.025f, 0.05f};
constexpr std::array<f32, 4> kStockSrTraceDist4 = {75.0f, 150.0f, 75.0f, 75.0f};

// Verified RVAs for PE TimeDateStamp 0x6AF783D4 (b99f876b).
namespace rva {
inline constexpr usize kFnSrFrameUpdate = 0x0022AEE0;
inline constexpr usize kFnSrInitReset = 0x01EEA9E0;
inline constexpr usize kFnSrDestroy = 0x0358D170;

inline constexpr usize kQ2SsrSteps = 0x06B4D9A0;
inline constexpr usize kQ2Roughness70 = 0x06B4D9D0;
inline constexpr usize kQ2AtlasDim = 0x06B4DA50;

inline constexpr usize kQ3ProbeSpacing = 0x06B4DA60;
inline constexpr usize kQ3ProbeMult = 0x06B4DA64;
inline constexpr usize kQ3ProbeScale = 0x06B4DA6C;
inline constexpr std::array<usize, 3> kQ3SrCaps = {0x06B4DA8C, 0x06B4DA90, 0x06B4DA98};
inline constexpr std::array<usize, 2> kQ3RoughTable = {0x06B4DAC0, 0x06B4DAD0};
inline constexpr std::array<usize, 3> kQ3NanTable = {0x06B4DAE0, 0x06B4DAF0, 0x06B4DB00};

inline constexpr std::array<usize, 3> kSrLiveRough = {0x06B4DF70, 0x06B4DF80, 0x06B4DF90};
inline constexpr std::array<usize, 3> kSrLiveVecs = {0x0876E160, 0x0876E170, 0x0876E180};

inline constexpr usize kSrActiveGiTier = 0x06B4DEF4;
inline constexpr usize kSrUpscaleMode = 0x06B4DF58;
inline constexpr usize kRtgiProbeClamp = 0x06B4DC88;

inline constexpr usize kSrTileBufA = 0x0876E640;
inline constexpr usize kSrTileViewA = 0x0876E660;
inline constexpr usize kSrTileBufB = 0x0876E680;
inline constexpr usize kSrTileViewB = 0x0876E6A0;

inline constexpr usize kSrMinAlpha2 = 0x06B4DF00;
inline constexpr std::array<usize, 2> kSrTempCap = {0x06B4DF18, 0x06B4DF1C};
inline constexpr usize kSrDenoiserEnable = 0x06B4DF28;
inline constexpr usize kSrMinBlendAlpha = 0x06B4DF40;
inline constexpr usize kSrTemporalRamp = 0x06B4DF48;
inline constexpr usize kSrTraceDist4 = 0x06B4E010;
inline constexpr usize kSrSpatialSteps = 0x06B4E030;

inline constexpr usize kRtgiScreenWeight = 0x06B4DC94;
inline constexpr usize kRtgiScreenHyst = 0x06B4DC98;
inline constexpr std::array<usize, 3> kRtgiHyst = {0x06B4DD94, 0x06B4DD9C, 0x06B4DE28};
inline constexpr usize kRtgiIters = 0x06B4DE20;
inline constexpr usize kRtgiBatch = 0x06B4DE24;
}  // namespace rva

struct StockValues {
  i32 q2_ssr_steps = 24;
  std::array<f32, 4> q2_roughness70{};
  i32 q2_atlas_dim = 16;
  u8 sr_denoiser_enable = 1;
  std::array<i32, 2> sr_temp_cap{32, 32};
  f32 sr_min_blend_alpha = 0.05f;
  f32 sr_temporal_ramp = 1.0f;
  i32 sr_spatial_steps = 16;
  f32 rtgi_screen_weight = 1.0f;
  f32 rtgi_screen_hyst = 0.96f;
  std::array<f32, 3> rtgi_hyst{};
  i32 rtgi_iters = 1;
  u32 rtgi_batch = 8;
};

std::atomic<uptr> g_base{0};
std::atomic<u8> g_mode{static_cast<u8>(Mode::Off)};
std::atomic<u8> g_probes{static_cast<u8>(ProbeMode::Fast32px)};
std::atomic<u8> g_sr_res{static_cast<u8>(SrResMode::Auto)};
std::atomic<f32> g_dist_scale{1.5f};
std::atomic<u32> g_rtgi_batch{12u};
std::atomic<bool> g_mode_set{false};
std::atomic<bool> g_probes_set{false};
std::atomic<bool> g_sr_res_set{false};
std::atomic<bool> g_dist_scale_set{false};
std::atomic<bool> g_rtgi_batch_set{false};
std::atomic<bool> g_hooks_installed{false};
std::atomic<bool> g_was_active_mode{false};
std::atomic<bool> g_active{false};
std::atomic<i32> g_last_active_gi{-1};
std::atomic<bool> g_half_res_sr{true};

// The title's own GI tier, and the frame count a new value must hold before it is acted on. See
// settle_gi_tier below.
constexpr i32 kGiSettleFramesDefault = 45;
std::atomic<i32> g_gi_stable{-1};
std::atomic<i32> g_gi_cand{-1};
std::atomic<i32> g_gi_run{0};

void sync_indirect_split(Mode m) noexcept {
#if defined(LARP_CPP_GPU)
  gpu::indirect::set_rt_ultra_split(m != Mode::Off);
#else
  (void)m;
#endif
}

void sync_sr_half_res(bool half_res) noexcept {
  if (g_half_res_sr.load(std::memory_order_acquire) != half_res) {
    g_half_res_sr.store(half_res, std::memory_order_release);
  }
#if defined(LARP_CPP_GPU)
  if (gpu::rr::sr_half_res() != half_res) {
    gpu::rr::set_sr_half_res(half_res);
  }
#endif
}

std::atomic<uptr> g_orig_sr_frame_update{0};
std::atomic<uptr> g_orig_sr_init_reset{0};
std::atomic<uptr> g_orig_sr_destroy{0};

std::mutex g_mu;
StockValues g_stock{};

template <class... A>
void say(std::format_string<A...> fmt, A&&... a) {
  const std::string line = std::format(fmt, std::forward<A>(a)...);
  std::fwrite(line.data(), 1, line.size(), stdout);
  std::fputc('\n', stdout);
  std::fflush(stdout);
}

std::string trim_lower(std::string_view s) {
  const auto is_blank = [](char c) { return c == ' ' || (c >= '\t' && c <= '\r'); };
  while (!s.empty() && is_blank(s.front())) s.remove_prefix(1);
  while (!s.empty() && is_blank(s.back())) s.remove_suffix(1);
  std::string out(s);
  for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

i32 gi_settle_frames() noexcept {
  static const i32 frames = [] {
    const char* const raw = std::getenv("LARP_RT_ULTRA_GI_SETTLE");  // NOLINT(concurrency-mt-unsafe)
    if (raw == nullptr) return kGiSettleFramesDefault;
    const std::string t = trim_lower(raw);
    const bool digits = !t.empty() && std::all_of(t.begin(), t.end(), [](char c) { return c >= '0' && c <= '9'; });
    if (!digits) return kGiSettleFramesDefault;
    const long v = std::strtol(t.c_str(), nullptr, 10);
    return v < 0 ? kGiSettleFramesDefault : static_cast<i32>(std::min<long>(v, 1000));
  }();
  return frames;
}

// The title's GI tier dips for a few frames whenever one of its ray-tracing passes falls out of
// budget. Acting on the raw value flipped the SR between full-res direct and half-res upscaled, and
// every flip makes the title rebuild its FidelityFX context and NGX recreate the upscaler: four
// 1.8 to 2.3 second holes in the presents in three minutes of the play.log of 2026-12-18, each at
// the same 2288x960 -> 3440x1440 parameters it had already used. So a new tier is acted on only
// once it has held for LARP_RT_ULTRA_GI_SETTLE of the title's SR frame updates (default 45; 0 acts
// on the raw value as before). The picture during the dips keeps the settled mode, which is what it
// was rendered with a moment earlier and what it returns to as soon as the dip ends.

// The tier in force. -1 until the first read, which installs the raw value.
i32 active_gi_tier() noexcept { return std::max(g_gi_stable.load(std::memory_order_acquire), 0); }

// Adopts `raw` at once: a deliberate state change (install, the title's own SR reset, a switch
// moved), where waiting for the tier to settle would leave the SR in the wrong mode.
i32 adopt_gi_tier(i32 raw) noexcept {
  g_gi_stable.store(raw, std::memory_order_release);
  g_gi_cand.store(raw, std::memory_order_release);
  g_gi_run.store(0, std::memory_order_release);
  return raw;
}

// The tier to act on this frame, plus a line saying so when the raw value disagrees with it.
i32 settle_gi_tier(i32 raw) noexcept {
  const i32 stable = g_gi_stable.load(std::memory_order_acquire);
  if (stable < 0 || raw == stable) return adopt_gi_tier(raw);
  const i32 run = raw == g_gi_cand.load(std::memory_order_relaxed)
                      ? g_gi_run.load(std::memory_order_relaxed) + 1
                      : 1;
  g_gi_cand.store(raw, std::memory_order_release);
  g_gi_run.store(run, std::memory_order_release);
  const i32 need = gi_settle_frames();
  if (need == 0 || run >= need) return adopt_gi_tier(raw);
  static std::atomic<i32> said_flicker{-1};
  if (said_flicker.exchange(raw, std::memory_order_relaxed) != raw)
    LARP_LOG(Debug, kModule, "active GI tier flickering; the SR mode is held", log_arg("raw_gi", raw),
             log_arg("holding_gi", stable), log_arg("frames_held", run), log_arg("frames_needed", need));
  return stable;
}

Mode parse_mode_env() {
  const char* const raw = std::getenv("LARP_RT_ULTRA");  // NOLINT(concurrency-mt-unsafe)
  if (raw == nullptr) return Mode::Off;
  const std::string t = trim_lower(raw);
  if (t.empty() || t == "0" || t == "off" || t == "false" || t == "no") return Mode::Off;
  if (t == "2" || t == "raw" || t == "bypass") return Mode::RawBypass;
  if (t == "1" || t == "on" || t == "true" || t == "crisp") return Mode::Crisp;
  return Mode::Off;
}

ProbeMode parse_probe_env() {
  const char* const raw = std::getenv("LARP_RT_ULTRA_PROBES");  // NOLINT(concurrency-mt-unsafe)
  if (raw == nullptr) return ProbeMode::Fast32px;
  const std::string t = trim_lower(raw);
  if (t == "16" || t == "16px" || t == "ultra") return ProbeMode::Ultra16px;
  if (t == "8" || t == "8px" || t == "native") return ProbeMode::Native8px;
  return ProbeMode::Fast32px;
}

SrResMode parse_sr_res_env() {
  const char* const raw = std::getenv("LARP_RT_SR_RES");  // NOLINT(concurrency-mt-unsafe)
  if (raw == nullptr) return SrResMode::Auto;
  const std::string t = trim_lower(raw);
  if (t == "1" || t == "half") return SrResMode::Half;
  if (t == "2" || t == "full") return SrResMode::Full;
  return SrResMode::Auto;
}

f32 parse_dist_scale_env() {
  const char* const raw = std::getenv("LARP_RT_ULTRA_DIST_SCALE");  // NOLINT(concurrency-mt-unsafe)
  if (raw == nullptr) return 1.5f;
  const std::string t = trim_lower(raw);
  if (t.empty()) return 1.5f;
  char* end = nullptr;
  const f32 val = std::strtof(t.c_str(), &end);
  if (end == t.c_str() || *end != '\0' || !std::isfinite(val)) return 1.5f;
  return std::clamp(val, 0.5f, 4.0f);
}

u32 parse_rtgi_batch_env() {
  const char* const raw = std::getenv("LARP_RT_ULTRA_RTGI_BATCH");  // NOLINT(concurrency-mt-unsafe)
  if (raw == nullptr) return 12u;
  const std::string t = trim_lower(raw);
  if (t.empty() || t[0] == '-') return 12u;
  char* end = nullptr;
  const unsigned long val = std::strtoul(t.c_str(), &end, 10);
  if (end == t.c_str() || *end != '\0') return 12u;
  return static_cast<u32>(std::clamp(val, 1ul, 32ul));
}

const char* mode_label(Mode m) noexcept {
  switch (m) {
    case Mode::Off: return "off";
    case Mode::Crisp: return "crisp (2-pass SR)";
    case Mode::RawBypass: return "raw (1-spp SR bypass)";
  }
  return "off";
}

const char* probe_label(ProbeMode p) noexcept {
  switch (p) {
    case ProbeMode::Fast32px: return "32px";
    case ProbeMode::Ultra16px: return "16px";
    case ProbeMode::Native8px: return "8px";
  }
  return "32px";
}

const char* sr_res_label(SrResMode m) noexcept {
  switch (m) {
    case SrResMode::Auto: return "auto";
    case SrResMode::Half: return "half";
    case SrResMode::Full: return "full";
  }
  return "auto";
}

struct ProbeParams {
  i32 spacing;
  i32 mult;
  f32 scale;
};

ProbeParams probe_params(ProbeMode p) noexcept {
  switch (p) {
    case ProbeMode::Ultra16px: return {16, 2, 2.0f};
    case ProbeMode::Native8px: return {8, 1, 4.0f};
    case ProbeMode::Fast32px:
    default: return {32, 4, 2.0f};
  }
}

template <class T>
[[nodiscard]] T read_rel(uptr base, usize off) noexcept {
  T val{};
  std::memcpy(&val, reinterpret_cast<const void*>(base + off), sizeof(T));
  return val;
}

template <class T>
void write_rel(uptr base, usize off, const T& val) noexcept {
  std::memcpy(reinterpret_cast<void*>(base + off), &val, sizeof(T));
}

[[nodiscard]] bool is_degenerate_remap(const std::array<f32, 4>& v) noexcept {
  return std::fabs(v[1] - v[0]) < 1e-4f && v[0] > 0.5f;
}

bool patch_q3_nan_and_direct_mode(uptr base, bool settle_gi = false) noexcept {
  for (const usize off : rva::kQ3RoughTable) {
    const auto cur = read_rel<std::array<f32, 4>>(base, off);
    if (std::fabs(cur[1] - cur[0]) < 1e-4f) write_rel(base, off, kQ3SafeRough);
  }
  for (const usize off : rva::kSrLiveRough) {
    const auto cur = read_rel<std::array<f32, 4>>(base, off);
    if (is_degenerate_remap(cur)) write_rel(base, off, kQ3SafeRough);
  }
  for (const usize off : rva::kQ3NanTable) {
    const auto cur = read_rel<std::array<f32, 4>>(base, off);
    if (cur[0] != kQ3SafeRemapQ2[0] || cur[1] != kQ3SafeRemapQ2[1] || cur[0] >= cur[1]) {
      write_rel(base, off, kQ3SafeRemapQ2);
    }
  }
  for (const usize off : rva::kSrLiveVecs) {
    const auto cur = read_rel<std::array<f32, 4>>(base, off);
    if (is_degenerate_remap(cur)) write_rel(base, off, kQ3SafeRemapQ2);
  }
  // Sync byte_146B4DF58: 0 = full-res direct SR (Q3), 1 = half-res 2x upscaler (Q0..Q2).
  const i32 raw_gi = read_rel<i32>(base, rva::kSrActiveGiTier);
  const i32 active_gi = settle_gi ? settle_gi_tier(raw_gi) : adopt_gi_tier(raw_gi);
  const SrResMode res_mode = sr_res_mode();
  const u8 want_upscale =
      res_mode == SrResMode::Half ? 1u : (res_mode == SrResMode::Full ? 0u : (active_gi == 3 ? 0u : 1u));
  if (read_rel<u8>(base, rva::kSrUpscaleMode) != want_upscale) {
    write_rel<u8>(base, rva::kSrUpscaleMode, want_upscale);
  }
  sync_sr_half_res(want_upscale != 0u);
  const i32 prev_gi = g_last_active_gi.exchange(active_gi, std::memory_order_acq_rel);
  if (prev_gi == 3 && active_gi < 3) {
    write_rel<i32>(base, rva::kRtgiProbeClamp, 32);
    LARP_LOG(Info, kModule, "active GI dropped below Ultra: resetting RTGI probe clamp to stock 32",
             log_arg("prev_gi", prev_gi), log_arg("active_gi", active_gi), log_arg("upscale", want_upscale),
             log_arg("raw_gi", raw_gi));
  } else if (prev_gi >= 0 && prev_gi != active_gi) {
    LARP_LOG(Info, kModule, "active GI tier changed", log_arg("prev_gi", prev_gi), log_arg("active_gi", active_gi),
             log_arg("upscale", want_upscale), log_arg("raw_gi", raw_gi));
  }
  static std::atomic<i32> logged_upscale{-1};
  const i32 state_key = (static_cast<i32>(res_mode) << 4) | static_cast<i32>(want_upscale);
  if ((active_gi == 3 || res_mode != SrResMode::Auto) &&
      logged_upscale.exchange(state_key, std::memory_order_relaxed) != state_key) {
    LARP_LOG(Info, kModule,
             want_upscale == 0u ? "SR Q3 full-res direct mode active" : "SR half-res upscaled mode active",
             log_arg("active_gi", active_gi), log_arg("upscale", want_upscale),
             log_arg("sr_res", sr_res_label(res_mode)));
  }
  return prev_gi != active_gi;
}

void patch_q3_table(uptr base, Mode m, ProbeMode probes, bool reset_sticky_clamp) noexcept {
  const ProbeParams pp = m == Mode::Off ? ProbeParams{8, 1, 4.0f} : probe_params(probes);
  write_rel<i32>(base, rva::kQ3ProbeSpacing, pp.spacing);
  write_rel<i32>(base, rva::kQ3ProbeMult, pp.mult);
  write_rel<f32>(base, rva::kQ3ProbeScale, pp.scale);

  const bool raw_half_res =
      m == Mode::RawBypass && (sr_res_mode() == SrResMode::Half || read_rel<u8>(base, rva::kSrUpscaleMode) != 0u);
  // The clamp below compares against the tier in force, not the raw per-frame value, so a flicker
  // cannot drop the probe spacing while the SR is being kept in its settled mode.
  const i32 cap = m == Mode::Off ? 16 : (m == Mode::Crisp ? 2 : (raw_half_res ? 8 : 1));
  const i32 steps = m == Mode::Off ? 16 : (m == Mode::Crisp ? 2 : (raw_half_res ? 4 : 0));
  write_rel<i32>(base, rva::kQ3SrCaps[0], cap);
  write_rel<i32>(base, rva::kQ3SrCaps[1], cap);
  write_rel<i32>(base, rva::kQ3SrCaps[2], steps);

  if (reset_sticky_clamp) {
    const i32 active_gi = active_gi_tier();
    const i32 target_clamp = (m != Mode::Off && active_gi == 3) ? pp.spacing : 32;
    write_rel<i32>(base, rva::kRtgiProbeClamp, target_clamp);
  }
}

void patch_q2_hybrid(uptr base, bool enable) noexcept {
  write_rel(base, rva::kQ2Roughness70, g_stock.q2_roughness70);
  if (enable) {
    write_rel<i32>(base, rva::kQ2SsrSteps, 32);
    write_rel<i32>(base, rva::kQ2AtlasDim, 32);
  } else {
    write_rel<i32>(base, rva::kQ2SsrSteps, g_stock.q2_ssr_steps);
    write_rel<i32>(base, rva::kQ2AtlasDim, g_stock.q2_atlas_dim);
  }
}

void apply_sr_tuning(uptr base, Mode m, bool in_reset) noexcept {
  if (m == Mode::Off) {
    if (!in_reset) {
      write_rel<u8>(base, rva::kSrDenoiserEnable, g_stock.sr_denoiser_enable);
      write_rel<i32>(base, rva::kSrSpatialSteps, g_stock.sr_spatial_steps);
      write_rel<i32>(base, rva::kSrTempCap[0], g_stock.sr_temp_cap[0]);
      write_rel<i32>(base, rva::kSrTempCap[1], g_stock.sr_temp_cap[1]);
    }
    write_rel(base, rva::kSrMinAlpha2, kStockSrMinAlpha2);
    write_rel<f32>(base, rva::kSrMinBlendAlpha, g_stock.sr_min_blend_alpha);
    write_rel<f32>(base, rva::kSrTemporalRamp, g_stock.sr_temporal_ramp);
    write_rel(base, rva::kSrTraceDist4, kStockSrTraceDist4);
    return;
  }

  const f32 alpha_mul = m == Mode::RawBypass ? 4.0f : 2.0f;
  const std::array<f32, 2> alpha = {
      std::clamp(kStockSrMinAlpha2[0] * alpha_mul, 0.005f, 0.50f),
      std::clamp(kStockSrMinAlpha2[1] * alpha_mul, 0.005f, 0.50f),
  };
  const f32 dist_scale = g_dist_scale.load(std::memory_order_acquire);
  const std::array<f32, 4> dist = {
      std::clamp(kStockSrTraceDist4[0] * dist_scale, 50.0f, 600.0f),
      std::clamp(kStockSrTraceDist4[1] * dist_scale, 50.0f, 600.0f),
      std::clamp(kStockSrTraceDist4[2] * dist_scale, 50.0f, 600.0f),
      std::clamp(kStockSrTraceDist4[3] * dist_scale, 50.0f, 600.0f),
  };
  if (m == Mode::Crisp) {
    write_rel(base, rva::kSrMinAlpha2, alpha);
    write_rel<u8>(base, rva::kSrDenoiserEnable, 1);
    write_rel<i32>(base, rva::kSrSpatialSteps, 2);
    write_rel<i32>(base, rva::kSrTempCap[0], 2);
    write_rel<i32>(base, rva::kSrTempCap[1], 2);
    write_rel<f32>(base, rva::kSrMinBlendAlpha, 0.15f);
    write_rel<f32>(base, rva::kSrTemporalRamp, 3.0f);
  } else {
    const bool half_res = sr_res_mode() == SrResMode::Half || read_rel<u8>(base, rva::kSrUpscaleMode) != 0u;
    if (half_res) {
      if (!in_reset) {
        write_rel<u8>(base, rva::kSrDenoiserEnable, g_stock.sr_denoiser_enable);
        write_rel<i32>(base, rva::kSrSpatialSteps, std::max(g_stock.sr_spatial_steps, 4));
        write_rel<i32>(base, rva::kSrTempCap[0], std::max(g_stock.sr_temp_cap[0], 8));
        write_rel<i32>(base, rva::kSrTempCap[1], std::max(g_stock.sr_temp_cap[1], 8));
      }
      write_rel(base, rva::kSrMinAlpha2, kStockSrMinAlpha2);
      write_rel<f32>(base, rva::kSrMinBlendAlpha, g_stock.sr_min_blend_alpha);
      write_rel<f32>(base, rva::kSrTemporalRamp, g_stock.sr_temporal_ramp);
      static std::atomic<bool> logged_raw_half{false};
      if (!logged_raw_half.exchange(true, std::memory_order_relaxed)) {
        LARP_LOG(Info, kModule,
                 "RT Ultra raw mode with half-res SR: preserving temporal history and spatial upsample",
                 log_arg("sr_res", sr_res_label(sr_res_mode())));
      }
    } else {
      write_rel(base, rva::kSrMinAlpha2, alpha);
      write_rel<u8>(base, rva::kSrDenoiserEnable, 0);
      write_rel<i32>(base, rva::kSrSpatialSteps, 0);
      write_rel<i32>(base, rva::kSrTempCap[0], 1);
      write_rel<i32>(base, rva::kSrTempCap[1], 1);
      write_rel<f32>(base, rva::kSrMinBlendAlpha, 0.30f);
      write_rel<f32>(base, rva::kSrTemporalRamp, 1.5f);
    }
  }
  write_rel(base, rva::kSrTraceDist4, dist);
}

void apply_all(uptr base, Mode m, ProbeMode probes, bool in_reset) noexcept {
  patch_q3_nan_and_direct_mode(base);
  const i32 active_gi = active_gi_tier();
  const bool q3_rtgi_active = m != Mode::Off && active_gi == 3;
  patch_q3_table(base, m, probes, false);
  patch_q2_hybrid(base, q3_rtgi_active);
  apply_sr_tuning(base, m, in_reset);

  if (!q3_rtgi_active) {
    write_rel<f32>(base, rva::kRtgiScreenWeight, g_stock.rtgi_screen_weight);
    write_rel<f32>(base, rva::kRtgiScreenHyst, g_stock.rtgi_screen_hyst);
    for (usize i = 0; i < 3; ++i) write_rel<f32>(base, rva::kRtgiHyst[i], g_stock.rtgi_hyst[i]);
    write_rel<i32>(base, rva::kRtgiIters, g_stock.rtgi_iters);
    write_rel<u32>(base, rva::kRtgiBatch, g_stock.rtgi_batch);
  } else {
    write_rel<f32>(base, rva::kRtgiScreenWeight, 5.0f);
    write_rel<f32>(base, rva::kRtgiScreenHyst, 0.94f);
    constexpr std::array<f32, 3> kHyst = {0.94f, 0.90f, 0.90f};
    for (usize i = 0; i < 3; ++i) write_rel<f32>(base, rva::kRtgiHyst[i], kHyst[i]);
    write_rel<i32>(base, rva::kRtgiIters, 1);
    write_rel<u32>(base, rva::kRtgiBatch, g_rtgi_batch.load(std::memory_order_acquire));
  }
}

void capture_stock(uptr base) noexcept {
  g_stock.q2_ssr_steps = read_rel<i32>(base, rva::kQ2SsrSteps);
  g_stock.q2_roughness70 = read_rel<std::array<f32, 4>>(base, rva::kQ2Roughness70);
  g_stock.q2_atlas_dim = read_rel<i32>(base, rva::kQ2AtlasDim);
  g_stock.sr_denoiser_enable = read_rel<u8>(base, rva::kSrDenoiserEnable);
  g_stock.sr_temp_cap[0] = read_rel<i32>(base, rva::kSrTempCap[0]);
  g_stock.sr_temp_cap[1] = read_rel<i32>(base, rva::kSrTempCap[1]);
  g_stock.sr_min_blend_alpha = read_rel<f32>(base, rva::kSrMinBlendAlpha);
  g_stock.sr_temporal_ramp = read_rel<f32>(base, rva::kSrTemporalRamp);
  g_stock.sr_spatial_steps = read_rel<i32>(base, rva::kSrSpatialSteps);
  g_stock.rtgi_screen_weight = read_rel<f32>(base, rva::kRtgiScreenWeight);
  g_stock.rtgi_screen_hyst = read_rel<f32>(base, rva::kRtgiScreenHyst);
  for (usize i = 0; i < 3; ++i) g_stock.rtgi_hyst[i] = read_rel<f32>(base, rva::kRtgiHyst[i]);
  g_stock.rtgi_iters = read_rel<i32>(base, rva::kRtgiIters);
  g_stock.rtgi_batch = read_rel<u32>(base, rva::kRtgiBatch);
}

u64 __fastcall hook_sr_frame_update(u64 a1, u64 a2, u64 a3, u64 a4) {
  const uptr base = g_base.load(std::memory_order_acquire);
  if (base != 0) {
    const Mode m = mode();
    const SrResMode res = sr_res_mode();
    if (m != Mode::Off) {
      g_was_active_mode.store(true, std::memory_order_release);
      std::lock_guard lock(g_mu);
      // Settle: only a tier that has held for a while moves the SR mode. A flip of that mode makes
      // the title rebuild its FidelityFX context, which costs a second and more of presents.
      const bool gi_changed = patch_q3_nan_and_direct_mode(base, /*settle_gi=*/true);
      if (gi_changed) {
        apply_all(base, m, probe_mode(), false);
      } else {
        apply_sr_tuning(base, m, false);
      }
    } else {
      const bool had_active = g_was_active_mode.exchange(false, std::memory_order_acq_rel);
      if (had_active || res != SrResMode::Auto) {
        std::lock_guard lock(g_mu);
        if (had_active)
          apply_all(base, Mode::Off, probe_mode(), false);
        else
          patch_q3_nan_and_direct_mode(base);
      } else {
        sync_sr_half_res(read_rel<u8>(base, rva::kSrUpscaleMode) != 0u);
      }
    }
  }
  const uptr orig = g_orig_sr_frame_update.load(std::memory_order_acquire);
  return orig != 0 ? reinterpret_cast<u64(__fastcall*)(u64, u64, u64, u64)>(orig)(a1, a2, a3, a4) : 0;
}

u64 __fastcall hook_sr_init_reset(u64 a1, u64 a2, u64 a3, u64 a4) {
  const uptr base = g_base.load(std::memory_order_acquire);
  const Mode m = mode();
  const ProbeMode p = probe_mode();
  if (base != 0 && m != Mode::Off) {
    std::lock_guard lock(g_mu);
    patch_q3_nan_and_direct_mode(base);
    patch_q3_table(base, m, p, true);
    patch_q2_hybrid(base, active_gi_tier() == 3);
  }

  const uptr orig = g_orig_sr_init_reset.load(std::memory_order_acquire);
  const u64 ret = orig != 0 ? reinterpret_cast<u64(__fastcall*)(u64, u64, u64, u64)>(orig)(a1, a2, a3, a4) : 0;

  if (base != 0) {
    std::lock_guard lock(g_mu);
    g_stock.sr_spatial_steps = read_rel<i32>(base, rva::kSrSpatialSteps);
    g_stock.sr_temp_cap[0] = read_rel<i32>(base, rva::kSrTempCap[0]);
    g_stock.sr_temp_cap[1] = read_rel<i32>(base, rva::kSrTempCap[1]);
    if (m != Mode::Off) {
      g_was_active_mode.store(true, std::memory_order_release);
      apply_all(base, m, p, true);
    }
  }
  return ret;
}

u64 __fastcall hook_sr_destroy(u64 a1, u64 a2, u64 a3, u64 a4) {
  const uptr base = g_base.load(std::memory_order_acquire);
  if (base != 0) {
    std::lock_guard lock(g_mu);
    int cleared = 0;
    for (usize i = 0; i < 3; ++i) {
      const u64 a = read_rel<u64>(base, rva::kSrTileBufA + i * sizeof(u64));
      const u64 b = read_rel<u64>(base, rva::kSrTileBufB + i * sizeof(u64));
      if (a != 0 && a == b) {
        write_rel<u64>(base, rva::kSrTileBufA + i * sizeof(u64), 0);
        ++cleared;
      }
      const u64 va = read_rel<u64>(base, rva::kSrTileViewA + i * sizeof(u64));
      const u64 vb = read_rel<u64>(base, rva::kSrTileViewB + i * sizeof(u64));
      if (va != 0 && va == vb) {
        write_rel<u64>(base, rva::kSrTileViewA + i * sizeof(u64), 0);
        ++cleared;
      }
    }
    if (cleared > 0) {
      LARP_LOG(Debug, kModule, "SR_Destroy double-free guard cleared aliased Q3 pointers",
               log_arg("cleared", cleared));
    }
  }
  const uptr orig = g_orig_sr_destroy.load(std::memory_order_acquire);
  return orig != 0 ? reinterpret_cast<u64(__fastcall*)(u64, u64, u64, u64)>(orig)(a1, a2, a3, a4) : 0;
}

std::string detour_why(const detour::Error& e) {
  switch (e.code) {
    case detour::Errc::Length: return std::format("{} bytes invalid length", e.at);
    case detour::Errc::Displacement: return std::format("displacement at {} past entry", e.at);
    case detour::Errc::OtherCode: return std::format("prologue mismatch at {:#x}", e.at);
    case detour::Errc::NoRoom: return std::format("no room for relay near {:#x}", e.at);
    case detour::Errc::Reach: return std::format("{:#x} out of reach", e.at);
    case detour::Errc::Protect: return std::format("page at {:#x} not writable", e.at);
  }
  return "unknown";
}

}  // namespace

bool active() noexcept { return hooks_installed() && mode() != Mode::Off; }
bool hooks_installed() noexcept { return g_hooks_installed.load(std::memory_order_acquire); }
bool is_half_res_sr() noexcept { return g_half_res_sr.load(std::memory_order_acquire); }
Mode mode() noexcept { return static_cast<Mode>(g_mode.load(std::memory_order_acquire)); }
ProbeMode probe_mode() noexcept { return static_cast<ProbeMode>(g_probes.load(std::memory_order_acquire)); }
SrResMode sr_res_mode() noexcept { return static_cast<SrResMode>(g_sr_res.load(std::memory_order_acquire)); }
f32 dist_scale() noexcept { return g_dist_scale.load(std::memory_order_acquire); }
u32 rtgi_batch() noexcept { return g_rtgi_batch.load(std::memory_order_acquire); }

std::string status() {
  if (!hooks_installed()) return "Inactive (build hooks not installed).";
  const Mode m = mode();
  const SrResMode res = sr_res_mode();
  if (m == Mode::Off) {
    if (res == SrResMode::Auto) return "Off (stock title SR/RTGI parameters).";
    return std::format("Off (stock SR/RTGI; SR res {}).", sr_res_label(res));
  }
  return std::format("Q3 {}, SR res {}, {} probes, dist x{:.2f}, batch {}", mode_label(m), sr_res_label(res),
                     probe_label(probe_mode()), dist_scale(), rtgi_batch());
}

void set_mode(Mode m) noexcept {
  g_mode.store(static_cast<u8>(m), std::memory_order_release);
  g_mode_set.store(true, std::memory_order_release);
  g_active.store(hooks_installed() && m != Mode::Off, std::memory_order_release);
  sync_indirect_split(m);
  if (const uptr base = g_base.load(std::memory_order_acquire); base != 0) {
    std::lock_guard lock(g_mu);
    if (m != Mode::Off) g_was_active_mode.store(true, std::memory_order_release);
    patch_q3_table(base, m, probe_mode(), true);
    apply_all(base, m, probe_mode(), false);
  }
}

void set_probe_mode(ProbeMode p) noexcept {
  g_probes.store(static_cast<u8>(p), std::memory_order_release);
  g_probes_set.store(true, std::memory_order_release);
  if (const uptr base = g_base.load(std::memory_order_acquire); base != 0 && mode() != Mode::Off) {
    std::lock_guard lock(g_mu);
    patch_q3_table(base, mode(), p, true);
    apply_all(base, mode(), p, false);
  }
}

void set_sr_res_mode(SrResMode m) noexcept {
  g_sr_res.store(static_cast<u8>(m), std::memory_order_release);
  g_sr_res_set.store(true, std::memory_order_release);
  if (const uptr base = g_base.load(std::memory_order_acquire); base != 0) {
    std::lock_guard lock(g_mu);
    if (mode() != Mode::Off) {
      apply_all(base, mode(), probe_mode(), false);
    } else {
      patch_q3_nan_and_direct_mode(base);
    }
  }
}

void set_dist_scale(f32 scale) noexcept {
  const f32 clamped = std::isfinite(scale) ? std::clamp(scale, 0.5f, 4.0f) : 1.5f;
  g_dist_scale.store(clamped, std::memory_order_release);
  g_dist_scale_set.store(true, std::memory_order_release);
  if (const uptr base = g_base.load(std::memory_order_acquire); base != 0 && mode() != Mode::Off) {
    std::lock_guard lock(g_mu);
    apply_all(base, mode(), probe_mode(), false);
  }
}

void set_rtgi_batch(u32 batch) noexcept {
  const u32 clamped = std::clamp(batch, 1u, 32u);
  g_rtgi_batch.store(clamped, std::memory_order_release);
  g_rtgi_batch_set.store(true, std::memory_order_release);
  if (const uptr base = g_base.load(std::memory_order_acquire); base != 0 && mode() != Mode::Off) {
    std::lock_guard lock(g_mu);
    apply_all(base, mode(), probe_mode(), false);
  }
}

void install(std::string_view blake3_hex, uptr base) {
  if (base == 0 || !game::eq_ignore_ascii_case(blake3_hex, kRetailBuild)) return;
  if (!g_mode_set.load(std::memory_order_acquire)) {
    g_mode.store(static_cast<u8>(parse_mode_env()), std::memory_order_release);
  }
  if (!g_probes_set.load(std::memory_order_acquire)) {
    g_probes.store(static_cast<u8>(parse_probe_env()), std::memory_order_release);
  }
  if (!g_sr_res_set.load(std::memory_order_acquire)) {
    g_sr_res.store(static_cast<u8>(parse_sr_res_env()), std::memory_order_release);
  }
  if (!g_dist_scale_set.load(std::memory_order_acquire)) {
    g_dist_scale.store(parse_dist_scale_env(), std::memory_order_release);
  }
  if (!g_rtgi_batch_set.load(std::memory_order_acquire)) {
    g_rtgi_batch.store(parse_rtgi_batch_env(), std::memory_order_release);
  }
  const Mode m = mode();
  const ProbeMode probes = probe_mode();
  const SrResMode sr_res = sr_res_mode();
  const f32 dist_scale_val = dist_scale();
  const u32 rtgi_batch_val = rtgi_batch();

  g_base.store(base, std::memory_order_release);
  sync_indirect_split(m);

  {
    std::lock_guard lock(g_mu);
    capture_stock(base);
    sync_sr_half_res(read_rel<u8>(base, rva::kSrUpscaleMode) != 0u);
    if (m != Mode::Off) {
      g_was_active_mode.store(true, std::memory_order_release);
      patch_q3_table(base, m, probes, true);
      apply_all(base, m, probes, false);
    } else if (sr_res != SrResMode::Auto) {
      patch_q3_nan_and_direct_mode(base);
    }
  }

  constexpr std::array<u8, 6> kPrologueFrameUpdate = {0x56, 0x53, 0x48, 0x83, 0xEC, 0x28};
  constexpr std::array<u8, 7> kPrologueInitReset = {0x55, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55};
  constexpr std::array<u8, 6> kPrologueDestroy = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55};

  usize hooked = 0;
  if (const auto r = detour::detour(base + rva::kFnSrFrameUpdate, kPrologueFrameUpdate, {},
                                    reinterpret_cast<uptr>(&hook_sr_frame_update), g_orig_sr_frame_update);
      r) {
    ++hooked;
  } else {
    LARP_LOG(Warn, kModule, "rt-ultra: sr_frame_update detour skipped", log_arg("why", detour_why(r.error())));
  }
  if (const auto r = detour::detour(base + rva::kFnSrInitReset, kPrologueInitReset, {},
                                    reinterpret_cast<uptr>(&hook_sr_init_reset), g_orig_sr_init_reset);
      r) {
    ++hooked;
  } else {
    LARP_LOG(Warn, kModule, "rt-ultra: sr_init_reset detour skipped", log_arg("why", detour_why(r.error())));
  }
  if (const auto r = detour::detour(base + rva::kFnSrDestroy, kPrologueDestroy, {},
                                    reinterpret_cast<uptr>(&hook_sr_destroy), g_orig_sr_destroy);
      r) {
    ++hooked;
  } else {
    LARP_LOG(Warn, kModule, "rt-ultra: sr_destroy detour skipped", log_arg("why", detour_why(r.error())));
  }

  g_hooks_installed.store(hooked > 0, std::memory_order_release);
  g_active.store(hooked > 0 && m != Mode::Off, std::memory_order_release);
  say("rt-ultra       SR {}, SR res {}, RTGI probes {}, dist x{:.2f}, RTGI batch {} ({}/3 hooks)", mode_label(m),
      sr_res_label(sr_res), probe_label(probes), dist_scale_val, rtgi_batch_val, hooked);
}

}  // namespace larp::app::rt_ultra
