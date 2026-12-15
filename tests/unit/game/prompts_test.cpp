// Key-cap prompts (larp/game/prompts.h, larp/core/pad.h): the tests of the
// released Rust build's larp-game prompts.rs, prompts/font.rs and
// prompts/hook.rs and of larp-core pad.rs (06c7b857), on hand-built movies.
#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "check.h"
#include "larp/core/pad.h"
#include "larp/game/prompts.h"

using namespace larp;
namespace prompts = larp::game::prompts;
namespace pd = larp::game::prompts::detail;
namespace hk = larp::game::prompts::hook::detail;
using gfx::Contour;
using gfx::Edge;
using gfx::Point;
using pad::PadControl;
using prompts::EmPoint;
using prompts::Glyph;
using prompts::Refusal;

namespace {

using Bytes = std::vector<u8>;

// ---- hand-built movies (the Rust's `fixtures`) ----

/// The first sprite id the fixtures give.
constexpr u16 FIRST_SPRITE = 60'000;

void put_u16(Bytes& out, u16 v) {
  out.push_back(static_cast<u8>(v));
  out.push_back(static_cast<u8>(v >> 8));
}

Bytes tag(u16 code, const Bytes& body) {
  Bytes bytes;
  put_u16(bytes, static_cast<u16>((code << 6) | 0x3F));
  for (int shift = 0; shift < 32; shift += 8) bytes.push_back(static_cast<u8>(body.size() >> shift));
  bytes.insert(bytes.end(), body.begin(), body.end());
  return bytes;
}

/// A placement of `shape` at `depth`, with a matrix.
Bytes place(u16 depth, u16 shape) {
  Bytes body = {0b110};
  put_u16(body, depth);
  put_u16(body, shape);
  return tag(gfx::PLACE_OBJECT_2, body);
}

/// A placement of `shape` at `depth` as a mask over deeper ones.
Bytes mask(u16 depth, u16 shape) {
  Bytes body = {0x46};
  put_u16(body, depth);
  put_u16(body, shape);
  return tag(gfx::PLACE_OBJECT_2, body);
}

/// The body a hand-built movie gives the shape `id`.
Bytes picture(u16 id) { return {static_cast<u8>(id), static_cast<u8>(id >> 8), 0xAB, 0xCD}; }

using Icons = std::vector<std::pair<u32, std::vector<u16>>>;

/// The parts of a movie, for a test to change before it is built: shapes,
/// then sprites of their own tags, then a class table naming characters.
struct Parts {
  std::vector<u16> shapes;
  std::vector<std::pair<u16, std::vector<Bytes>>> sprites;
  std::vector<std::pair<u16, std::string>> classes;

