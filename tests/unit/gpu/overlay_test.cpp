// The overlay (overlay.rs and overlay/): the Rust's tests of a panel's fit,
// of the frame lows and of the small panel's 1% low, and the port's own of
// the drawing, the encodings, the settings and what each place shows.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "check.h"
#include "larp/gpu/overlay.h"
#include "larp/gpu/overlay_perf.h"

// A condition with commas of its own.
#define CHK(...) CHECK((__VA_ARGS__))

using namespace larp;
namespace ov = larp::gpu::overlay;
namespace od = larp::gpu::overlay::detail;
namespace pf = larp::gpu::overlay::perf;
namespace pl = larp::gpu::overlay::panels;

namespace {

ov::Row row(std::initializer_list<std::pair<int, const char*>> spans) {
  ov::Row r;
  for (const auto& [column, text] : spans) r.spans.push_back(ov::Span{static_cast<u16>(column), text, ov::Tone::Text});
  return r;
}

std::vector<u16> columns(const ov::Row& r) {
  std::vector<u16> out;
  for (const ov::Span& s : r.spans) out.push_back(s.column);
  return out;
}

}  // namespace

TEST(gpu_overlay_a_panel_whose_labels_fit_keeps_its_width) {
  const ov::Panel panel = ov::Panel{30, {row({{0, "named by no pool"}, {24, "504 MB"}})}}.fit(0);
  CHK(panel.columns == 30);
  CHK(columns(panel.rows[0]) == std::vector<u16>({0, 24}));
}

TEST(gpu_overlay_a_long_label_widens_the_panel_and_moves_its_value_out) {
  const ov::Panel panel = ov::Panel{30,
                                    {row({{0, "n\xC3\xA3o nomeada por nenhum pool"}, {24, "504 MB"}}),
                                     row({{0, "RAM"}, {24, "6.3 GB"}})}}
                              .fit(0);
  // 27 columns of label, two clear, six of value.
  CHK(panel.columns == 35);
  CHK(columns(panel.rows[0]) == std::vector<u16>({0, 29}));
  CHK(columns(panel.rows[1]) == std::vector<u16>({0, 29}));
}

TEST(gpu_overlay_a_title_past_the_edge_widens_the_panel) {
  const ov::Panel panel = ov::Panel{40, {row({{0, "Carregando cache de pipelines"}, {27, "46016 / 84251"}})}}.fit(0);
  CHK(panel.columns == 44);
  CHK(columns(panel.rows[0]) == std::vector<u16>({0, 31}));
}

TEST(gpu_overlay_the_width_does_not_fall_under_the_least_asked) {
  const ov::Panel panel = ov::Panel{30, {row({{0, "RAM"}, {24, "6.3 GB"}})}}.fit(33);
  CHK(panel.columns == 33);
  CHK(columns(panel.rows[0]) == std::vector<u16>({0, 27}));
}

TEST(gpu_overlay_a_head_rows_large_figure_counts_twice) {
  ov::Row head;
  head.band.kind = ov::Band::Head;
  head.spans = {ov::Span{0, "144", ov::Tone::Heading}, ov::Span{7, "(288)", ov::Tone::Text},
                ov::Span{13, "fps", ov::Tone::Dim}, ov::Span{23, "6.9 ms", ov::Tone::Value}};
  const ov::Panel panel = ov::Panel{29, {head}}.fit(0);
  CHK(panel.columns == 29);
}

TEST(gpu_overlay_frame_lows_match_the_sorted_tail_across_cutoffs_and_ties) {
  for (const usize n : {usize{0}, usize{99}, usize{100}, usize{101}, usize{200}, usize{999}, usize{1000}, usize{1001},
                        usize{3600}}) {
    std::vector<f32> times;
    for (usize i = 0; i < n; ++i) times.push_back(static_cast<f32>(i * 37 % 53 + 5));
    const auto got = pf::frame_lows(times);
    if (n < 100) {
      CHK(!got);
      continue;
    }
    std::ranges::sort(times, std::greater<>());
    const auto mean = [&](usize k) {
      f32 sum = 0.0f;
      for (usize i = 0; i < k; ++i) sum += times[i];
      return sum / static_cast<f32>(k);
    };
    REQUIRE(got.has_value());
    CHK((*got)[0] == mean((n + 99) / 100));
    CHK((*got)[1] == mean((n + 999) / 1000));
    CHK((*got)[2] == times[0]);
  }
}

