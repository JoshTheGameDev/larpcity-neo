// The small leaves the release added: output_mode.rs, hdr.rs, hud_layout.rs,
// tdr.rs, nvapi.rs, dof.rs and submitzones.rs (their unit tests, and the
// zones' names).
#include <cmath>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "check.h"
#include "larp/gpu/dof.h"
#include "larp/gpu/hdr.h"
#include "larp/gpu/hud_layout.h"
#include "larp/gpu/nvapi.h"
#include "larp/gpu/output_mode.h"
#include "larp/gpu/submitzones.h"
#include "larp/gpu/tdr.h"

using namespace larp;
namespace om = larp::gpu::output_mode;
namespace hdr = larp::gpu::hdr;
namespace hud = larp::gpu::hud_layout;
namespace tdr = larp::gpu::tdr;
namespace nv = larp::gpu::nvapi;
namespace dof = larp::gpu::dof;
namespace sz = larp::gpu::submitzones;

TEST(gpu_output_mode_menus_gameplay_and_hud_toggles_do_not_resize_an_explicit_output) {
  const om::Size hd{1920, 1080};
  const om::Size uhd{3840, 2160};
  const std::vector<om::Size> none;
  const std::vector<om::Size> one{uhd};
  for (const om::Size output : {hd, om::Size{2560, 1440}, uhd}) {
    CHECK((om::detail::resolve(output, std::nullopt, uhd, none) == output));
    CHECK((om::detail::resolve(output, std::nullopt, hd, one) == output));
    CHECK((om::detail::resolve(output, std::nullopt, hd, none) == output));
  }
}

TEST(gpu_output_mode_without_a_mode_the_title_still_sizes_the_display_with_all_its_planes) {
  const auto resolve = [](om::Size scene, std::vector<om::Size> planes, std::optional<om::Size> cap = std::nullopt,
                          std::optional<om::Size> selected = std::nullopt) {
    return om::detail::resolve(selected, cap, scene, planes);
  };
  CHECK((resolve({1280, 720}, {}) == om::Size(1280, 720)));
  CHECK((resolve({1920, 1080}, {{3840, 2160}}) == om::Size(3840, 2160)));
  CHECK((resolve({1920, 1200}, {{2560, 1080}}) == om::Size(2560, 1200)));
  // The smaller console's default cap keeps a 4K UI plane from inflating the
  // swap chain, and leaves an explicit mode alone.
  const om::Size cap{1920, 1080};
  CHECK((resolve({1920, 1080}, {{3840, 2160}}, cap) == om::Size(1920, 1080)));
  CHECK((resolve({1280, 720}, {}, cap) == om::Size(1280, 720)));
  CHECK((resolve({2560, 1440}, {{3840, 2160}}, cap, om::Size{2560, 1440}) == om::Size(2560, 1440)));
}

TEST(gpu_hdr_is_asked_for_by_1_with_spaces_around_it) {
  // `set LARP_HDR=1 && larp.exe ...` in cmd leaves `1 `.
  for (const char* v : {"1", "1 ", " 1", "\t1\r\n"}) CHECK(hdr::asked_on(v));
  for (const char* v : {"", "0", " 0 ", "10", "on"}) CHECK(!hdr::asked_on(v));
}