  [[nodiscard]] Bytes movie() const {
    Bytes bytes = {'G', 'F', 'X', 0x0b, 0, 0, 0, 0, 0, 0, 0x1e, 0x01, 0};
    const auto add = [&bytes](const Bytes& more) { bytes.insert(bytes.end(), more.begin(), more.end()); };
    for (const u16 shape : shapes) add(tag(gfx::DEFINE_SHAPE_3, picture(shape)));
    for (const auto& [id, own] : sprites) {
      Bytes body;
      put_u16(body, id);
      put_u16(body, 0);
      for (const Bytes& t : own) body.insert(body.end(), t.begin(), t.end());
      const Bytes end = tag(gfx::END, {});
      body.insert(body.end(), end.begin(), end.end());
      add(tag(gfx::DEFINE_SPRITE, body));
    }
    Bytes table;
    put_u16(table, static_cast<u16>(classes.size()));
    for (const auto& [id, name] : classes) {
      put_u16(table, id);
      table.insert(table.end(), name.begin(), name.end());
      table.push_back(0);
    }
    add(tag(gfx::SYMBOL_CLASS, table));
    add(tag(gfx::END, {}));
    for (usize i = 0; i < 4; ++i) bytes[4 + i] = static_cast<u8>(bytes.size() >> (8 * i));
    return bytes;
  }
};

/// Every known icon with three shapes of its own, placed back to front: 100
/// times its number, and the two after it.
Icons known_icons() {
  Icons icons;
  for (const pd::Icon& icon : pd::icons()) {
    const u16 first = static_cast<u16>(100 * icon.number);
    icons.emplace_back(icon.number, std::vector<u16>{first, static_cast<u16>(first + 1), static_cast<u16>(first + 2)});
  }
  return icons;
}

/// The parts of a movie of `icons`, each a sprite placing its shapes at
/// depths 1, 2 and so on, with a class named for its number.
Parts parts(const Icons& icons) {
  Parts p;
  for (const auto& [number, shapes] : icons) p.shapes.insert(p.shapes.end(), shapes.begin(), shapes.end());
  std::ranges::sort(p.shapes);
  p.shapes.erase(std::unique(p.shapes.begin(), p.shapes.end()), p.shapes.end());
  for (usize index = 0; index < icons.size(); ++index) {
    const u16 sprite = static_cast<u16>(FIRST_SPRITE + index);
    std::vector<Bytes> placed;
    u16 depth = 1;
    for (const u16 shape : icons[index].second) placed.push_back(place(depth++, shape));
    p.sprites.emplace_back(sprite, std::move(placed));
    p.classes.emplace_back(sprite, std::format("icon_{}", icons[index].first));
  }
  return p;
}

Bytes icon_movie(const Icons& icons) { return parts(icons).movie(); }

// ---- the tests' own helpers ----

/// A square half an em wide on the baseline, clockwise with y up.
std::optional<Glyph> square(char32_t) {
  Contour<EmPoint> contour{.start = {0.0, 0.0}, .edges = {}};
  for (const EmPoint to : {EmPoint{0.0, 0.5}, EmPoint{0.5, 0.5}, EmPoint{0.5, 0.0}, EmPoint{0.0, 0.0}})
    contour.edges.push_back(Edge<EmPoint>::line(to));
  return Glyph{.contours = {contour}, .advance_ems = 0.6};
}

/// A square glyph for each character of `text`.
std::unordered_map<char32_t, Glyph> squares(std::u32string_view text) {
  std::unordered_map<char32_t, Glyph> glyphs;
  for (const char32_t c : text) glyphs.emplace(c, *square(c));
  return glyphs;
}

/// `movie` with `first` as its first tag, after its 13-byte header.
Bytes with_first_tag(const Bytes& movie, const Bytes& first) {
  Bytes bytes(movie.begin(), movie.begin() + 13);
  bytes.insert(bytes.end(), first.begin(), first.end());
  bytes.insert(bytes.end(), movie.begin() + 13, movie.end());
  for (usize i = 0; i < 4; ++i) bytes[4 + i] = static_cast<u8>(bytes.size() >> (8 * i));
  return bytes;
}

/// The tags of a fixture movie (all with long headers) after its 13-byte
/// header: code and body.
std::vector<std::pair<u16, Bytes>> fixture_tags(const Bytes& movie) {
  std::vector<std::pair<u16, Bytes>> found;
  usize at = 13;
  while (at < movie.size()) {
    const u16 code = static_cast<u16>((movie[at] | (movie[at + 1] << 8)) >> 6);
    u32 len = 0;
    std::memcpy(&len, &movie[at + 2], 4);
    const usize end = at + 6 + len;
    found.emplace_back(code, Bytes(movie.begin() + static_cast<std::ptrdiff_t>(at + 6),
                                   movie.begin() + static_cast<std::ptrdiff_t>(end)));
    at = end;
  }
  return found;
}

/// The body of each shape tag of a fixture movie, by the shape's id.
std::vector<std::pair<u16, Bytes>> shape_bodies(const Bytes& movie) {
  std::vector<std::pair<u16, Bytes>> found;
  for (auto& [code, body] : fixture_tags(movie)) {
    if (code == gfx::DEFINE_SHAPE_3) found.emplace_back(static_cast<u16>(body[0] | (body[1] << 8)), std::move(body));
  }
  return found;
}

/// The fill a written shape has, after its id and 7 bytes of bounds.
Bytes fill(const Bytes& body) { return Bytes(body.begin() + 9, body.begin() + 17); }

const Bytes WHITE_FILL = {1, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0x10};
const Bytes BLACK_FILL = {1, 0, 0, 0, 0, 0xFF, 0, 0x10};

/// Checks that the shapes `redrawn` names were drawn anew and every other
/// shape kept the fixtures' picture.
void redrawn_only(const Bytes& movie, const std::function<bool(u16)>& redrawn) {
  for (const auto& [id, body] : shape_bodies(movie)) {
    if ((body != picture(id)) != redrawn(id)) {
      std::printf("  shape %u\n", static_cast<unsigned>(id));
      CHECK((body != picture(id)) == redrawn(id));
    }
  }
}

std::expected<Bytes, Refusal> key_caps(const Bytes& movie, const prompts::GlyphSource& glyph = &square) {
  // The stand-in pad's keys, whatever another test gave use_bound_keys.
  return pd::key_caps_with(movie, glyph, nullptr);
}

bool refused(const std::expected<Bytes, Refusal>& result, Refusal why) {
  return !result.has_value() && result.error() == why;
}

Edge<Point> line(i32 x, i32 y) { return Edge<Point>::line(Point{x, y}); }

std::vector<std::string_view> views(std::initializer_list<std::string_view> list) { return list; }

}  // namespace

// ---- prompts.rs ----

TEST(prompts_look_prompts_match_the_stock_controls) {
  const PadControl move_right_stick[] = {PadControl::RightStickUp, PadControl::RightStickLeft};
  const PadControl click[] = {PadControl::RightStick};
  CHECK(pd::labels_for(nullptr, move_right_stick) == views({"I", "J"}));
  CHECK(pd::labels_for(nullptr, click) == views({"H"}));
}

TEST(prompts_every_known_icon_becomes_a_white_cap_under_a_black_label) {
  Icons icons = known_icons();
  // An icon whose number is not a gamepad control keeps its picture.
  icons.emplace_back(3, std::vector<u16>{1, 2});
  const Bytes original = icon_movie(icons);
  const auto redrawn = key_caps(original);
  REQUIRE(redrawn.has_value());
  const auto bodies = shape_bodies(*redrawn);
  CHECK(bodies.size() == 3 * pd::icons().size() + 2);
  for (const auto& [id, body] : bodies) {
    const Bytes empty = {static_cast<u8>(id), static_cast<u8>(id >> 8), 0x08, 0x00, 1, 0, 0, 0, 0, 0xFF, 0, 0x10, 0x00};
    if (id < 100) {
      CHECK(body == picture(id));
    } else if (id % 100 == 0) {
      CHECK(fill(body) == WHITE_FILL);
    } else if (id % 100 == 1) {
      CHECK(fill(body) == BLACK_FILL);
    } else {
      CHECK(body == empty);
    }
  }
  u32 len = 0;
  std::memcpy(&len, redrawn->data() + 4, 4);
  CHECK(len == redrawn->size());
  // Sprites, classes and the end tag are as they were.
  const auto others = [](const Bytes& movie) {
    auto tags = fixture_tags(movie);
    std::erase_if(tags, [](const auto& t) { return t.first == gfx::DEFINE_SHAPE_3; });
    return tags;
  };
  CHECK(others(*redrawn) == others(original));
}

