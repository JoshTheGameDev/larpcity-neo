// UI movies (larp/formats/gfx.h): the tests of the released Rust build's
// larp-formats gfx.rs (06c7b857), on hand-built movies.
#include <array>
#include <initializer_list>
#include <limits>
#include <string_view>
#include <vector>

#include "check.h"
#include "larp/formats/gfx.h"

using namespace larp;
using gfx::Change;
using gfx::Contour;
using gfx::Edge;
using gfx::Movie;
using gfx::Point;
using gfx::ShapeBody;
using gfx::Tag;

namespace {

using Bytes = std::vector<u8>;

Bytes cat(std::initializer_list<Bytes> parts) {
  Bytes all;
  for (const Bytes& part : parts) all.insert(all.end(), part.begin(), part.end());
  return all;
}

Bytes text(std::string_view s) { return Bytes(s.begin(), s.end()); }

Bytes tag(u16 code, const Bytes& body) {
  const u16 head = static_cast<u16>((code << 6) | static_cast<u16>(body.size()));
  Bytes bytes = {static_cast<u8>(head), static_cast<u8>(head >> 8)};
  bytes.insert(bytes.end(), body.begin(), body.end());
  return bytes;
}

Bytes long_tag(u16 code, const Bytes& body) {
  const u16 head = static_cast<u16>((code << 6) | 0x3F);
  Bytes bytes = {static_cast<u8>(head), static_cast<u8>(head >> 8)};
  for (int shift = 0; shift < 32; shift += 8) bytes.push_back(static_cast<u8>(body.size() >> shift));
  bytes.insert(bytes.end(), body.begin(), body.end());
  return bytes;
}

/// A movie: the magic, a version, the length, a frame rectangle of 11-bit
/// fields (7 bytes), a rate and a frame count, then the tags.
Bytes movie(std::initializer_list<Bytes> tags) {
  Bytes bytes = {'G', 'F', 'X', 0x0b, 0, 0, 0, 0};
  const Bytes rest = {11 << 3, 0, 0, 0, 0, 0, 0, 0, 30, 1, 0};
  bytes.insert(bytes.end(), rest.begin(), rest.end());
  for (const Bytes& t : tags) bytes.insert(bytes.end(), t.begin(), t.end());
  for (usize i = 0; i < 4; ++i) bytes[4 + i] = static_cast<u8>(bytes.size() >> (8 * i));
  return bytes;
}

ShapeBody body(u16 id, const Bytes& bytes) { return ShapeBody{.id = id, .bytes = bytes}; }

Contour<Point> lines(Point start, std::initializer_list<Point> to) {
  Contour<Point> contour{.start = start, .edges = {}};
  for (const Point p : to) contour.edges.push_back(Edge<Point>::line(p));
  return contour;
}

std::optional<ShapeBody> shape_of(u16 id, std::array<u8, 4> rgba, std::initializer_list<Contour<Point>> contours) {
  const std::vector<Contour<Point>> list(contours);
  return gfx::shape(id, rgba, list);
}

/// The flags of each style change record of a written shape, decoded apart
/// from the writer: after the id, the bounds (`bounds_bytes` of them) and 8
/// bytes of styles, records of one fill bit and no line bits.
std::vector<u32> record_flags(const ShapeBody& written, usize bounds_bytes) {
  const Bytes& bytes = written.bytes;
  usize at = (2 + bounds_bytes + 8) * 8;
  const auto take = [&](usize count) {
    u32 value = 0;
    for (usize i = 0; i < count; ++i) {
      value = (value << 1) | static_cast<u32>((bytes[at / 8] >> (7 - at % 8)) & 1);
      ++at;
    }
    return value;
  };
  std::vector<u32> found;
  for (;;) {
    if (take(1) == 0) {
      const u32 flags = take(5);
      if (flags == 0) return found;
      found.push_back(flags);
      if ((flags & 1) != 0) {
        const usize width = take(5);
        take(2 * width);
      }
      take(((flags & 2) != 0 ? 1u : 0u) + ((flags & 4) != 0 ? 1u : 0u));
    } else if (take(1) == 1) {
      const usize width = take(4) + 2;
      const bool both = take(1) == 1;
      take(both ? 2 * width : 1 + width);
    } else {
      const usize width = take(4) + 2;
      take(4 * width);
    }
  }
}

constexpr std::array<u8, 4> kNone = {0, 0, 0, 0};

}  // namespace