TEST(gpu_hdr_numbers_are_read_as_the_rust_reads_them) {
  using hdr::detail::parse_f32;
  CHECK((parse_f32("150") == 150.0f && parse_f32("+1.5") == 1.5f && parse_f32("-.5") == -0.5f));
  CHECK((parse_f32("5.") == 5.0f && parse_f32("1e2") == 100.0f && parse_f32("1E-2") == 0.01f));
  CHECK((parse_f32("inf") == std::numeric_limits<f32>::infinity()));
  CHECK((parse_f32("-Infinity") == -std::numeric_limits<f32>::infinity()));
  CHECK((parse_f32("NaN") && std::isnan(*parse_f32("NaN"))));
  CHECK((parse_f32("1e39") == std::numeric_limits<f32>::infinity() && parse_f32("1e-50") == 0.0f));
  CHECK((parse_f32("-1e-50") && std::signbit(*parse_f32("-1e-50"))));
  for (const char* bad : {"", ".", "+", "e5", "1e", "1e+", " 1", "1 ", "0x10", "1_0", "infi", "nan(1)", "1.5f", "--1"})
    CHECK((!parse_f32(bad)));
  // Paper white: 80 to 500, 150 where nothing or no finite number is said.
  using hdr::detail::paper_white_of;
  CHECK((paper_white_of(std::nullopt) == 150.0f && paper_white_of("") == 150.0f && paper_white_of("abc") == 150.0f));
  CHECK((paper_white_of(" 200 ") == 200.0f && paper_white_of("10") == 80.0f && paper_white_of("9000") == 500.0f));
  CHECK((paper_white_of("inf") == 150.0f && paper_white_of("nan") == 150.0f));
  // The display's luminances: defaults for what the output does not report,
  // the maximum the variable names (200 to 10,000) over the output's.
  using hdr::detail::luminance;
  CHECK(((luminance(0.0f, 0.0f, 0.0f, std::nullopt) == std::array<f32, 3>{0.001f, 1000.0f, 1000.0f})));
  CHECK(((luminance(0.05f, 1499.0f, 800.0f, std::nullopt) == std::array<f32, 3>{0.05f, 1499.0f, 800.0f})));
  CHECK(((luminance(0.05f, 1499.0f, 800.0f, "600") == std::array<f32, 3>{0.05f, 600.0f, 600.0f})));
  CHECK(((luminance(0.05f, 1499.0f, 800.0f, " 100 ") == std::array<f32, 3>{0.05f, 200.0f, 200.0f})));
  CHECK(((luminance(0.05f, 1499.0f, 800.0f, "1e9") == std::array<f32, 3>{0.05f, 10000.0f, 800.0f})));
  CHECK(((luminance(0.05f, 1499.0f, 800.0f, "many") == std::array<f32, 3>{0.05f, 1499.0f, 800.0f})));
}

// cmd keeps the space in `set LARP_EXPERIMENTAL_VIRTUAL_HUD=1 && larp ...`.
TEST(gpu_hud_layout_the_virtual_hud_switch_ignores_surrounding_whitespace) {
  for (const char* on : {"1", "1 ", " 1", "1\r\n"}) CHECK(hud::detail::virtual_hud_said(on));
  for (const char* off : {"0", "", " ", "10", "on"}) CHECK(!hud::detail::virtual_hud_said(off));
  CHECK((!hud::detail::virtual_hud_said(std::nullopt)));
}

TEST(gpu_hud_layout_virtual_dimensions_preserve_layout_across_aspects_and_scales) {
  using Pair = std::pair<u32, u32>;
  CHECK((hud::virtual_size({3440, 1440}, false, 1.0f) == Pair(3840, 2160)));
  CHECK((hud::virtual_size({3440, 1440}, true, 1.0f) == Pair(5160, 2160)));
  CHECK((hud::virtual_size({3440, 1440}, true, 0.75f) == Pair(6880, 2880)));
  CHECK((hud::virtual_size({5120, 1440}, true, 1.0f) == Pair(7680, 2160)));
  CHECK((hud::virtual_size({2560, 1440}, true, 1.0f) == Pair(3840, 2160)));
  CHECK((!hud::virtual_size({0, 1440}, true, 1.0f)));
  CHECK((!hud::virtual_size({3440, 1440}, true, std::numeric_limits<f32>::quiet_NaN())));
  CHECK((!hud::virtual_size({16384, 360}, true, 0.5f)));
}

TEST(gpu_hud_layout_the_asked_placement_and_scale_are_kept_and_place_the_viewport) {
  CHECK((hud::detail::scale_of(1.0) == 1.0f && hud::detail::scale_of(0.1) == 0.5f && hud::detail::scale_of(7.0) == 1.5f));
  CHECK((hud::detail::scale_of(std::numeric_limits<f64>::quiet_NaN()) == 1.0f));
  CHECK((hud::detail::scale_of(std::numeric_limits<f64>::infinity()) == 1.0f));
  hud::ask_placement(1.0);
  CHECK((hud::selected_edges()));
  hud::ask_scale(0.75);
  CHECK((hud::selected_virtual_size({3440, 1440}) == std::pair<u32, u32>(6880, 2880)));
  hud::ask_placement(0.0);
  hud::ask_scale(1.0);
  CHECK((!hud::selected_edges()));
  CHECK((hud::selected_virtual_size({3440, 1440}) == std::pair<u32, u32>(3840, 2160)));
  // With the title's own layout asked for, nothing is active.
  const hud::Viewport original{1.0f, 2.0f, 3.0f, 4.0f, 0.0f, 1.0f};
  CHECK((!hud::active() && !hud::viewport(original, true)));
  // The stage a live layout runs on.
  CHECK((!hud::live() && !hud::active_virtual_size()));
  hud::set_active_virtual_size({5160, 2160});
  CHECK((hud::active_virtual_size() == std::pair<u32, u32>(5160, 2160)));
  hud::set_active_virtual_size({0, 0});
  // On a 21:9 output: the interface stays on the centred 16:9 stage, the
  // minimap goes to the left edge at its scale; the depths are the title's.
  const auto ui = hud::detail::viewport_on(original, false, {3440, 1440}, true, 0.75f);
  REQUIRE(ui.has_value());
  const f32 ratio = (1440.0f * 3840.0f) / (3440.0f * 2160.0f);
  CHECK((ui->top_left_x == 1920.0f * (1.0f - ratio) && ui->top_left_y == 0.0f));
  CHECK((ui->width == 3840.0f * ratio * 1.0f && ui->height == 2160.0f));
  CHECK((ui->min_depth == 0.0f && ui->max_depth == 1.0f));
  const auto map = hud::detail::viewport_on(original, true, {3440, 1440}, true, 0.75f);
  REQUIRE(map.has_value());
  CHECK((map->top_left_x == 0.0f && map->top_left_y == 2160.0f * 0.25f));
  CHECK((map->width == 3840.0f * ratio * 0.75f && map->height == 2160.0f * 0.75f));
  CHECK((!hud::detail::viewport_on(original, true, {0, 1440}, true, 0.75f)));
}