TEST(prompts_a_movie_with_few_known_icons_is_not_the_icon_movie) {
  // 19 known numbers, the face buttons among them.
  Icons icons = known_icons();
  std::erase_if(icons, [](const auto& icon) { return icon.first < 21; });
  icons.resize(19);
  icons.emplace_back(3, std::vector<u16>{1, 2});
  CHECK(refused(key_caps(icon_movie(icons)), Refusal::NotIconMovie));
  CHECK(refused(key_caps(Bytes{'G', 'F', 'X'}), Refusal::NotIconMovie));
}

TEST(prompts_a_movie_with_few_icons_of_two_shapes_is_not_the_icon_movie) {
  // Every number is known, but each icon is a single shape.
  Icons icons = known_icons();
  for (auto& [number, shapes] : icons) shapes.resize(1);
  CHECK(refused(key_caps(icon_movie(icons)), Refusal::NotIconMovie));
}

TEST(prompts_a_movie_with_a_button_leaves_its_icons_alone) {
  // A button's records name characters too.
  const Bytes button = tag(34, {1, 0, 0, 0, 0, 0});
  const Bytes movie = with_first_tag(icon_movie(known_icons()), button);
  CHECK(refused(key_caps(movie), Refusal::Unreadable));
}

TEST(prompts_a_movie_without_the_face_buttons_is_not_the_icon_movie) {
  Icons icons = known_icons();
  std::erase_if(icons, [](const auto& icon) { return icon.first == 33; });
  CHECK(refused(key_caps(icon_movie(icons)), Refusal::NotIconMovie));
}

TEST(prompts_a_movie_where_no_icon_can_be_drawn_is_left_alone) {
  const auto none = [](char32_t) -> std::optional<Glyph> { return std::nullopt; };
  CHECK(refused(key_caps(icon_movie(known_icons()), none), Refusal::NothingDrawn));
}

TEST(prompts_many_classes_and_sprites_are_looked_up_once_each) {
  // Classes that each named every sprite would take minutes here.
  Parts p = parts(known_icons());
  for (u32 id = 1; id <= 59'999; ++id) {
    p.classes.emplace_back(static_cast<u16>(id), "extra_4");
    p.sprites.emplace_back(static_cast<u16>(id), std::vector<Bytes>{});
  }
  const Bytes movie = p.movie();
  const auto started = std::chrono::steady_clock::now();
  const auto redrawn = key_caps(movie);
  const auto took = std::chrono::steady_clock::now() - started;
  CHECK(redrawn.has_value());
  // The Rust's bound is 2 s; an unoptimized build gets more room.
  CHECK(took < std::chrono::seconds(10));
}

TEST(prompts_an_icon_that_shares_a_shape_with_any_sprite_keeps_its_picture) {
  Parts p = parts(known_icons());
  // A sprite with no class draws icon 4's back shape too.
  p.sprites.emplace_back(u16{100}, std::vector<Bytes>{place(1, 400)});
  const auto redrawn = key_caps(p.movie());
  REQUIRE(redrawn.has_value());
  redrawn_only(*redrawn, [](u16 id) { return id / 100 != 4; });
}

TEST(prompts_an_icon_placing_something_other_than_a_shape_keeps_its_picture) {
  Parts p = parts(known_icons());
  // Icon 4's label is no shape of the movie.
  std::erase(p.shapes, u16{401});
  const auto redrawn = key_caps(p.movie());
  REQUIRE(redrawn.has_value());
  redrawn_only(*redrawn, [](u16 id) { return id / 100 != 4; });
}

TEST(prompts_an_icon_whose_shape_is_defined_twice_keeps_its_picture) {
  Parts p = parts(known_icons());
  p.shapes.push_back(400);
  const auto redrawn = key_caps(p.movie());
  REQUIRE(redrawn.has_value());
  redrawn_only(*redrawn, [](u16 id) { return id / 100 != 4; });
}

TEST(prompts_an_icon_with_a_mask_keeps_its_picture) {
  Parts p = parts(known_icons());
  p.sprites[0].second[2] = mask(3, 402);
  const auto redrawn = key_caps(p.movie());
  REQUIRE(redrawn.has_value());
  redrawn_only(*redrawn, [](u16 id) { return id / 100 != 4; });
}

