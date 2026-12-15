// The display planes of a present (planes.rs): the Rust's test of the
// viewport that keeps the aspect, the exposure asked for and its status, and
// what a plane's draw is given.
#include <bit>
#include <cmath>
#include <optional>
#include <string>

#include "check.h"
#include "larp/gpu/planes.h"
#include "larp/gpu/present_hooks.h"

using namespace larp;
namespace pn = larp::gpu::planes;
namespace pd = larp::gpu::planes::detail;

TEST(gpu_planes_aspect_viewport_matches_16_9_and_letterboxes_16_10_and_21_9) {
  CHECK(!pd::aspect_viewport_for({3840, 2160}, {1920, 1080}));
  CHECK(!pd::aspect_viewport_for({3840, 2160}, {2560, 1440}));
  // 1920x1200 (16:10): bars above and below, the picture shown 1920x1080.
  const auto vp = pd::aspect_viewport_for({3840, 2160}, {1920, 1200});
  REQUIRE(vp.has_value());
  CHECK(vp->top_left_x == 0.0f);
  CHECK(std::fabs(vp->height - 1944.0f) < 0.5f);
  CHECK(std::fabs(vp->top_left_y - 108.0f) < 0.5f);
  // 3440x1440 (21:9): bars left and right, the picture shown 2560x1440.
  const auto uw = pd::aspect_viewport_for({3840, 2160}, {3440, 1440});
  REQUIRE(uw.has_value());
  CHECK(uw->top_left_y == 0.0f);
  CHECK(std::fabs(uw->width - 2857.67f) < 1.0f);
  // Nothing of no size.
  CHECK(!pd::aspect_viewport_for({0, 2160}, {1920, 1200}));
  CHECK(!pd::aspect_viewport_for({3840, 2160}, {1920, 0}));
}

TEST(gpu_planes_exposure) {
  pn::ask_exposure(0.0);
  CHECK(!pn::exposure_active());
  CHECK(pn::exposure_status().empty());
  pn::ask_exposure(5.0);
  CHECK(pn::exposure_ev() == 2.0f);
  pn::ask_exposure(-1e300);
  CHECK(pn::exposure_ev() == -2.0f);
  pn::ask_exposure(std::nan(""));
  CHECK(pn::exposure_ev() == 0.0f);
  pn::ask_exposure(0.00005);
  CHECK(!pn::exposure_active());
  pn::ask_exposure(1.0);
  CHECK(pn::exposure_active());
  CHECK(pn::exposure_status() == "Active: +1.00 EV (2.00x linear brightness).");
  pn::ask_exposure(-0.5);
  CHECK(pn::exposure_status() == "Active: -0.50 EV (0.71x linear brightness).");
  // The text is the selected language's where there is one.
  gpu::present::PresentHooks hooks;
  hooks.i18n_lookup = [](std::string_view key) -> std::string_view {
    return key == "status.exposure_active" ? "{1}x ({0} EV) {2} {x}" : "";
  };
  gpu::present::set_present_hooks(hooks);
  CHECK(pn::exposure_status() == "0.71x (-0.50 EV) {2} {x}");
  gpu::present::set_present_hooks({});
  pn::ask_exposure(0.0);
}

TEST(gpu_planes_draw_parameters) {
  const u32 one = std::bit_cast<u32>(1.0f);
  const u32 white = std::bit_cast<u32>(150.0f);
  // The base plane, SDR, no exposure: the whole target, nothing cleared.
  auto d = pd::drawn({1920, 1080}, false, false, 0.0f, 150.0f, std::nullopt, false, 0, 0);
  CHECK(d.constants == (std::array<u32, 3>{one, white, 0}));
  CHECK(d.viewport == (pn::Viewport{0.0f, 0.0f, 1920.0f, 1080.0f, 0.0f, 1.0f}));
  CHECK(!d.clear);
  // The base plane under HDR with one stop more: flag 1, the factor 2.
  d = pd::drawn({1920, 1080}, false, true, 1.0f, 150.0f, std::nullopt, false, 0, 0);
  CHECK(d.constants == (std::array<u32, 3>{std::bit_cast<u32>(2.0f), white, 1}));
  // A blended plane takes no exposure; over HDR10 it is flag 2.
  d = pd::drawn({1920, 1080}, true, true, 1.0f, 150.0f, std::nullopt, false, 0, 0);
  CHECK(d.constants == (std::array<u32, 3>{one, white, 2}));
  // UI capture adds bit 4 for Streamline UI color+alpha coverage preservation.
  d = pd::drawn({1920, 1080}, true, true, 1.0f, 150.0f, std::nullopt, false, 0, 0, std::nullopt, true);
  CHECK(d.constants == (std::array<u32, 3>{one, white, 6}));
  d = pd::drawn({1920, 1080}, true, false, 1.0f, 150.0f, std::nullopt, false, 0, 0, std::nullopt, true);
  CHECK(d.constants == (std::array<u32, 3>{one, white, 4}));
  // Bars: the base plane clears the target first, a blended one does not.
  const auto window = pd::aspect_viewport_for({3840, 2160}, {1920, 1200});
  CHECK(pd::drawn({3840, 2160}, false, false, 0.0f, 150.0f, window, false, 0, 0).clear);
  d = pd::drawn({3840, 2160}, true, false, 0.0f, 150.0f, window, false, 0, 0);
  CHECK(!d.clear && d.viewport == *window);
  // A 16:9 interface over a native ultrawide output stays 16:9, centred.
  d = pd::drawn({3440, 1440}, true, false, 0.0f, 150.0f, std::nullopt, true, 1920, 1080);
  CHECK(d.viewport.width == 2560.0f && d.viewport.top_left_x == 440.0f);
  // One of the output's own shape, and a base plane, are stretched over all of it.
  d = pd::drawn({3440, 1440}, true, false, 0.0f, 150.0f, std::nullopt, true, 3440, 1440);
  CHECK(d.viewport.width == 3440.0f && d.viewport.top_left_x == 0.0f);
  d = pd::drawn({3440, 1440}, false, false, 0.0f, 150.0f, std::nullopt, true, 1920, 1080);
  CHECK(d.viewport.width == 3440.0f);
}