TEST(gpu_tdr_off_and_bugcheck_warn_and_recovery_does_not) {
  const auto level = [](std::optional<u32> l) {
    tdr::Tdr t;
    t.level = l;
    return t;
  };
  const char* const off = level(0).warning();
  const char* const bugcheck = level(1).warning();
  REQUIRE(off != nullptr && bugcheck != nullptr);
  CHECK((std::string_view(off).find("freezes") != std::string_view::npos));
  CHECK((std::string_view(bugcheck).find("blue screen") != std::string_view::npos));
  for (const std::optional<u32> l : {std::optional<u32>(), std::optional<u32>(2u), std::optional<u32>(3u)})
    CHECK((level(l).warning() == nullptr));
  // A delay alone does not warn.
  tdr::Tdr slow;
  slow.level = 3;
  slow.delay = 60;
  slow.ddi_delay = 60;
  CHECK((slow.warning() == nullptr));
  // A missing value reads as the default.
  CHECK((!tdr::detail::dword(L"LarpTestNoSuchValue")));
  CHECK((tdr::detail::shown(std::nullopt) == "default" && tdr::detail::shown(60) == "60"));
  // The read and its line do not fail whatever the registry holds.
  const tdr::Tdr now = tdr::Tdr::read();
  CHECK((now == tdr::Tdr::read()));
  tdr::log();
}