TEST(prompts_the_back_shape_is_found_by_depth_not_by_tag_order_or_id) {
  const Icons icons = known_icons();
  Parts p = parts(icons);
  // Every icon places its shapes in id order, at depths 3, 2 and 1.
  for (usize i = 0; i < icons.size(); ++i) {
    std::vector<Bytes> own;
    u16 depth = 3;
    for (const u16 shape : icons[i].second) own.push_back(place(depth--, shape));
    p.sprites[i].second = std::move(own);
  }
  const auto redrawn = key_caps(p.movie());
  REQUIRE(redrawn.has_value());
  for (const auto& [id, body] : shape_bodies(*redrawn)) {
    switch (id % 100) {
      case 2: CHECK(fill(body) == WHITE_FILL); break;
      case 1: CHECK(fill(body) == BLACK_FILL); break;
      default: CHECK(body.size() == 13); break;
    }
  }
}

TEST(prompts_an_icon_that_changes_over_frames_keeps_its_picture) {
  Parts p = parts(known_icons());
  // Icon 4 places its last shape in a second frame.
  auto& own = p.sprites[0].second;
  own.insert(own.begin() + 2, tag(gfx::SHOW_FRAME, {}));
  const auto redrawn = key_caps(p.movie());
  REQUIRE(redrawn.has_value());
  redrawn_only(*redrawn, [](u16 id) { return id / 100 != 4; });
}

TEST(prompts_a_placement_that_cannot_be_read_leaves_the_movie_alone) {
  Parts p = parts(known_icons());
  p.sprites.emplace_back(u16{100}, std::vector<Bytes>{tag(gfx::PLACE_OBJECT_3, {0, 0, 1, 0})});
  CHECK(refused(key_caps(p.movie()), Refusal::Unreadable));
}

TEST(prompts_a_second_icon_with_a_number_keeps_its_picture) {
  Icons icons = known_icons();
  icons.emplace_back(30, std::vector<u16>{1, 2});
  const auto redrawn = key_caps(icon_movie(icons));
  REQUIRE(redrawn.has_value());
  redrawn_only(*redrawn, [](u16 id) { return id >= 100; });
}

TEST(prompts_an_icon_whose_key_has_no_glyph_keeps_its_picture) {
  const auto no_arrows = [](char32_t character) -> std::optional<Glyph> {
    if (character >= 0x2190 && character <= 0x2193) return std::nullopt;
    return square(character);
  };
  const auto redrawn = key_caps(icon_movie(known_icons()), no_arrows);
  REQUIRE(redrawn.has_value());
  // Icons 4 to 11 are the direction pad's, on the arrow keys.
  redrawn_only(*redrawn, [](u16 id) { return !(id / 100 >= 4 && id / 100 <= 11); });
}

TEST(prompts_the_enter_key_labels_the_a_button_and_backspace_the_b_button) {
  const auto only = [](char32_t wanted) {
    return [wanted](char32_t character) -> std::optional<Glyph> {
      if (character == wanted) return square(character);
      return std::nullopt;
    };
  };
  const auto enter = key_caps(icon_movie(known_icons()), only(0x21B5));
  const auto backspace = key_caps(icon_movie(known_icons()), only(0x232B));
  REQUIRE(enter.has_value() && backspace.has_value());
  redrawn_only(*enter, [](u16 id) { return id / 100 == 30; });
  redrawn_only(*backspace, [](u16 id) { return id / 100 == 31; });
  CHECK(prompts::key_label(pad::VK_RETURN) == std::optional<std::string_view>("\xE2\x86\xB5"));
  CHECK(prompts::key_label(pad::VK_BACK) == std::optional<std::string_view>("\xE2\x8C\xAB"));
  const auto a = pd::controls(30);
  const auto b = pd::controls(31);
  REQUIRE(a.has_value() && b.has_value());
  CHECK(a->size() == 1 && (*a)[0] == PadControl::A);
  CHECK(b->size() == 1 && (*b)[0] == PadControl::B);
  CHECK(!pd::controls(3).has_value());
}

TEST(prompts_each_character_is_asked_for_once) {
  int asked = 0;
  const auto counting = [&asked](char32_t character) {
    ++asked;
    return square(character);
  };
  CHECK(key_caps(icon_movie(known_icons()), counting).has_value());
  // Arrows 4, letters 16, "Esc" and "Tab" 5 more, Enter and Backspace 2.
  CHECK(asked == 27);
}

TEST(prompts_every_key_of_the_stand_in_pad_has_a_label) {
  for (const pd::Icon& icon : pd::icons()) {
    for (const PadControl control : icon.controls) CHECK(prompts::key_label(pad::fallback_key(control)).has_value());
  }
  CHECK(prompts::key_label(0x1B) == std::optional<std::string_view>("Esc"));
  CHECK(prompts::key_label('Q') == std::optional<std::string_view>("Q"));
  CHECK(prompts::key_label('7') == std::optional<std::string_view>("7"));
  CHECK(prompts::key_label(0x70) == std::optional<std::string_view>("F1"));
  CHECK(!prompts::key_label(0xFF).has_value());
}

TEST(prompts_bound_keys_name_each_control_by_its_first_key_with_a_label) {
  const prompts::BoundKeys bound = {
      {PadControl::A, {0x0E, 0x10, 0x0D}},
      {PadControl::RightTrigger, {0x01}},
      {PadControl::X, {0x20}},
      {PadControl::Y, {'5'}},
  };
  const PadControl a[] = {PadControl::A};
  const PadControl rt[] = {PadControl::RightTrigger};
  const PadControl xy[] = {PadControl::X, PadControl::Y};
  const PadControl rs[] = {PadControl::RightStickUp};
  CHECK(pd::labels_for(&bound, a) == views({"Shift"}));
  CHECK(pd::labels_for(&bound, rt) == views({"LMB"}));
  CHECK(pd::labels_for(&bound, xy) == views({"Space", "5"}));
  // Not bound (the right stick is the mouse): the gamepad picture stays.
  CHECK(!pd::labels_for(&bound, rs).has_value());
  // Without bindings, the stand-in pad's keys.
  CHECK(pd::labels_for(nullptr, a) == views({"\xE2\x86\xB5"}));
}