// The 1 % low is shown from 100 frames and includes the whole slow tail.
TEST(gpu_overlay_low_needs_enough_frames) {
  const auto with = [](usize n) { return std::vector<f32>(n, 10.0f); };
  const pf::detail::Generation none;
  CHK(!pf::detail::snapshot_of(0, 0, 1.0, with(0), none, 1080).counted);
  CHK(!pf::detail::snapshot_of(0, 0, 1.0, with(1), none, 1080).counted);
  CHK(!pf::detail::snapshot_of(0, 0, 1.0, with(99), none, 1080).counted);
  CHK(pf::detail::snapshot_of(0, 0, 1.0, with(100), none, 1080).counted);
  std::vector<f32> minute = with(200);
  minute[0] = 90.0f;
  CHK(pf::detail::snapshot_of(0, 0, 2.0, minute, none, 1080).low1_fps == 20.0);
}

TEST(gpu_overlay_glyphs_widths_and_sizes) {
  CHK(od::char_width(U'a') == 1);
  CHK(od::char_width(U'中') == 2);
  CHK(od::display_width("a\xE4\xB8\xAD") == 3);
  // A space is empty, an unknown character a box.
  const od::Glyph space = od::glyph(U' ');
  bool any = false;
  for (const auto& r : space)
    for (const bool b : r) any = any || b;
  CHK(!any);
  const od::Glyph box = od::glyph(U'\x7F');
  CHK(box[0][4] && box[13][5] && !box[0][0] && !box[16][0]);
  ov::Panel panel{10, {row({{0, "ab"}})}};
  CHK(od::size(panel, od::Look::menu(1)) == std::pair<u32, u32>(2 * 20 + 120, 20 + 20 + 26));
  CHK(od::scale(panel, 1920, 1080) == 1);
  CHK(od::scale(panel, 3840, 2160) == 2);
  CHK(od::scale(panel, 100, 100) == 0);
  const od::Picture pic = od::raster(panel, od::Look::menu(2), false);
  CHK(pic.width == 320 && pic.height == 132);
  CHK(pic.pixels.size() == usize{320} * 132);
  // The border, the background and some text.
  CHK(pic.pixels[0] == (std::array<u8, 3>{58, 74, 102}));
  CHK(pic.pixels[usize{10} * 320 + 10] == (std::array<u8, 3>{16, 18, 24}));
  CHK(std::ranges::count(pic.pixels, std::array<u8, 3>{214, 220, 230}) > 0);
}

TEST(gpu_overlay_encodings_and_squeeze) {
  CHK(od::half(1.0f) == 0x3C00);
  CHK(od::half(0.0f) == 0 && od::half(-1.0f) == 0);
  CHK(od::texel_of(28) == od::Texel::Rgba8 && od::texel_of(87) == od::Texel::Bgra8);
  CHK(od::texel_of(24) == od::Texel::Rgb10a2 && od::texel_of(10) == od::Texel::Rgba16f && !od::texel_of(2));
  od::Picture pic{2, 1, {{255, 0, 16}, {1, 2, 3}}, std::nullopt};
  u8 out[16] = {};
  od::encode(pic, od::Texel::Bgra8, out, 8);
  CHK(out[0] == 16 && out[1] == 0 && out[2] == 255 && out[3] == 255 && out[4] == 3);
  od::encode(pic, od::Texel::Rgb10a2, out, 8);
  u32 word = 0;
  std::memcpy(&word, out, 4);
  CHK(word == (1023u | (16u * 1023 / 255) << 20 | 3u << 30));
  od::encode(pic, od::Texel::Rgba16f, out, 16);
  u16 h[4] = {};
  std::memcpy(h, out, 8);
  CHK(h[0] == 0x3C00 && h[1] == 0 && h[3] == 0x3C00);
  // Whole: as it is. Half as wide: the mean of each two.
  od::Picture wide{4, 1, {{0, 0, 0}, {100, 100, 100}, {200, 200, 200}, {200, 200, 200}}, std::nullopt};
  const od::Picture same = od::squeeze(wide, 1.0f, 1.0f);
  CHK(same.width == 4);
  const od::Picture halfw = od::squeeze(wide, 0.5f, 1.0f);
  CHK(halfw.width == 2 && halfw.height == 1);
  CHK(halfw.pixels[0][0] == 50 && halfw.pixels[1][0] == 200);
  CHK(od::squeeze_of(3440, 1440, std::nullopt) == std::pair<u32, u32>(4096, 4096));
  CHK(od::squeeze_of(3840, 2160, std::pair<f32, f32>{2880.0f, 2160.0f}) == std::pair<u32, u32>(3072, 4096));
  CHK(od::corner_scale_of(96, 1080, 1080) == 0.75f);
  CHK(od::corner_scale_of(144, 1080, 2160) == 2.25f);
  CHK(od::corner_scale_of(96, 0, 2160) == 0.75f);
  const auto words = od::blend_words(24, true, 200.0f, {3, 4}, 64, {0, 9});
  CHK(words[0] == 3 && words[1] == 4 && words[2] == 64 && words[3] == 0 && words[4] == 1 && words[5] == 9);
  CHK(words[6] == 1 && words[7] == 0x43480000u);
  CHK(od::blend_words(10, false, 1.0f, {0, 0}, 4, {1, 1})[3] == 1);
  CHK(od::blend_source().find("shade") != std::string_view::npos);
}