TEST(gfx_tags_with_short_and_long_headers_are_listed_up_to_the_end_tag) {
  const Bytes m = movie({
      tag(gfx::DEFINE_SPRITE, {1, 2, 3, 4}),
      long_tag(gfx::DEFINE_SHAPE_3, {4, 5}),
      tag(gfx::END, {}),
      tag(gfx::DEFINE_SPRITE, {9}),
  });
  const auto parsed = Movie::parse(m);
  REQUIRE(parsed.has_value());
  // The first tag starts after 8 header bytes, 7 of the rectangle and 4 of
  // the rate and the frame count.
  CHECK(parsed->first() == 19);
  const std::vector<Tag> expected = {
      Tag{gfx::DEFINE_SPRITE, 19, 21, 25},
      Tag{gfx::DEFINE_SHAPE_3, 25, 31, 33},
      Tag{gfx::END, 33, 35, 35},
  };
  CHECK(std::vector<Tag>(parsed->tags().begin(), parsed->tags().end()) == expected);
}

TEST(gfx_a_tag_past_its_range_is_refused) {
  const Bytes bytes = tag(gfx::DEFINE_SPRITE, {1, 2, 3});
  CHECK(!gfx::tags(bytes, 0, 4).has_value());
  CHECK(!gfx::tags(bytes, 0, 1).has_value());
  const Bytes huge = {0xFF, 0x09, 0xFF, 0xFF, 0xFF, 0xFF};
  CHECK(!gfx::tags(huge, 0, huge.size()).has_value());
  // A range that starts past its end, or ends past the bytes.
  CHECK(!gfx::tags(bytes, 3, 2).has_value());
  CHECK(!gfx::tags(bytes, 0, bytes.size() + 1).has_value());
  CHECK(gfx::tags(bytes, 0, bytes.size()).has_value());
}

TEST(gfx_bytes_that_are_no_movie_are_not_parsed) {
  const Bytes good = movie({tag(gfx::END, {})});
  Bytes compressed = good;
  compressed[0] = 'C';
  Bytes wrong_length = good;
  wrong_length[4] += 1;
  CHECK(Movie::parse(good).has_value());
  CHECK(!Movie::parse(compressed).has_value());
  CHECK(!Movie::parse(wrong_length).has_value());
  CHECK(!Movie::parse(text("GFX")).has_value());
  CHECK(!Movie::parse({}).has_value());
}

TEST(gfx_movie_without_an_end_tag_is_truncated) {
  const Bytes truncated = movie({tag(gfx::DEFINE_SPRITE, {1, 2, 3, 4})});
  CHECK(!Movie::parse(truncated).has_value());
}

TEST(gfx_sprite_without_an_end_tag_is_truncated) {
  const Bytes own = tag(gfx::SHOW_FRAME, {});
  const Bytes truncated = movie({tag(gfx::DEFINE_SPRITE, cat({{1, 0, 1, 0}, own})), tag(gfx::END, {})});
  const auto parsed = Movie::parse(truncated);
  REQUIRE(parsed.has_value());
  CHECK(!parsed->sprites().has_value());
}

TEST(gfx_replacing_a_shape_keeps_every_other_tag_and_fixes_the_length) {
  const Bytes sprite = tag(gfx::DEFINE_SPRITE, {1, 0, 1, 0});
  const Bytes kept = tag(gfx::DEFINE_SHAPE_3, {8, 0, 0xAA});
  const Bytes original = movie({sprite, tag(gfx::DEFINE_SHAPE_3, {7, 0, 0xAA}), kept, tag(gfx::END, {})});
  const Bytes fresh = {7, 0, 1, 2, 3, 4, 5};
  const auto parsed = Movie::parse(original);
  REQUIRE(parsed.has_value());
  const std::vector<ShapeBody> bodies = {body(7, fresh)};
  const auto replaced = parsed->replace_shapes(bodies);
  REQUIRE(replaced.has_value());
  const Bytes expected = movie({sprite, long_tag(gfx::DEFINE_SHAPE_3, fresh), kept, tag(gfx::END, {})});
  CHECK(*replaced == expected);
}

TEST(gfx_a_body_that_names_no_shape_once_is_refused) {
  const Bytes twice_bytes =
      movie({tag(gfx::DEFINE_SHAPE_3, {7, 0}), tag(gfx::DEFINE_SHAPE_3, {7, 0}), tag(gfx::END, {})});
  const Bytes once_bytes = movie({tag(gfx::DEFINE_SHAPE_3, {7, 0}), tag(gfx::END, {})});
  const auto twice = Movie::parse(twice_bytes);
  const auto once = Movie::parse(once_bytes);
  REQUIRE(twice.has_value() && once.has_value());
  CHECK(twice->shape_counts().size() == 1 && twice->shape_counts().at(7) == 2);
  const std::vector<ShapeBody> seven = {body(7, {7, 0})};
  const std::vector<ShapeBody> eight = {body(8, {8, 0})};
  const std::vector<ShapeBody> both = {body(7, {7, 0, 1}), body(7, {7, 0, 2})};
  CHECK(!twice->replace_shapes(seven).has_value());
  CHECK(!once->replace_shapes(eight).has_value());
  CHECK(!once->replace_shapes(both).has_value());
  CHECK(once->replace_shapes(seven).has_value());
}