TEST(gpu_nvapi_heap_sizes_switch_words_and_the_expanded_bar) {
  static_assert(sizeof(nv::detail::NvHeapParams) == 8 && nv::detail::kNvHeapParamsVer1 == 0x0001'0008);
  CHECK((!nv::has_expanded_bar(0) && !nv::has_expanded_bar(u64{200} << 20) && !nv::has_expanded_bar(u64{256} << 20)));
  CHECK((nv::has_expanded_bar((u64{256} << 20) + 1) && nv::has_expanded_bar(u64{16} << 30)));
  const u64 align = 65536;
  using nv::detail::heap_size_bytes;
  CHECK((heap_size_bytes(0) == align && heap_size_bytes(1) == align && heap_size_bytes(4096) == align));
  CHECK((heap_size_bytes(align) == align && heap_size_bytes(align + 1) == 2 * align));
  CHECK((!heap_size_bytes(~u64{0})));
  using nv::detail::parse_env_bool;
  CHECK((parse_env_bool("1") == true && parse_env_bool("on") == true));
  CHECK((parse_env_bool("0") == false && parse_env_bool("off") == false));
  CHECK((!parse_env_bool("") && !parse_env_bool("maybe") && parse_env_bool(" YES\r\n") == true));
  // The menu's line: what the probe noted, else whether it is asked for.
  CHECK((nv::detail::status_of(std::nullopt, false) == "off (default)"));
  CHECK((nv::detail::status_of(std::nullopt, true) == "enabled (awaiting GPU probe)"));
  CHECK((nv::detail::status_of(std::string("probed"), false) == "probed"));
}

TEST(gpu_dof_every_program_is_listed_once_by_a_hash_the_layer_prints) {
  const auto programs = dof::programs();
  CHECK((programs.size() == 36));
  for (usize i = 0; i < programs.size(); ++i) {
    const dof::Program& p = programs[i];
    bool hex = p.hash.size() == 16;
    for (const char c : p.hash) hex = hex && ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
    CHECK((hex));
    bool twice = false;
    for (usize k = 0; k < i; ++k) twice = twice || programs[k].hash == p.hash || programs[k].name == p.name;
    CHECK((!twice));
    CHECK((dof::program(p.hash) == &p));
    // The stage is the one the title's name begins with.
    const bool compute = p.name.starts_with("CS_");
    CHECK((compute || p.name.starts_with("PS_")));
    CHECK((p.stage == (compute ? "compute" : "pixel")));
  }
}

// The stand-ins exist for the compute form alone, one each, beside one
// composite: what a switch would put in whose place.
TEST(gpu_dof_the_compute_form_has_one_composite_and_the_titles_two_stand_ins) {
  const auto of = [](dof::Role role) {
    std::vector<std::string_view> hashes;
    for (const dof::Program& p : dof::programs())
      if (p.role == role && p.stage == "compute") hashes.push_back(p.hash);
    return hashes;
  };
  CHECK((of(dof::Role::Composite) == std::vector<std::string_view>{"8bdf68156179f2a0"}));
  CHECK((of(dof::Role::SkipComposite) == std::vector<std::string_view>{"0e0a8a266fe79a4a"}));
  CHECK((of(dof::Role::SkipPrefilter) == std::vector<std::string_view>{"3e899614f7e93280"}));
  for (const dof::Program& p : dof::programs())
    if (p.role == dof::Role::SkipComposite || p.role == dof::Role::SkipPrefilter) CHECK(p.stage == "compute");
  // The picture's own composite shares a name with the effect's and is not
  // one of its passes; nor is any program the layer replaces.
  CHECK((dof::program("7c649c422f6208e4") == nullptr && dof::program("a1bf269d5b19f025") == nullptr));
  CHECK((dof::program("8BDF68156179F2A0") == nullptr && dof::program("") == nullptr));

  dof::set_skip(false);
  CHECK(!dof::skip_enabled());
  CHECK(!dof::skip_program("456f02b52910aabc"));
  dof::set_skip(true);
  CHECK(dof::skip_enabled());
  CHECK(dof::skip_program("456f02b52910aabc"));
  CHECK(dof::skip_program("71a05a51672e23a0"));
  CHECK(dof::skip_program("625d0224090f4914"));
  CHECK(dof::skip_program("317f9d22d946ff2e"));
  CHECK(dof::skip_program("2d4c9dc7640457e3"));
  CHECK(!dof::skip_program("8bdf68156179f2a0"));
  CHECK(!dof::skip_program("fc1d3a0b71275bae"));
  CHECK(!dof::skip_program("83d6b67393c1aa6d"));
  CHECK(!dof::skip_program("2bfdc19dc1f25b3a"));
  dof::set_skip(false);
}

TEST(gpu_submitzones_places_are_named_and_guards_nest_with_no_profiler) {
  CHECK((std::string_view(sz::name(sz::Place::Lock)) == "submit: the submission lock"));
  CHECK((std::string_view(sz::name(sz::Place::Steps)) == "submit: steps (copies, refreshes, fills)"));
  CHECK((std::string_view(sz::name(sz::Place::Most)) == "execute_late: the wait under 256 lists"));
  CHECK((std::string_view(sz::name(sz::Place::Present)) == "the title's present"));
  CHECK((std::string_view(sz::name(sz::Place::FrameWait)) == "frame event wait"));
  CHECK((std::string_view(sz::name(sz::Kind::Landings)) == "wait: landings or the card"));
  CHECK((std::string_view(sz::name(sz::Kind::Host)) == "host call"));
  // Every place has a name of its own.
  std::vector<std::string_view> names;
  for (u8 p = 0; p <= static_cast<u8>(sz::Place::FrameWait); ++p) {
    const std::string_view n = sz::name(static_cast<sz::Place>(p));
    bool seen = false;
    for (const auto& other : names) seen = seen || other == n;
    CHECK((!n.empty() && !seen));
    names.push_back(n);
  }
  CHECK((names.size() == 26));
  // A submission inside a place, stages inside it, a host call inside a
  // stage: nothing is open where no profiler is the build's client.
  {
    const sz::Opened queue = sz::enter(sz::Place::Queue);
    {
      const sz::Opened submission = sz::submission();
      sz::to(sz::Place::Plan);
      {
        const sz::Zone wait = sz::within(sz::Kind::Landings);
        if constexpr (!sz::kOn) {
          CHECK(!wait.open());
        }
      }
      sz::to(sz::Place::Execute);
      CHECK((sz::host([] { return 7; }) == 7));
    }
    sz::to(sz::Place::Land);
  }
}
