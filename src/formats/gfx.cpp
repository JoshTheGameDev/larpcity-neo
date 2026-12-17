// UI movies (port of larp-formats gfx.rs, 06c7b857); see gfx.h.
#include "larp/formats/gfx.h"

#include <algorithm>
#include <bit>
#include <limits>

namespace larp::gfx {
namespace {

/// A tag header's length field when the real length follows as a `u32`.
constexpr u16 LONG_TAG = 0x3F;
/// `PlaceObject2` flags: the placement changes the character at its depth,
/// and it names a character.
constexpr u8 PLACE_MOVES = 1;
constexpr u8 PLACE_NAMES_CHARACTER = 2;
/// A `PlaceObject2` flag: the placed character is a mask over deeper ones.
constexpr u8 PLACE_CLIPS = 0x40;
/// Style change flags of a shape record.
constexpr u32 MOVE_TO = 0b00001;
constexpr u32 FILL_STYLE_0 = 0b00010;
/// The widest signed field a shape's bounds or a move can have, bits.
constexpr u32 WIDEST_FIELD_BITS = 31;
/// The widest signed delta an edge can have, bits (a 4-bit count plus 2).
constexpr u32 WIDEST_EDGE_BITS = 17;

std::optional<u16> u16_at(std::span<const u8> bytes, usize at) {
  if (at > bytes.size() || bytes.size() - at < 2) return std::nullopt;
  return static_cast<u16>(bytes[at] | (bytes[at + 1] << 8));
}

std::optional<u32> u32_at(std::span<const u8> bytes, usize at) {
  if (at > bytes.size() || bytes.size() - at < 4) return std::nullopt;
  return static_cast<u32>(bytes[at]) | (static_cast<u32>(bytes[at + 1]) << 8) |
         (static_cast<u32>(bytes[at + 2]) << 16) | (static_cast<u32>(bytes[at + 3]) << 24);
}

std::optional<usize> checked_add(usize a, usize b) {
  if (a > std::numeric_limits<usize>::max() - b) return std::nullopt;
  return a + b;
}

std::span<const u8> body_of(std::span<const u8> bytes, const Tag& tag) {
  return bytes.subspan(tag.body_start, tag.body_end - tag.body_start);
}

/// The placements among `tags` of `bytes`, frame by frame. nullopt when a
/// placement's body is too short for its fields.
std::optional<std::vector<Placement>> placements(std::span<const u8> bytes, std::span<const Tag> list) {
  std::vector<Placement> found;
  u16 frame = 0;
  for (const Tag& tag : list) {
    if (tag.body_start > tag.body_end || tag.body_end > bytes.size()) return std::nullopt;
    const std::span<const u8> body = body_of(bytes, tag);
    std::optional<u16> depth;
    Change change;
    switch (tag.code) {
      case SHOW_FRAME:
        if (frame != 0xFFFF) ++frame;
        continue;
      // A character, then a depth.
      case PLACE_OBJECT: {
        const std::optional<u16> character = u16_at(body, 0);
        if (!character) return std::nullopt;
        depth = u16_at(body, 2);
        change = Change::place(*character);
        break;
      }
      // Flags, a depth, then the character when the flags name one.
      case PLACE_OBJECT_2: {
        if (body.empty()) return std::nullopt;
        const u8 flags = body[0];
        const bool moves = (flags & PLACE_MOVES) != 0;
        if ((flags & PLACE_NAMES_CHARACTER) != 0) {
          const std::optional<u16> character = u16_at(body, 3);
          if (!character) return std::nullopt;
          change = moves ? Change::replace(*character)
                         : (flags & PLACE_CLIPS) != 0 ? Change::mask(*character) : Change::place(*character);
        } else {
          change = Change::modify();
        }
        depth = u16_at(body, 1);
        break;
      }
      // Two bytes of flags, then a depth.
      case PLACE_OBJECT_3:
        depth = u16_at(body, 2);
        change = Change::unread();
        break;
      // A character, then a depth; or the depth alone.
      case REMOVE_OBJECT:
        depth = u16_at(body, 2);
        change = Change::remove();
        break;
      case REMOVE_OBJECT_2:
        depth = u16_at(body, 0);
        change = Change::remove();
        break;
      default:
        continue;
    }
    if (!depth) return std::nullopt;
    found.push_back(Placement{.frame = frame, .depth = *depth, .change = change});
  }
  return found;
}

/// A shape's look from the bytes after its id: the bounds (a 5-bit field
/// width, then x min, x max, y min, y max), then the fill styles (a count,
/// `0xFF` and a `u16` for a long one; a solid one is a type 0 and RGBA).
std::optional<ShapeLook> look(std::span<const u8> bytes) {
  if (bytes.empty()) return std::nullopt;
  const u32 width = static_cast<u32>(bytes[0] >> 3);
  const auto field = [&](u32 index) -> std::optional<i32> {
    const u32 start = 5 + index * width;
    u32 value = 0;
    for (u32 bit = start; bit < start + width; ++bit) {
      const usize byte = bit / 8;
      if (byte >= bytes.size()) return std::nullopt;
      value = (value << 1) | static_cast<u32>((bytes[byte] >> (7 - bit % 8)) & 1);
    }
    // Sign-extended from the field's top bit; a field of no bits is 0.
    const u32 unused = 32 - std::max<u32>(width, 1);
    return static_cast<i32>(value << unused) >> unused;
  };
  const std::optional<i32> left = field(0), right = field(1), top = field(2), bottom = field(3);
  if (!left || !right || !top || !bottom) return std::nullopt;
  usize at = (5 + 4 * width + 7) / 8;
  if (at >= bytes.size()) return std::nullopt;
  u16 count = bytes[at];
  if (count == 0xFF) {
    at += 2;
    const std::optional<u16> wide = u16_at(bytes, at - 1);
    if (!wide) return std::nullopt;
    count = *wide;
  }
  std::optional<std::array<u8, 4>> rgba;
  if (count >= 1 && at + 1 < bytes.size() && bytes[at + 1] == 0) {
    if (at + 2 > bytes.size() || bytes.size() - (at + 2) < 4) return std::nullopt;
    rgba = std::array<u8, 4>{bytes[at + 2], bytes[at + 3], bytes[at + 4], bytes[at + 5]};
  }
  return ShapeLook{.low = Point{*left, *top}, .high = Point{*right, *bottom}, .rgba = rgba};
}

/// Bits written most significant first.
struct Bits {
  std::vector<u8> bytes;
  /// Bits still free in the last byte.
  u32 free = 0;