TEST(gpu_overlay_places_show_and_hide) {
  od::reset();
  CHK(!ov::shown());
  ov::show(ov::Panel{10, {row({{0, "a"}})}});
  ov::show_in_corner(ov::Panel{12, {}});
  CHK(ov::shown());
  const auto middle = od::at_place(0);
  const auto corner = od::at_place(1);
  REQUIRE(middle && corner && middle->second && corner->second);
  CHK(middle->first == 1 && corner->first == 2);
  CHK(corner->second->columns == 12);
  CHK(!od::at_place(2));
  ov::hide();
  CHK(ov::shown());
  ov::hide_corner();
  CHK(!ov::shown());
  ov::show_at_top(ov::Panel{5, {}});
  CHK(ov::shown() && od::at_place(2)->first == 3);
  ov::hide_top();
  od::reset();
}

TEST(gpu_overlay_panel_settings) {
  CHK(pl::detail::corner_of(" top-right ") == 1 && pl::detail::corner_of("right") == 1);
  CHK(pl::detail::corner_of("bottom-left") == 2 && pl::detail::corner_of("bottom-right") == 3);
  CHK(pl::detail::corner_of("") == 0);
  CHK(pl::detail::opacity_of("70") == 70 && pl::detail::opacity_of("300") == 100 && pl::detail::opacity_of("x") == 50);
  CHK(pl::detail::scale_of("10") == 50 && pl::detail::scale_of("150") == 150 && pl::detail::scale_of("") == 100);
  CHK(pl::detail::off("0") && pl::detail::off(" off") && pl::detail::off("false") && !pl::detail::off("1"));
  CHK(pl::detail::place_at({100, 50}, {1920, 1080}, 16, false, false) == std::pair<u32, u32>(16, 16));
  CHK(pl::detail::place_at({100, 50}, {1920, 1080}, 16, true, true) == std::pair<u32, u32>(1804, 1014));
  CHK(pl::detail::place_at({100, 50}, {90, 60}, 16, true, false) == std::pair<u32, u32>(0, 10));
  pl::detail::reset();
  CHK(pl::set("panel_corner", "bottom-right"));
  CHK(pl::sides() == std::pair(true, true));
  CHK(pl::set("panel_opacity", "25") && pl::opacity() == 0.25f);
  CHK(pl::set("panel_scale", "200") && pl::scale() == 2.0f);
  CHK(pl::set("panel_color", "navy") && pl::background()[0][2] == 58.0f);
  CHK(pl::set("panel_small_detail", "off") && !pl::shows(pl::Part::SmallDetail));
  CHK(pl::set("panel_small_detail", "1") && pl::shows(pl::Part::SmallDetail));
  CHK(!pl::set("panel_other", "1"));
  pl::detail::reset();
}

TEST(gpu_overlay_perf_sizes_and_texts) {
  CHK(pf::size_of(0) == pf::Size::Off && pf::size_of(1) == pf::Size::Small && pf::size_of(2) == pf::Size::Medium);
  CHK(pf::size_of(3) == pf::Size::Off);
  CHK(pf::detail::start_size("") == pf::Size::Off && pf::detail::start_size("OFF") == pf::Size::Off);
  CHK(pf::detail::start_size(" Mini ") == pf::Size::Small && pf::detail::start_size("1") == pf::Size::Medium);
  CHK(pf::detail::rate_and_time(16.7f) == " 60 fps   16.7 ms");
  CHK(pf::detail::rate_and_time(125.0f) == "  8 fps    125 ms");
  CHK(pf::detail::size_text(504ull << 20) == "504 MB");
  CHK(pf::detail::size_text(3ull << 29) == "1.5 GB");
  pf::detail::reset();
  pf::set_size(pf::Size::Medium);
  CHK(pf::size() == pf::Size::Medium);
  pf::key(true);
  pf::key(true);
  CHK(pf::size() == pf::Size::Off);
  pf::key(false);
  pf::set_size(pf::Size::Off);
  CHK(pf::size() == pf::Size::Off);
  pf::detail::reset();
  od::reset();
}