TEST(prompts_bound_keys_change_which_icons_are_drawn_and_how) {
  // With bindings, an icon whose control has no key that can be named keeps
  // its picture, and the others are drawn.
  prompts::BoundKeys bound;
  for (const PadControl control : pad::ALL_CONTROLS) {
    if (control == PadControl::RightStickUp) continue;
    bound.emplace_back(control, std::vector<u8>{pad::fallback_key(control)});
  }
  const Bytes movie = icon_movie(known_icons());
  const auto with = pd::key_caps_with(movie, &square, &bound);
  REQUIRE(with.has_value());
  // Icons 21, 26, 27, 29 and 59 picture the right stick's up.
  redrawn_only(*with, [](u16 id) {
    const u16 n = id / 100;
    return !(n == 21 || n == 26 || n == 27 || n == 29 || n == 59);
  });
}

TEST(prompts_one_character_is_centred_at_the_tallest_size) {
  // Half an em drawn 640 twips tall, around the middle of a 1280-twip cell.
  const std::vector<std::string_view> keys = {"A"};
  const auto drawn = pd::label(keys, squares(U"A"));
  REQUIRE(drawn.has_value());
  const std::vector<Contour<Point>> expected = {Contour<Point>{
      .start = Point{320, 960},
      .edges = {line(320, 320), line(960, 320), line(960, 960), line(320, 960)},
  }};
  CHECK(*drawn == expected);
}

TEST(prompts_four_keys_are_set_in_two_rows_inside_the_margin) {
  const std::vector<std::string_view> keys = {"A", "B", "C", "D"};
  const auto contours = pd::label(keys, squares(U"ABCD"));
  REQUIRE(contours.has_value());
  REQUIRE(contours->size() == 4);
  // 1.55 ems of height fill the 780 twips between the margins.
  CHECK(((*contours)[0].start == Point{363, 502}));
  CHECK(((*contours)[1].start == Point{665, 502}));
  CHECK(((*contours)[2].start == Point{363, 1030}));
  CHECK(((*contours)[3].start == Point{665, 1030}));
  const std::vector<Edge<Point>> edges = {line(363, 250), line(615, 250), line(615, 502), line(363, 502)};
  CHECK((*contours)[0].edges == edges);
}

TEST(prompts_two_keys_of_four_characters_stay_in_one_row) {
  const std::vector<std::string_view> keys = {"Esc", "\xE2\x86\xB5"};
  const auto contours = pd::label(keys, squares(U"Esc↵"));
  REQUIRE(contours.has_value());
  CHECK(contours->size() == 4);
  for (const Contour<Point>& contour : *contours) CHECK(contour.start.y == (*contours)[0].start.y);
}

TEST(prompts_a_label_with_a_character_without_a_glyph_is_not_drawn) {
  const std::vector<std::string_view> two = {"A", "B"};
  CHECK(!pd::label(two, squares(U"A")).has_value());
  CHECK(!pd::label({}, squares(U"A")).has_value());
}

TEST(prompts_a_class_name_gives_the_number_after_its_last_underscore) {
  const auto number = [](std::string_view name) {
    return pd::icon_number(std::span<const u8>(reinterpret_cast<const u8*>(name.data()), name.size()));
  };
  CHECK(number("icon_12") == std::optional<u32>(12));
  CHECK(number("a_b_7") == std::optional<u32>(7));
  CHECK(!number("7").has_value());
  CHECK(!number("icon_").has_value());
  CHECK(!number("icon_1a").has_value());
  CHECK(!number("").has_value());
  CHECK(!number("icon_99999999999").has_value());
  CHECK(number("icon_4294967295") == std::optional<u32>(4294967295u));
  CHECK(!number("icon_4294967296").has_value());
}

// ---- pad.rs ----

TEST(pad_the_letters_read_by_place_are_named_as_the_layout_prints_them) {
  // An AZERTY layout's letters at the US letters' places (A and Q, W and Z
  // swapped; the US M place holds a comma).
  const auto azerty = [](u32 scan) -> u32 {
    switch (scan) {
      case 0x10: return 'A';
      case 0x11: return 'Z';
      case 0x1E: return 'Q';
      case 0x2C: return 'W';
      case 0x32: return 0xBC;
      case 0x12: return 'E';
      case 0x1F: return 'S';
      case 0x20: return 'D';
      default: return 0;
    }
  };
  // W/A/S/D are Z/Q/S/D on AZERTY; Q (left shoulder) is A there, Z (left
  // trigger) W.
  const std::string_view from = "WASDQZ", to = "ZQSDAW";
  for (usize i = 0; i < from.size(); ++i)
    CHECK(pad::letter_in_layout(static_cast<u8>(from[i]), azerty) == static_cast<u8>(to[i]));
  // M is read as the layout prints it, so it keeps its name; so does a place
  // with no letter.
  CHECK(pad::letter_in_layout('M', azerty) == 'M');
  CHECK(pad::letter_in_layout('E', [](u32) -> u32 { return 0; }) == 'E');
  // A US layout changes nothing.
  const auto us = [](u32 scan) -> u32 {
    for (const pad::LetterPosition& at : pad::LETTER_POSITIONS) {
      if (at.scan == scan) return at.letter;
    }
    return 0;
  };
  for (const pad::LetterPosition& at : pad::LETTER_POSITIONS) CHECK(pad::letter_in_layout(at.letter, us) == at.letter);
}