  void put(u32 value, u32 count) {
    for (u32 bit = count; bit-- > 0;) {
      if (free == 0) {
        bytes.push_back(0);
        free = 8;
      }
      --free;
      if (!bytes.empty()) bytes.back() = static_cast<u8>(bytes.back() | (((value >> bit) & 1) << free));
    }
  }

  void put_signed(i32 value, u32 count) { put(static_cast<u32>(value), count); }
};

/// The bits a signed field needs to hold every value.
u32 field_bits(std::span<const i32> values) {
  if (values.empty()) return 1;
  u32 most = 0;
  for (const i32 value : values) {
    most = std::max(most, 33 - static_cast<u32>(std::countl_zero(static_cast<u32>(value ^ (value >> 31)))));
  }
  return most;
}

std::optional<std::array<i32, 2>> delta(Point from, Point to) {
  const i64 dx = static_cast<i64>(to.x) - from.x;
  const i64 dy = static_cast<i64>(to.y) - from.y;
  const i64 low = std::numeric_limits<i32>::min(), high = std::numeric_limits<i32>::max();
  if (dx < low || dx > high || dy < low || dy > high) return std::nullopt;
  return std::array<i32, 2>{static_cast<i32>(dx), static_cast<i32>(dy)};
}

}  // namespace

std::optional<std::vector<Tag>> tags(std::span<const u8> bytes, usize start, usize end) {
  if (start > end || end > bytes.size()) return std::nullopt;
  std::vector<Tag> found;
  usize at = start;
  while (at < end) {
    const std::optional<u16> head = u16_at(bytes, at);
    if (!head) return std::nullopt;
    const u16 code = static_cast<u16>(*head >> 6);
    usize body = 0;
    usize len = 0;
    if ((*head & LONG_TAG) == LONG_TAG) {
      const std::optional<u32> wide = u32_at(bytes, at + 2);
      if (!wide) return std::nullopt;
      body = at + 6;
      len = *wide;
    } else {
      body = at + 2;
      len = static_cast<usize>(*head & LONG_TAG);
    }
    const std::optional<usize> tag_end = checked_add(body, len);
    if (!tag_end || *tag_end > end) return std::nullopt;
    found.push_back(Tag{.code = code, .start = at, .body_start = body, .body_end = *tag_end});
    if (code == END) break;
    at = *tag_end;
  }
  return found;
}

bool names_movie(std::span<const u8, HEADER_BYTES> header, usize len) noexcept {
  if (header[0] != 'G' || header[1] != 'F' || header[2] != 'X') return false;
  const u32 length = static_cast<u32>(header[4]) | (static_cast<u32>(header[5]) << 8) |
                     (static_cast<u32>(header[6]) << 16) | (static_cast<u32>(header[7]) << 24);
  return static_cast<usize>(length) == len;
}

std::optional<Movie> Movie::parse(std::span<const u8> bytes) {
  if (bytes.size() < HEADER_BYTES || !names_movie(bytes.first<HEADER_BYTES>(), bytes.size())) return std::nullopt;
  // The frame rectangle: a 5-bit field width, then four fields; the frame
  // rate and the frame count follow it.
  if (bytes.size() < 9) return std::nullopt;
  const usize field_width = static_cast<usize>(bytes[8] >> 3);
  const usize first = 8 + (5 + 4 * field_width + 7) / 8 + 4;
  std::optional<std::vector<Tag>> list = gfx::tags(bytes, first, bytes.size());
  // A well-formed movie ends with an END tag. `tags()` also serves callers
  // parsing bounded tag ranges, where EOF can be intentional; at the movie
  // boundary, reaching EOF without END means the stream was truncated.
  if (!list || list->empty() || list->back().code != END) return std::nullopt;
  Movie movie;
  movie.bytes_ = bytes;
  movie.first_ = first;
  movie.tags_ = std::move(*list);
  for (const Tag& tag : movie.tags_) {
    if (tag.code != DEFINE_SHAPE_3) continue;
    if (const std::optional<u16> id = u16_at(body_of(bytes, tag), 0)) ++movie.shape_counts_[*id];
  }
  return movie;
}

std::optional<ShapeLook> Movie::shape_look(u16 id) const {
  const auto count = shape_counts_.find(id);
  if (count == shape_counts_.end() || count->second != 1) return std::nullopt;
  for (const Tag& tag : tags_) {
    if (tag.code != DEFINE_SHAPE_3) continue;
    const std::span<const u8> body = body_of(bytes_, tag);
    if (u16_at(body, 0) == std::optional<u16>(id)) return look(body.subspan(2));
  }
  return std::nullopt;
}

bool Movie::defines_buttons() const noexcept {
  return std::ranges::any_of(tags_,
                             [](const Tag& tag) { return tag.code == DEFINE_BUTTON || tag.code == DEFINE_BUTTON_2; });
}

std::optional<std::vector<Placement>> Movie::timeline() const { return placements(bytes_, tags_); }

std::optional<std::vector<Sprite>> Movie::sprites() const {
  std::vector<Sprite> found;
  for (const Tag& tag : tags_) {
    if (tag.code != DEFINE_SPRITE) continue;
    const std::span<const u8> body = body_of(bytes_, tag);
    const std::optional<std::vector<Tag>> own = gfx::tags(body, 4, body.size());
    if (!own || own->empty() || own->back().code != END) return std::nullopt;
    const std::optional<u16> id = u16_at(body, 0);
    if (!id) return std::nullopt;
    std::optional<std::vector<Placement>> placed = placements(body, *own);
    if (!placed) return std::nullopt;
    found.push_back(Sprite{.id = *id, .placements = std::move(*placed)});
  }
  return found;
}

std::optional<std::vector<std::pair<u16, std::span<const u8>>>> Movie::classes() const {
  std::vector<std::pair<u16, std::span<const u8>>> found;
  for (const Tag& tag : tags_) {
    if (tag.code != SYMBOL_CLASS) continue;
    const std::span<const u8> body = body_of(bytes_, tag);
    const std::optional<u16> count = u16_at(body, 0);
    if (!count) return std::nullopt;
    std::span<const u8> rest = body.subspan(2);
    for (u16 i = 0; i < *count; ++i) {
      const std::optional<u16> id = u16_at(rest, 0);
      if (!id) return std::nullopt;
      const std::span<const u8> named = rest.subspan(2);
      const auto nul = std::ranges::find(named, u8{0});
      if (nul == named.end()) return std::nullopt;
      const usize end = static_cast<usize>(nul - named.begin());
      found.emplace_back(*id, named.first(end));
      rest = named.subspan(end + 1);
    }
  }
  return found;
}

std::optional<std::vector<u8>> Movie::replace_shapes(std::span<const ShapeBody> bodies) const {
  std::unordered_map<u16, const ShapeBody*> by_id;
  by_id.reserve(bodies.size());
  for (const ShapeBody& body : bodies) {
    const auto count = shape_counts_.find(body.id);
    if (count == shape_counts_.end() || count->second != 1) return std::nullopt;
    if (!by_id.emplace(body.id, &body).second) return std::nullopt;
  }
  std::vector<u8> out;
  out.reserve(bytes_.size());
  if (first_ > bytes_.size()) return std::nullopt;
  out.insert(out.end(), bytes_.begin(), bytes_.begin() + static_cast<std::ptrdiff_t>(first_));
  const auto put_u32 = [&out](u32 value) {
    for (int shift = 0; shift < 32; shift += 8) out.push_back(static_cast<u8>(value >> shift));
  };
  for (const Tag& tag : tags_) {
    const ShapeBody* replacement = nullptr;
    if (tag.code == DEFINE_SHAPE_3) {
      if (const std::optional<u16> id = u16_at(body_of(bytes_, tag), 0)) {
        if (const auto found = by_id.find(*id); found != by_id.end()) replacement = found->second;
      }
    }
    if (replacement != nullptr) {
      const u16 head = static_cast<u16>((DEFINE_SHAPE_3 << 6) | LONG_TAG);
      out.push_back(static_cast<u8>(head));
      out.push_back(static_cast<u8>(head >> 8));
      if (replacement->bytes.size() > std::numeric_limits<u32>::max()) return std::nullopt;
      put_u32(static_cast<u32>(replacement->bytes.size()));
      out.insert(out.end(), replacement->bytes.begin(), replacement->bytes.end());
    } else {
      out.insert(out.end(), bytes_.begin() + static_cast<std::ptrdiff_t>(tag.start),
                 bytes_.begin() + static_cast<std::ptrdiff_t>(tag.body_end));
    }
  }
  if (out.size() > std::numeric_limits<u32>::max() || out.size() < 8) return std::nullopt;
  const u32 len = static_cast<u32>(out.size());
  for (usize i = 0; i < 4; ++i) out[4 + i] = static_cast<u8>(len >> (8 * i));
  return out;
}

std::optional<ShapeBody> shape(u16 id, std::array<u8, 4> rgba, std::span<const Contour<Point>> contours) {
  for (const Contour<Point>& contour : contours) {
    if (!contour.closed()) return std::nullopt;
  }
  std::array<i32, 4> bounds{0, 0, 0, 0};
  bool any = false;
  for (const Contour<Point>& contour : contours) {
    for (const Point p : contour.points()) {
      if (!any) {
        bounds = {p.x, p.x, p.y, p.y};
        any = true;
        continue;
      }
      bounds[0] = std::min(bounds[0], p.x);
      bounds[1] = std::max(bounds[1], p.x);
      bounds[2] = std::min(bounds[2], p.y);
      bounds[3] = std::max(bounds[3], p.y);
    }
  }
  Bits bits;
  bits.bytes = {static_cast<u8>(id), static_cast<u8>(id >> 8)};
  const u32 bounds_bits = field_bits(bounds);
  if (bounds_bits > WIDEST_FIELD_BITS) return std::nullopt;
  bits.put(bounds_bits, 5);
  for (const i32 value : bounds) bits.put_signed(value, bounds_bits);
  // Byte-aligned from here: one solid fill style, no line styles, then one
  // fill-index bit and no line-index bits.
  bits.free = 0;
  bits.bytes.insert(bits.bytes.end(), {u8{1}, u8{0}});
  bits.bytes.insert(bits.bytes.end(), rgba.begin(), rgba.end());
  bits.bytes.insert(bits.bytes.end(), {u8{0}, u8{0x10}});
  bool first = true;
  for (const Contour<Point>& contour : contours) {
    bits.put(0, 1);
    bits.put(first ? (FILL_STYLE_0 | MOVE_TO) : MOVE_TO, 5);
    const std::array<i32, 2> origin{contour.start.x, contour.start.y};
    const u32 move_bits = field_bits(origin);
    bits.put(move_bits, 5);
    bits.put_signed(contour.start.x, move_bits);
    bits.put_signed(contour.start.y, move_bits);
    if (first) bits.put(1, 1);
    first = false;
    Point at = contour.start;
    for (const Edge<Point>& edge : contour.edges) {
      std::array<i32, 4> deltas{};
      usize count = 0;
      if (!edge.curve) {
        const std::optional<std::array<i32, 2>> line = delta(at, edge.to);
        if (!line) return std::nullopt;
        if ((*line)[0] == 0 && (*line)[1] == 0) continue;
        deltas = {(*line)[0], (*line)[1], 0, 0};
        count = 2;
      } else {
        const std::optional<std::array<i32, 2>> control = delta(at, edge.control);
        if (!control) return std::nullopt;
        const std::optional<std::array<i32, 2>> anchor = delta(edge.control, edge.to);
        if (!anchor) return std::nullopt;
        deltas = {(*control)[0], (*control)[1], (*anchor)[0], (*anchor)[1]};
        count = 4;
      }
      const std::span<const i32> used(deltas.data(), count);
      const u32 edge_bits = std::max<u32>(field_bits(used), 2);
      if (edge_bits > WIDEST_EDGE_BITS) return std::nullopt;
      // An edge record: straight or curved, the deltas' width less two, and
      // for a straight edge its general form (both deltas).
      bits.put(edge.curve ? 0b10u : 0b11u, 2);
      bits.put(edge_bits - 2, 4);
      if (!edge.curve) bits.put(1, 1);
      for (const i32 value : used) bits.put_signed(value, edge_bits);
      at = edge.to;
    }
  }
  // The end record: a non-edge record with no flags.
  bits.put(0, 6);
  return ShapeBody{.id = id, .bytes = std::move(bits.bytes)};
}

}  // namespace larp::gfx