TEST(gfx_a_shape_gives_its_bounds_and_solid_colour) {
  const auto written = shape_of(7, {1, 2, 3, 4}, {lines({-40, 10}, {{300, 10}, {300, 700}, {-40, 10}})});
  REQUIRE(written.has_value());
  // A gradient fill (type 0x10) has no one colour; a long count is read
  // past.
  const Bytes gradient = {8, 0, 0x08, 0, 0xFF, 1, 0, 0x10};
  const Bytes wide = {9, 0, 0x08, 0, 0xFF, 1, 0, 0, 9, 8, 7, 6};
  const Bytes m = movie({
      long_tag(gfx::DEFINE_SHAPE_3, written->bytes),
      tag(gfx::DEFINE_SHAPE_3, gradient),
      tag(gfx::DEFINE_SHAPE_3, wide),
      tag(gfx::END, {}),
  });
  const auto parsed = Movie::parse(m);
  REQUIRE(parsed.has_value());
  const auto look = parsed->shape_look(7);
  REQUIRE(look.has_value());
  CHECK((look->low == Point{-40, 10}) && (look->high == Point{300, 700}));
  CHECK((look->rgba == std::optional<std::array<u8, 4>>(std::array<u8, 4>{1, 2, 3, 4})));
  REQUIRE(parsed->shape_look(8).has_value());
  CHECK(!parsed->shape_look(8)->rgba.has_value());
  REQUIRE(parsed->shape_look(9).has_value());
  CHECK((parsed->shape_look(9)->rgba == std::optional<std::array<u8, 4>>(std::array<u8, 4>{9, 8, 7, 6})));
  CHECK(!parsed->shape_look(10).has_value());
}

TEST(gfx_a_shape_tag_too_short_for_an_id_names_no_shape) {
  // The empty shape's id would otherwise be read from the next tag's
  // header, which reads as 7.
  const Bytes m = movie({tag(gfx::DEFINE_SHAPE_3, {}), tag(gfx::END, {0, 0, 0, 0, 0, 0, 0})});
  const auto parsed = Movie::parse(m);
  REQUIRE(parsed.has_value());
  CHECK(parsed->shape_counts().empty());
  const std::vector<ShapeBody> seven = {body(7, {7, 0})};
  CHECK(!parsed->replace_shapes(seven).has_value());
}

TEST(gfx_a_sprite_lists_what_each_placement_does_frame_by_frame) {
  const Bytes own = cat({
      // Places character 0x0102 at depth 1, with a matrix.
      tag(gfx::PLACE_OBJECT_2, {0b110, 1, 0, 2, 1, 0}),
      // Replaces the character at depth 1 with 0x0003.
      tag(gfx::PLACE_OBJECT_2, {0b011, 1, 0, 3, 0}),
      // Places character 9 at depth 2 as a mask.
      tag(gfx::PLACE_OBJECT_2, {0x46, 2, 0, 9, 0}),
      tag(gfx::SHOW_FRAME, {}),
      // Moves the character at depth 1.
      tag(gfx::PLACE_OBJECT_2, {0b101, 1, 0, 0}),
      tag(gfx::REMOVE_OBJECT_2, {1, 0}),
      tag(gfx::PLACE_OBJECT_3, {0, 0, 4, 0}),
      tag(gfx::END, {}),
  });
  const Bytes sprite = cat({{5, 0, 2, 0}, own});
  const Bytes m = movie({tag(gfx::DEFINE_SPRITE, sprite), tag(gfx::END, {})});
  const auto parsed = Movie::parse(m);
  REQUIRE(parsed.has_value());
  const auto sprites = parsed->sprites();
  REQUIRE(sprites.has_value());
  const auto at = [](u16 frame, u16 depth, Change change) {
    return gfx::Placement{.frame = frame, .depth = depth, .change = change};
  };
  const std::vector<gfx::Sprite> expected = {gfx::Sprite{
      .id = 5,
      .placements =
          {
              at(0, 1, Change::place(0x0102)),
              at(0, 1, Change::replace(3)),
              at(0, 2, Change::mask(9)),
              at(1, 1, Change::modify()),
              at(1, 1, Change::remove()),
              at(1, 4, Change::unread()),
          },
  }};
  CHECK(*sprites == expected);
}