TEST(pad_every_control_has_a_key_of_its_own) {
  std::vector<u8> keys;
  for (const PadControl control : pad::ALL_CONTROLS) keys.push_back(pad::fallback_key(control));
  std::ranges::sort(keys);
  keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
  CHECK(keys.size() == 24);
  // The list is in the order declared.
  for (usize i = 0; i < pad::ALL_CONTROLS.size(); ++i) CHECK(static_cast<usize>(pad::ALL_CONTROLS[i]) == i);
  CHECK(pad::control_name(PadControl::RightStickRight) == "RightStickRight");
  CHECK(pad::control_name(PadControl::LeftTrigger) == "LeftTrigger");
}

// ---- prompts/font.rs ----

namespace {

void fixed(Bytes& out, i32 pixels) {
  const u32 v = static_cast<u32>(pixels) << 16;
  for (int shift = 0; shift < 32; shift += 8) out.push_back(static_cast<u8>(v >> shift));
}

void point(Bytes& out, i32 x, i32 y) {
  fixed(out, x);
  fixed(out, y);
}

void put_u32(Bytes& out, u32 v) {
  for (int shift = 0; shift < 32; shift += 8) out.push_back(static_cast<u8>(v >> shift));
}

}  // namespace

TEST(prompts_font_a_polygon_of_a_line_and_a_spline_is_closed_back_to_its_start) {
  const i32 em = pd::EM_PIXELS;
  Bytes bytes;
  // One polygon: 16 header bytes, a line record of one point and a spline
  // record of three points.
  put_u32(bytes, 56);
  put_u32(bytes, 24);
  point(bytes, 0, 0);
  bytes.insert(bytes.end(), {1, 0, 1, 0});
  point(bytes, em, 0);
  bytes.insert(bytes.end(), {2, 0, 3, 0});
  point(bytes, em, em);
  point(bytes, 0, em);
  point(bytes, 0, em / 2);
  const auto found = pd::outline_contours(bytes);
  REQUIRE(found.has_value());
  const std::vector<Contour<EmPoint>> expected = {Contour<EmPoint>{
      .start = {0.0, 0.0},
      .edges =
          {
              Edge<EmPoint>::line({1.0, 0.0}),
              Edge<EmPoint>::curved({1.0, 1.0}, {0.5, 1.0}),
              Edge<EmPoint>::curved({0.0, 1.0}, {0.0, 0.5}),
              Edge<EmPoint>::line({0.0, 0.0}),
          },
  }};
  CHECK(*found == expected);
}

TEST(prompts_font_a_record_past_the_buffer_is_refused) {
  Bytes bytes;
  put_u32(bytes, 64);
  put_u32(bytes, 24);
  point(bytes, 0, 0);
  CHECK(!pd::outline_contours(bytes).has_value());
  // No outline at all (a space) has no contours.
  const auto none = pd::outline_contours({});
  CHECK(none.has_value() && none->empty());
}

TEST(prompts_font_a_curve_count_past_its_polygon_is_refused) {
  // The first polygon's line names two points and holds one; the second
  // point would be the next polygon's header.
  Bytes bytes;
  put_u32(bytes, 28);
  put_u32(bytes, 24);
  point(bytes, 0, 0);
  bytes.insert(bytes.end(), {1, 0, 2, 0});
  point(bytes, 1, 1);
  put_u32(bytes, 16);
  put_u32(bytes, 24);
  point(bytes, 0, 0);
  CHECK(!pd::outline_contours(bytes).has_value());
}

TEST(prompts_font_the_host_font_outlines_every_label_character_within_its_advance) {
  const prompts::Fonts fonts;
  // U+2190..U+2193, Enter's and Backspace's signs, and the letters and
  // digits of the stand-in pad's labels.
  std::u32string characters = U"←↑→↓↵⌫";
  for (const pd::Icon& icon : pd::icons()) {
    for (const PadControl control : icon.controls) {
      const auto text = prompts::key_label(pad::fallback_key(control));
      REQUIRE(text.has_value());
      for (const char c : *text) {
        if (static_cast<u8>(c) < 0x80) characters.push_back(static_cast<char32_t>(c));
      }
    }
  }
  for (const char32_t character : characters) {
    const std::optional<Glyph> glyph = fonts.glyph(character);
    if (!glyph.has_value()) std::printf("  no glyph for U+%04X\n", static_cast<unsigned>(character));
    REQUIRE(glyph.has_value());
    const double advance = glyph->advance_ems;
    CHECK(advance > 0.1 && advance < 1.5);
    CHECK(!glyph->contours.empty());
    // Ems, not the font's design units: the outline stays within the pen's
    // advance and about an em of height.
    for (const Contour<EmPoint>& contour : glyph->contours) {
      for (const EmPoint& p : contour.points()) {
        CHECK(p[0] >= -0.1 && p[0] <= advance + 0.1);
        CHECK(p[1] >= -0.4 && p[1] <= 1.2);
      }
    }
  }
}