TEST(gpu_planes_32_9_centres_the_legacy_interface_only_once) {
  // Default composition centers the authored 16:9 plane, preserving the scene's full width.
  constexpr std::array<u32, 2> size{5120, 1440};
  const auto overlay = pd::drawn(size, true, false, 0.0f, 150.0f, std::nullopt, true, 3840, 2160);
  CHECK(overlay.viewport == (pn::Viewport{1280, 0, 2560, 1440, 0, 1}));
  const auto scene = pd::drawn(size, false, false, 0.0f, 150.0f, std::nullopt, true, 3840, 2160);
  CHECK(scene.viewport == (pn::Viewport{0, 0, 5120, 1440, 0, 1}));
  // Explicit radar layout centers other draws inside the legacy plane, so the final blend stays full-width.
  const auto adjusted = pd::drawn(size, true, false, 0.0f, 150.0f, std::nullopt, true, 3840, 2160, 28u);
  CHECK(adjusted.viewport == scene.viewport);
  const pn::Viewport full{0, 0, 3840, 2160, 0, 1};
  const auto ui = gpu::hud_layout::detail::viewport_on(full, false, {5120, 1440}, true, 0.75f);
  const auto radar = gpu::hud_layout::detail::viewport_on(full, true, {5120, 1440}, true, 0.75f);
  CHECK(ui && *ui == (pn::Viewport{960, 0, 1920, 2160, 0, 1}));
  CHECK(radar && *radar == (pn::Viewport{0, 540, 1440, 1620, 0, 1}));
}

TEST(gpu_planes_radar_layout_leaves_other_16_9_overlays_centered) {
  // Format 29 also samples as 28. Only the original resource format
  // identifies the target eligible for layout during drawing.
  constexpr std::array<u32, 2> wide{5120, 1440};
  const pn::Viewport center{1280, 0, 2560, 1440, 0, 1};
  const auto hd = pd::drawn(wide, true, false, 0.0f, 150.0f, std::nullopt, true, 1920, 1080, 28u);
  const auto srgb = pd::drawn(wide, true, true, 0.0f, 150.0f, std::nullopt, true, 3840, 2160, 29u);
  CHECK(hd.viewport == center && !hd.clear);
  CHECK(srgb.viewport == center && !srgb.clear && srgb.constants[2] == 2);
  const auto native = pd::drawn(wide, true, false, 0.0f, 150.0f, std::nullopt, true, 5120, 1440, 28u);
  CHECK(native.viewport == (pn::Viewport{0, 0, 5120, 1440, 0, 1}));
  const auto mid = pd::drawn({3440, 1440}, true, false, 0.0f, 150.0f, std::nullopt, true, 1920, 1080, 28u);
  CHECK(mid.viewport == (pn::Viewport{440, 0, 2560, 1440, 0, 1}));
  const auto window = pd::aspect_viewport_for(wide, {2560, 1440});
  REQUIRE(window.has_value());
  const auto smaller = pd::drawn(wide, true, false, 0.0f, 150.0f, window, true, 1920, 1080, 28u);
  CHECK(smaller.viewport == (pn::Viewport{1280, 360, 2560, 720, 0, 1}) && !smaller.clear);
  const auto base = pd::drawn({2560, 1440}, true, false, 0.0f, 150.0f, std::nullopt, false, 1920, 1080);
  CHECK(base.viewport == (pn::Viewport{0, 0, 2560, 1440, 0, 1}));
}

TEST(gpu_planes_source_and_templates) {
  const std::string_view source = pd::source();
  CHECK(source.starts_with("\nTexture2D<float4> plane : register(t0);"));
  CHECK(source.ends_with("    return col;\n}\n"));
  CHECK(source.find("Corner corner(uint i : SV_VertexID)") != std::string_view::npos);
  CHECK(source.find("float4 texel(Corner c) : SV_Target") != std::string_view::npos);
  CHECK(source.find("col.rgb / a") != std::string_view::npos);
  CHECK(source.find("max_rgb") != std::string_view::npos);
  CHECK(source.find("linear_to_pq(lin2020 * paper_white_nits)") != std::string_view::npos);
  CHECK(source.find("(a > 1e-4) ? (pq * a) : pq") != std::string_view::npos);
  CHECK(source.find("(flags & 4u)") != std::string_view::npos);
  CHECK(source.find("saturate(max_rgb)") != std::string_view::npos);
  const std::string_view args[] = {"a", "bc"};
  CHECK(gpu::present::format_template("{0}-{1}-{0}", args) == "a-bc-a");
  CHECK(gpu::present::format_template("{2} {} {x} {1", args) == "{2} {} {x} {1");
  CHECK(gpu::present::format_template("no braces", args) == "no braces");
  CHECK(gpu::present::format_template("{+1}{01}{ 1}", args) == "bcbc{ 1}");
}