TEST(gfx_the_first_version_placement_and_removal_are_read) {
  // PlaceObject: a character, then a depth. RemoveObject: the same.
  const Bytes m = movie({
      tag(gfx::PLACE_OBJECT, {7, 0, 3, 0}),
      tag(gfx::SHOW_FRAME, {}),
      tag(gfx::REMOVE_OBJECT, {7, 0, 3, 0}),
      tag(gfx::END, {}),
  });
  const auto parsed = Movie::parse(m);
  REQUIRE(parsed.has_value());
  const auto timeline = parsed->timeline();
  REQUIRE(timeline.has_value());
  const std::vector<gfx::Placement> expected = {
      gfx::Placement{.frame = 0, .depth = 3, .change = Change::place(7)},
      gfx::Placement{.frame = 1, .depth = 3, .change = Change::remove()},
  };
  CHECK(*timeline == expected);
}

TEST(gfx_a_placement_too_short_for_its_fields_is_refused) {
  // Names a character, but its body ends after the depth.
  const Bytes own = cat({tag(gfx::PLACE_OBJECT_2, {0b10, 1, 0}), tag(gfx::END, {})});
  const Bytes sprite = cat({{5, 0, 1, 0}, own});
  const Bytes m = movie({
      tag(gfx::DEFINE_SPRITE, sprite),
      tag(gfx::PLACE_OBJECT_2, {0b10, 1}),
      tag(gfx::END, {}),
  });
  const auto parsed = Movie::parse(m);
  REQUIRE(parsed.has_value());
  CHECK(!parsed->sprites().has_value());
  CHECK(!parsed->timeline().has_value());
}

TEST(gfx_classes_are_read_name_by_name_and_a_cut_table_is_refused) {
  const Bytes table = cat({{2, 0, 5, 0}, text("first"), {0}, {6, 0}, text("second"), {0}});
  const Bytes good = movie({tag(gfx::SYMBOL_CLASS, table), tag(gfx::END, {})});
  const Bytes cut = movie({tag(gfx::SYMBOL_CLASS, Bytes(table.begin(), table.end() - 1)), tag(gfx::END, {})});
  const auto parsed = Movie::parse(good);
  REQUIRE(parsed.has_value());
  const auto classes = parsed->classes();
  REQUIRE(classes.has_value());
  REQUIRE(classes->size() == 2);
  const auto name = [&](usize i) { return Bytes((*classes)[i].second.begin(), (*classes)[i].second.end()); };
  CHECK((*classes)[0].first == 5 && name(0) == text("first"));
  CHECK((*classes)[1].first == 6 && name(1) == text("second"));
  const auto parsed_cut = Movie::parse(cut);
  REQUIRE(parsed_cut.has_value());
  CHECK(!parsed_cut->classes().has_value());
}

TEST(gfx_a_clockwise_triangle_is_filled_with_style_zero) {
  const auto written = shape_of(7, {0xFF, 0xFF, 0xFF, 0xFF}, {lines({0, 0}, {{20, 0}, {0, 20}, {0, 0}})});
  REQUIRE(written.has_value());
  CHECK(written->id == 7);
  const Bytes expected = {
      0x07, 0x00,              // the id
      0x30, 0x0A, 0x00, 0xA0,  // bounds 0..20 by 0..20 in 6-bit fields
      0x01, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x10,              // one solid fill, one fill bit
      0x0C, 0x27, 0x4A, 0x80, 0x69, 0xB1, 0x4D, 0x20, 0x58, 0x00,  // move, three lines, end
  };
  CHECK(written->bytes == expected);
}

TEST(gfx_a_curve_is_written_as_a_control_and_an_anchor_delta) {
  Contour<Point> leaf{.start = {10, 10}, .edges = {}};
  leaf.edges.push_back(Edge<Point>::curved({30, 10}, {30, 30}));
  leaf.edges.push_back(Edge<Point>::line({10, 10}));
  const auto written = shape_of(1, {0, 0, 0, 0xFF}, {leaf});
  REQUIRE(written.has_value());
  const Bytes expected = {
      0x01, 0x00,              // the id
      0x31, 0x4F, 0x14, 0xF0,  // bounds 10..30 by 10..30 in 6-bit fields
      0x01, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x10,              // one solid fill, one fill bit
      0x0C, 0xAA, 0x56, 0x45, 0x00, 0x01, 0x4D, 0x36, 0x58, 0x00,  // move, a curve, a line, end
  };
  CHECK(written->bytes == expected);
}