// ---- prompts/hook.rs ----

namespace {

/// A UI runtime string block: twelve bytes of header, then the text and its
/// NUL, in words so that it is aligned like the title's.
std::vector<u64> block(std::string_view text) {
  Bytes bytes(12, 0);
  bytes.insert(bytes.end(), text.begin(), text.end());
  bytes.push_back(0);
  bytes.resize((bytes.size() + 7) / 8 * 8, 0);
  std::vector<u64> words(bytes.size() / 8);
  std::memcpy(words.data(), bytes.data(), bytes.size());
  return words;
}

hk::UiString string_of(const std::vector<u64>& words) { return hk::UiString{reinterpret_cast<uptr>(words.data())}; }

/// A stand-in for the title's function: the answer is the string its first
/// argument names.
void build_address(void* self, hk::UiString* out, const hk::Location*) {
  *out = hk::UiString{reinterpret_cast<uptr>(self)};
}

std::vector<std::string> g_assigned;

/// A stand-in for the title's string assignment: it records the text.
void assign_string(hk::UiString*, const char* text) { g_assigned.emplace_back(text); }

/// Asks the hook as the UI runtime would: `kind` of request, the name `name`
/// names, and the store's answer `answer` names. Returns the texts the hook
/// assigned.
std::vector<std::string> ask(u32 kind, const std::vector<u64>& name, const std::vector<u64>& answer) {
  const hk::Location location{.kind = kind, .name = string_of(name)};
  hk::UiString out;
  hk::movie_address(const_cast<u64*>(answer.data()), &out, &location);
  CHECK(out.value == reinterpret_cast<uptr>(answer.data()));
  return std::exchange(g_assigned, {});
}

std::vector<u64> in_memory(const Bytes& movie, std::string_view tag_text) {
  return block(std::format("memory:${:016X},{},0:{}", reinterpret_cast<uptr>(movie.data()), movie.size(), tag_text));
}

}  // namespace

TEST(prompts_hook_an_address_in_memory_gives_its_address_length_and_tag) {
  const auto parsed = hk::InMemory::parse("memory:$00000000DEADBEEF,300,0:tag-one");
  CHECK((parsed == std::optional<hk::InMemory>(hk::InMemory{.address = 0xDEADBEEF, .len = 300, .tag = "tag-one"})));
  // The tag is all that follows the first colon after the fields.
  const auto colons = hk::InMemory::parse("memory:$00000000deadbeef,300,0:a:b");
  REQUIRE(colons.has_value());
  CHECK(colons->tag == "a:b" && colons->address == 0xDEADBEEF);
}

TEST(prompts_hook_other_addresses_are_not_in_memory) {
  for (const std::string_view text : {
           "disk:/our/movie",
           "memory:$0000000000000000,10,0:tag",
           "memory:$00000000DEADBEEF,0,0:tag",
           "memory:$00000000DEADBEEF,7,0:tag",
           "memory:$00000000DEADBEEF,ten,0:tag",
           "memory:$00000000DEADBEEF,10,0",
           "memory:$XYZ,10,0:tag",
           "memory:$,10,0:tag",
           "memory:$00000000DEADBEEF:tag",
           "memory:$1FFFFFFFFFFFFFFFF,10,0:tag",
       }) {
    CHECK(!hk::InMemory::parse(text).has_value());
  }
  const std::string too_large = std::format("memory:$00000000DEADBEEF,{},0:tag", hk::LARGEST_MOVIE_BYTES + 1);
  CHECK(!hk::InMemory::parse(too_large).has_value());
  CHECK(hk::InMemory::parse("memory:$00000000DEADBEEF,8,0:tag").has_value());
}

TEST(prompts_hook_our_address_text_parses_back_to_our_movie) {
  const Bytes movie(9, 1);
  const std::string text = hk::address_text(movie, "our.movie");
  const auto parsed = hk::InMemory::parse(text);
  REQUIRE(parsed.has_value());
  CHECK(parsed->address == reinterpret_cast<uptr>(movie.data()));
  CHECK(parsed->len == 9);
  CHECK(parsed->tag == "darner:our.movie");
}

TEST(prompts_hook_a_string_gives_its_text_whatever_its_flag_bits) {
  const std::vector<u64> words = block("memory:$1,2,0:tag");
  const auto read = hk::read_text(hk::UiString{reinterpret_cast<uptr>(words.data()) | 2});
  CHECK(read == std::optional<std::string>("memory:$1,2,0:tag"));
}

TEST(prompts_hook_a_null_an_empty_an_overlong_or_a_wrapping_string_gives_nothing) {
  const std::vector<u64> empty = block("");
  const std::vector<u64> longest = block(std::string(hk::TEXT_BUFFER_BYTES - 1, 'a'));
  const std::vector<u64> overlong = block(std::string(hk::TEXT_BUFFER_BYTES, 'a'));
  const std::vector<u64> not_text = block("\xC3\x28");
  // A null string and one whose text would start past the end of the
  // address space are not read.
  CHECK(!hk::read_text(hk::UiString{1}).has_value());
  CHECK(!hk::read_text(hk::UiString{~uptr{0}}).has_value());
  CHECK(!hk::read_text(string_of(empty)).has_value());
  CHECK(hk::read_text(string_of(longest)).has_value());
  CHECK(!hk::read_text(string_of(overlong)).has_value());
  CHECK(!hk::read_text(string_of(not_text)).has_value());
}

