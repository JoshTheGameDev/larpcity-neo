// BCPack against the Rust decoder: the first 300 cases of the refdiff
// generator, results recorded from crates/larp-formats (see design/PROGRESS.md).
#include <algorithm>
#include <memory>
#include <span>
#include <vector>

#include "check.h"
#include "larp/core/hash.h"
#include "larp/formats/bcpack.h"

using namespace larp;

namespace {
struct Golden { u64 index; bool ok; const char* hash; };
constexpr Golden kGolden[] = {
#include "formats_bcpack_golden.inc"
};
}  // namespace

TEST(bcpack_matches_rust_decoder) {
  auto t = bcpack::builtin();
  REQUIRE(t.has_value());
  const u8 formats[] = {1, 3, 4, 5, 6, 7};
  u64 s = 0x1181;
  auto next = [&] { s += 0x9e3779b97f4a7c15ULL; return mix64(s); };
  usize checked = 0;
  for (const Golden& g : kGolden) {
    const u8 bc = formats[next() % 6];
    const usize block = (bc == 1 || bc == 4) ? 8 : 16;
    const usize blocks = 1 + static_cast<usize>(next() % 96);
    const usize len = static_cast<usize>(next() % 6000);
    const bool small = next() % 4 == 0;
    std::vector<u8> src(len);
    for (auto& b : src) { const u8 v = static_cast<u8>(next()); b = small ? static_cast<u8>(v & 0x0F) : v; }
    std::vector<u8> dst(blocks * block, 0);
    auto r = bcpack::decode(bc, src, dst, **t);
    CHECK(r.has_value() == g.ok);
    if (r && g.ok) CHECK(hex_view(to_hex(blake3_128(dst))) == g.hash);
    ++checked;
  }
  CHECK(checked == 300);
}

// The lanes decoded together (AVX2) against the lanes one at a time: the same bytes and the same failures,
// on random streams, on streams that decode, and on those cut short or damaged at one byte. With both
// readings of the BC7 dictionary. (Where the processor has no AVX2 both runs take the plain path.)
TEST(bcpack_wide_lanes_equal_plain_lanes) {
  struct Restore {
    ~Restore() { bcpack::detail::lanes_for_tests(-1); }
  } restore;
  const u8 formats[] = {1, 3, 4, 5, 6, 7};
  u64 s = 0xbc9a;
  auto next = [&] { s += 0x9e3779b97f4a7c15ULL; return mix64(s); };
  usize decoded = 0, failed = 0;
  for (const bool old_bc7 : {false, true}) {
    auto parsed = bcpack::parse_with(bcpack::builtin_blob(), old_bc7);
    REQUIRE(parsed.has_value());
    const std::unique_ptr<bcpack::Tables, void (*)(bcpack::Tables*)> t(*parsed, bcpack::destroy);
    auto both = [&](u8 bc, std::span<const u8> src, usize blocks) {
      const usize block = (bc == 1 || bc == 4) ? 8 : 16;
      std::vector<u8> plain(blocks * block, 0xA5), wide(blocks * block, 0xA5);
      bcpack::detail::lanes_for_tests(0);
      const auto a = bcpack::decode(bc, src, plain, *t);
      bcpack::detail::lanes_for_tests(-1);
      const auto b = bcpack::decode(bc, src, wide, *t);
      CHECK(a.has_value() == b.has_value());
      CHECK(plain == wide);
      if (bc == 1 || bc == 7) {
        std::vector<u8> packed(blocks * block, 0xA5);
        bcpack::detail::lanes_for_tests(1);
        const auto result = bcpack::decode(bc, src, packed, *t);
        CHECK(a.has_value() == result.has_value());
        CHECK(plain == packed);
      }
      a ? ++decoded : ++failed;
      return a.has_value();
    };
    for (usize i = 0; i < 1500; ++i) {
      const u8 bc = formats[next() % 6];
      const usize blocks = 1 + static_cast<usize>(next() % 300);
      const usize len = static_cast<usize>(next() % 12000);
      const u64 kind = next() % 4;
      std::vector<u8> src(len);
      for (auto& b : src) {
        const u8 v = static_cast<u8>(next());
        b = kind == 0 ? static_cast<u8>(v & 0x0F) : kind == 1 ? static_cast<u8>(v & 0x3F) : v;
      }
      if (both(bc, src, blocks) && len > 2) {
        // A stream that decodes: cut short, and with one byte changed.
        both(bc, std::span<const u8>(src).first(static_cast<usize>(next() % len)), blocks);
        src[static_cast<usize>(next() % len)] ^= static_cast<u8>(1u << (next() % 8));
        both(bc, src, blocks);
      }
    }
  }
  CHECK(decoded > 100);
  CHECK(failed > 100);
}

// The records buffer is not cleared before the lanes fill it: a decode that
// fails in the lanes leaves it untouched, and a decode that succeeds
// overwrites every byte (poisoning it between two runs leaves the output
// byte-identical).
TEST(bcpack_decode_does_not_clear_records) {
  auto t = bcpack::builtin();
  REQUIRE(t.has_value());
  const std::vector<u8> empty;
  std::vector<u8> dst(8, 0);
  CHECK(!bcpack::decode(1, empty, dst, **t).has_value());
  {
    const std::span<u8> records = bcpack::detail::records_for_tests();
    REQUIRE(records.size() >= 12);
    std::fill(records.begin(), records.end(), u8{0x5A});
  }
  CHECK(!bcpack::decode(1, empty, dst, **t).has_value());
  CHECK(bcpack::detail::records_for_tests()[0] == 0x5A);

  const u8 formats[] = {1, 3, 4, 5, 6, 7};
  u64 s = 0x1181;
  auto next = [&] { s += 0x9e3779b97f4a7c15ULL; return mix64(s); };
  bool decoded = false;
  for (const Golden& g : kGolden) {
    const u8 bc = formats[next() % 6];
    const usize block = (bc == 1 || bc == 4) ? 8 : 16;
    const usize blocks = 1 + static_cast<usize>(next() % 96);
    const usize len = static_cast<usize>(next() % 6000);
    const bool small = next() % 4 == 0;
    std::vector<u8> src(len);
    for (auto& b : src) { const u8 v = static_cast<u8>(next()); b = small ? static_cast<u8>(v & 0x0F) : v; }
    std::vector<u8> first(blocks * block, 0);
    const auto r = bcpack::decode(bc, src, first, **t);
    CHECK(r.has_value() == g.ok);
    if (!r) continue;
    const std::span<u8> records = bcpack::detail::records_for_tests();
    REQUIRE(!records.empty());
    std::fill(records.begin(), records.end(), u8{0xA5});
    std::vector<u8> second(blocks * block, 0);
    CHECK(bcpack::decode(bc, src, second, **t).has_value());
    CHECK(second == first);
    decoded = true;
    break;
  }
  CHECK(decoded);
}

TEST(bcpack_rejects_bad_tables_and_format) {
  std::vector<u8> wrong(100);
  CHECK(!bcpack::parse(wrong).has_value());
  auto t = bcpack::builtin();
  REQUIRE(t.has_value());
  std::vector<u8> src(64, 0), dst(16, 0);
  CHECK(!bcpack::decode(2, src, dst, **t).has_value());  // BC2 is not supported
}
