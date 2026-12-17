// DEFLATE edge cases with the verdicts zlib gives (see deflate.h). The bulk
// check against zlib-rs is the refdiff_sgd5 test (sgd5_golden.txt).
#include <array>
#include <string_view>
#include <vector>

#include "check.h"
#include "larp/formats/deflate.h"
#include "larp/game/sgd5.h"

using namespace larp;

namespace {
std::optional<std::vector<u8>> inf(std::vector<u8> in, usize expected) {
  return deflate::inflate_exact(in, expected);
}
}  // namespace

TEST(deflate_stored_fixed_and_errors) {
  // Final fixed block holding only end-of-block: the empty stream.
  CHECK(inf({0x03, 0x00}, 0).has_value());
  CHECK(!inf({0x03, 0x00}, 1).has_value());  // wrong size
  CHECK(!inf({0x03}, 0).has_value());        // truncated
  // Stored "abc" (final), plus trailing bytes, which are ignored.
  auto s = inf({0x01, 0x03, 0x00, 0xFC, 0xFF, 'a', 'b', 'c', 0x99}, 3);
  REQUIRE(s.has_value());
  CHECK((*s == std::vector<u8>{'a', 'b', 'c'}));
  CHECK(!inf({0x01, 0x03, 0x00, 0xFC, 0xFE, 'a', 'b', 'c'}, 3).has_value());  // LEN != ~NLEN
  CHECK(!inf({0x07, 0x00}, 0).has_value());  // block type 3
  // Fixed block "aaaaa" via a back-reference (zlib.compress(b"aaaaa") raw).
  auto a = inf({0x4B, 0x4C, 0x04, 0x02, 0x00}, 5);
  REQUIRE(a.has_value());
  CHECK((*a == std::vector<u8>(5, 'a')));
  CHECK(!inf({0x4B, 0x4C, 0x04, 0x02, 0x00}, 4).has_value());  // more output than expected
  // Distance 1 with nothing written yet: too far back.
  CHECK(!inf({0x03, 0x02, 0x00}, 3).has_value());
}

TEST(deflate_zlib_exact_requires_the_whole_stream_and_exact_output) {
  const std::vector<u8> stream = {0x78, 0x01, 0x01, 0x03, 0x00, 0xFC, 0xFF, 'a', 'b', 'c',
                                  0x02, 0x4D, 0x01, 0x27};
  std::array<u8, 4> out{};
  CHECK(deflate::zlib_inflate_exact(stream, out, 3) == 3);
  CHECK(std::string_view(reinterpret_cast<const char*>(out.data()), 3) == "abc");
  CHECK(!deflate::zlib_inflate_exact(stream, out, 2));
  auto trailing = stream;
  trailing.push_back(0);
  CHECK(!deflate::zlib_inflate_exact(trailing, out, 3));
  auto bad_checksum = stream;
  bad_checksum.back() ^= 1;
  CHECK(!deflate::zlib_inflate_exact(bad_checksum, out, 3));
}

TEST(sgd5_finds_records_by_marker) {
  std::vector<u8> f = {'S', 'G', 'D', '5', 5, 'P', 'S', '_', 'x', 0, 0x32};
  const u8 tail[] = {14, 0, 0, 0, 0xE7, 0xDC, 0x0D, 0x00, 14, 0, 0, 0, 0, 0, 0, 0, 0x03, 0x00};
  f.insert(f.end(), std::begin(tail), std::end(tail));
  CHECK(sgd5::is_sgd5(f));
  const auto r = sgd5::records(f);
  REQUIRE(r.size() == 1);
  CHECK(r[0].offset == 15);
  CHECK(r[0].kind == 0x32);
  CHECK(r[0].name.has_value() && *r[0].name == "PS_x");
  CHECK(r[0].unpack().has_value() && r[0].unpack()->empty());
}