TEST(gfx_only_the_first_contour_sets_the_fill_and_every_contour_moves) {
  const auto triangle = shape_of(1, kNone, {lines({0, 0}, {{0, 20}, {20, 0}, {0, 0}})});
  const Contour<Point> outer = lines({0, 0}, {{0, 40}, {40, 40}, {40, 0}, {0, 0}});
  const Contour<Point> hole = lines({10, 10}, {{30, 10}, {30, 30}, {10, 30}, {10, 10}});
  const auto ring = shape_of(2, kNone, {hole, outer});
  REQUIRE(triangle.has_value() && ring.has_value());
  // Bounds of 6-bit fields take 4 bytes, of 7-bit fields 5.
  CHECK((record_flags(*triangle, 4) == std::vector<u32>{0b00011}));
  CHECK((record_flags(*ring, 5) == std::vector<u32>{0b00011, 0b00001}));
}

TEST(gfx_a_movie_with_a_button_says_so) {
  const Bytes plain = movie({tag(gfx::END, {})});
  const Bytes with_button = movie({tag(34, {1, 0, 0, 0, 0, 0}), tag(gfx::END, {})});
  const auto a = Movie::parse(plain);
  const auto b = Movie::parse(with_button);
  REQUIRE(a.has_value() && b.has_value());
  CHECK(!a->defines_buttons());
  CHECK(b->defines_buttons());
}

TEST(gfx_an_outline_moves_into_other_points) {
  using Pair = std::array<double, 2>;
  const Contour<Point> contour = lines({1, 2}, {{3, 4}, {1, 2}});
  const Contour<Pair> moved =
      contour.map([](Point p) { return Pair{static_cast<double>(p.x) / 2.0, static_cast<double>(p.y)}; });
  CHECK((moved.start == Pair{0.5, 2.0}));
  const std::vector<Edge<Pair>> edges = {Edge<Pair>::line({1.5, 4.0}), Edge<Pair>::line({0.5, 2.0})};
  CHECK(moved.edges == edges);
  const std::vector<Pair> points = {{0.5, 2.0}, {1.5, 4.0}, {1.5, 4.0}, {0.5, 2.0}, {0.5, 2.0}};
  CHECK(moved.points() == points);
}

TEST(gfx_a_shape_without_contours_is_empty) {
  const auto written = shape_of(0x0102, {0, 0, 0, 0xFF}, {});
  REQUIRE(written.has_value());
  const Bytes expected = {0x02, 0x01, 0x08, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x10, 0x00};
  CHECK(written->bytes == expected);
}

TEST(gfx_an_edge_too_long_for_its_record_is_refused) {
  constexpr i32 kMax = std::numeric_limits<i32>::max();
  constexpr i32 kMin = std::numeric_limits<i32>::min();
  CHECK(!shape_of(1, kNone, {lines({0, 0}, {{1 << 16, 0}, {0, 0}})}).has_value());
  CHECK(!shape_of(1, kNone, {lines({kMax, 0}, {{kMin, 0}, {kMax, 0}})}).has_value());
}

TEST(gfx_a_contour_that_does_not_end_where_it_starts_is_refused) {
  CHECK(!shape_of(1, kNone, {lines({0, 0}, {{20, 0}, {0, 20}})}).has_value());
  CHECK(!shape_of(1, kNone, {lines({0, 0}, {})}).has_value());
}

TEST(gfx_a_header_names_a_movie_of_its_own_length) {
  const std::array<u8, 8> header = {'G', 'F', 'X', 0x0b, 0x20, 0, 0, 0};
  const std::array<u8, 8> compressed = {'C', 'F', 'X', 0x0b, 0x20, 0, 0, 0};
  CHECK(gfx::names_movie(header, 32));
  CHECK(!gfx::names_movie(header, 31));
  CHECK(!gfx::names_movie(compressed, 32));
}

TEST(gfx_truncated_movie_and_sprite_headers_are_refused) {
  // 9 bytes: valid magic and header length (9), a field width of 0, so the
  // first tag would be at 13, past the end.
  const Bytes truncated_movie = {'G', 'F', 'X', 0x0b, 0x09, 0, 0, 0, 0};
  CHECK(!Movie::parse(truncated_movie).has_value());
  // A sprite with only the 2-byte id and no 2-byte frame count.
  const Bytes truncated_sprite = movie({tag(gfx::DEFINE_SPRITE, {1, 0}), tag(gfx::END, {})});
  const auto parsed = Movie::parse(truncated_sprite);
  REQUIRE(parsed.has_value());
  CHECK(!parsed->sprites().has_value());
}