TEST(prompts_hook_only_two_kinds_of_request_are_acted_on) {
  CHECK(hk::request_of(0) == std::optional<hk::Request>(hk::Request::HandedOver));
  CHECK(hk::request_of(3) == std::optional<hk::Request>(hk::Request::LoadedByAMovie));
  for (const u32 kind : {1u, 2u, 4u, 0xFFFFFFFFu}) CHECK(!hk::request_of(kind).has_value());
}

TEST(prompts_hook_a_movie_loaded_by_name_is_answered_with_the_redrawn_copy_of_what_the_store_holds) {
  // The labels are drawn with the host's fonts, as in the title.
  REQUIRE(hk::set_title(&build_address, &assign_string));
  CHECK(!hk::set_title(&build_address, &assign_string));
  const std::vector<u64> name = block("our.movie");
  const Bytes icons = icon_movie(known_icons());
  const Bytes again = icons;
  const Bytes other = {'G', 'F', 'X', 0x0b, 13, 0, 0, 0, 0, 0, 0, 0, 0};
  const std::vector<u64> one = in_memory(icons, "tag-one"), two = in_memory(again, "tag-two");
  const std::vector<std::string> nothing;

  // Nothing is kept yet: the title's answer stands.
  CHECK(ask(3, name, one) == nothing);

  CHECK(ask(0, name, one) == nothing);
  const std::vector<std::string> served = ask(3, name, one);
  REQUIRE(served.size() == 1);
  const auto ours = hk::InMemory::parse(served[0]);
  REQUIRE(ours.has_value());
  CHECK(ours->tag == "darner:our.movie");
  CHECK(ours->address != reinterpret_cast<uptr>(icons.data()));
  // What is served is the icon movie drawn anew: a movie of its own length
  // in which the shapes differ and nothing else does.
  const Bytes copy(reinterpret_cast<const u8*>(ours->address), reinterpret_cast<const u8*>(ours->address) + ours->len);
  CHECK(gfx::Movie::parse(copy).has_value());
  CHECK(copy != icons);
  // Only a movie loaded by a movie is answered with the copy.
  CHECK(ask(2, name, one) == nothing);

  // The same movie under another tag shares the copy.
  CHECK(ask(0, name, two) == nothing);
  CHECK(ask(3, name, two) == served);

  // The tag at another address is not the movie the copy was made of.
  const std::vector<u64> moved = in_memory(again, "tag-one");
  CHECK(ask(3, name, moved) == nothing);

  // Another movie handed over under the tag ends the copy's use there.
  const std::vector<u64> replaced = in_memory(other, "tag-one");
  CHECK(ask(0, name, replaced) == nothing);
  CHECK(ask(3, name, one) == nothing);
  CHECK(ask(3, name, two) == served);
}

TEST(prompts_exhaustive_ascii_key_labels_and_font_outlines) {
  for (u8 c = 'A'; c <= 'Z'; ++c) {
    const auto got = prompts::key_label(c);
    REQUIRE(got.has_value());
    CHECK(!got->empty());
  }
  for (u8 c = '0'; c <= '9'; ++c) {
    const auto got = prompts::key_label(c);
    REQUIRE(got.has_value());
    CHECK(!got->empty());
  }
  const std::pair<u8, std::string_view> symbol_keys[] = {
      {0x60, "N0"}, {0x61, "N1"}, {0x62, "N2"}, {0x63, "N3"}, {0x64, "N4"},   {0x65, "N5"}, {0x66, "N6"},
      {0x67, "N7"}, {0x68, "N8"}, {0x69, "N9"}, {0x6A, "*"},  {0x6B, "+"},    {0x6C, ","},  {0x6D, "-"},
      {0x6E, "."},  {0x6F, "/"},  {0xBA, ";"},  {0xBB, "="},  {0xBC, ","},    {0xBD, "-"},  {0xBE, "."},
      {0xBF, "/"},  {0xC0, "`"},  {0xDB, "["},  {0xDC, "\\"}, {0xDD, "]"},    {0xDE, "'"},  {0xDF, "OEM8"},
      {0xE2, "\\"},
  };
  for (const auto& [vk, expected] : symbol_keys) {
    const auto got = prompts::key_label(vk);
    REQUIRE(got.has_value());
    CHECK(!got->empty());
    CHECK(got == std::optional<std::string_view>(expected));
  }

  const prompts::Fonts fonts;
  if (fonts.glyph(U'A').has_value()) {
    for (char32_t c = 0x21; c <= 0x7E; ++c) {
      const std::optional<Glyph> glyph = fonts.glyph(c);
      REQUIRE(glyph.has_value());
      CHECK(glyph->advance_ems > 0.05 && glyph->advance_ems < 2.0);
      CHECK(!glyph->contours.empty());
    }
    for (const auto& [vk, expected] : symbol_keys) {
      (void)vk;
      for (const char ch : expected) {
        const std::optional<Glyph> glyph = fonts.glyph(static_cast<char32_t>(static_cast<unsigned char>(ch)));
        REQUIRE(glyph.has_value());
        CHECK(!glyph->contours.empty());
      }
    }
  }
}