TEST(gpu_overlay_medium_panel) {
  pf::detail::Sample s;
  s.times.assign(120, 10.0f);
  s.times.back() = 40.0f;
  s.minute = s.times;
  s.busy = 87.4f;
  s.copied = 12.0f;
  s.memory.commit = 5ull << 30;
  s.memory.groups = {{{8ull << 30, 6ull << 30, 0, 0}, {16ull << 30, 1ull << 30, 0, 0}}};
  s.memory.pools = {{1, "texture objects", 3ull << 30}, {4, "geometry pieces", 32ull << 20}};
  s.memory.free = 512ull << 20;
  s.memory.total = (3ull << 30) + (544ull << 20);
  s.pipelines = {10, 5, 2, 7};
  const ov::Panel panel = pf::detail::medium_panel(s);
  CHK(panel.columns == 30);
  REQUIRE(panel.rows.size() > 8);
  CHK(panel.rows[0].band.kind == ov::Band::Head);
  CHK(panel.rows[0].spans[0].text == "97");
  CHK(panel.rows[1].band.kind == ov::Band::Bars && panel.rows[1].band.bars.size() == 120);
  CHK(panel.rows[1].band.bars.back() == std::pair<u8, ov::Tone>(u8{255}, ov::Tone::Fixed));
  CHK(panel.rows[2].spans[0].text == "1% low");
  CHK(panel.rows[5].spans[1].text == "87%  12 MB/frame");
  CHK(panel.rows[6].spans[1].text == "5.0 GB");
  CHK(panel.rows[7].spans[1].text == "6.0 / 8.0 / 8.0 GB");
  CHK(panel.rows[8].band.kind == ov::Band::Meter && panel.rows[8].band.thick == 4);
  CHK(panel.rows[8].band.mark == std::optional<u16>(u16{0xffff}));
  CHK(panel.rows[9].spans[0].text == "texture objects" && panel.rows[9].spans[1].text == "3.0 GB");
  const ov::Row& last = panel.rows.back();
  CHK(last.spans[0].text == "compiling" && last.spans[1].text == "2 now, 5 queued");
  CHK(panel.rows[panel.rows.size() - 2].spans[1].text == "15");
  // The small panel's parts.
  pf::detail::Snapshot snap;
  snap.fps = 59.6;
  snap.frame_ms = 16.78;
  snap.low1_fps = 50.2;
  snap.generation_times = 2;
  snap.screen_fps = 119.2;
  snap.counted = true;
  const auto parts = pf::detail::small_parts(snap, true);
  REQUIRE(parts.size() == 8);
  CHK(parts[0].text == "60" && parts[3].text == "119" && parts[4].text == "16.8" && parts[7].text == "50");
  CHK(parts[1].gap == 6.0f && parts[3].gap == 6.0f && parts[4].gap == 6.0f && parts[6].gap == 6.0f);
  CHK(pf::detail::small_parts(snap, false).size() == 4);
  CHK(pf::detail::small_scale(941) == 1.0f && pf::detail::small_scale(100) == 0.5f);
  const u8 px[8] = {10, 20, 30, 128, 1, 2, 3, 0};
  const auto st = pf::detail::straight(px);
  CHK(st[0] == (std::array<u8, 4>{20, 40, 60, 128}) && st[1] == (std::array<u8, 4>{0, 0, 0, 0}));
}

TEST(gpu_overlay_all_printable_ascii_glyphs_are_accounted_for) {
  const od::Glyph box = od::glyph(U'\x7F');
  int upper = 0, lower = 0, digits = 0, symbols = 0;
  for (char32_t c = 0x20; c <= 0x7E; ++c) {
    const od::Glyph g = od::glyph(c);
    usize lit = 0;
    for (const auto& row : g)
      for (const bool px : row)
        if (px) ++lit;
    if (c == U' ') {
      CHK(lit == 0);
      ++symbols;
    } else {
      CHK(lit > 0);
      CHK(g != box);
      if (c >= U'A' && c <= U'Z') ++upper;
      else if (c >= U'a' && c <= U'z') ++lower;
      else if (c >= U'0' && c <= U'9') ++digits;
      else ++symbols;
    }
  }
  CHK(upper == 26 && lower == 26 && digits == 10 && symbols == 33);
  CHK(od::glyph(U'C') != od::glyph(U'c'));
}
