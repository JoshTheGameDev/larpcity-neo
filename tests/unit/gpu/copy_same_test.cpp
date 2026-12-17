// The LARP_COPY_SAME helper (gpu/copy_same.h): the fast64 content hash, the
// watched destination sample, and the map counts repeated payload at identical
// range (the same bytes as the last piece to the same destination range), by
// kind, dropping entries after 120 frames.
#include <string_view>

#include "check.h"
#include "larp/core/hash.h"
#include "larp/gpu/copy_same.h"

using namespace larp;
namespace cs = larp::gpu::copy_same;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

std::span<const u8> bytes_of(std::string_view s) {
  return std::span<const u8>(reinterpret_cast<const u8*>(s.data()), s.size());
}

}  // namespace

TEST(gpu_copy_same_hash_bytes) {
  const std::string_view text = "the quick brown fox jumps over the lazy dog";
  CK(cs::hash_bytes({}) == 0);
  CK(cs::hash_bytes(bytes_of(text)) != 0);
  CK(cs::hash_bytes(bytes_of(text)) == cs::hash_bytes(bytes_of(text)));
  CK(cs::hash_bytes(bytes_of(text)) == larp::fast64(bytes_of(text)));
  CK(cs::hash_bytes(bytes_of("aaaa")) != cs::hash_bytes(bytes_of("bbbb")));
}

TEST(gpu_copy_same_counts_same_and_kinds) {
  cs::reset_for_tests();
  cs::set_every_for_tests(1);
  const u64 a = cs::hash_bytes(bytes_of("aaaa"));
  const u64 b = cs::hash_bytes(bytes_of("bbbb"));
  const auto put = [](usize dst, u64 at, u64 len, usize cls, u64 hash) {
    cs::count(cls, len);
    cs::record(dst, at, len, cls, hash);
  };
  // First copy to a range: not the same as anything yet.
  put(0x100, 64, 4, 0, a);
  // Same range, same bytes: counted.
  put(0x100, 64, 4, 0, a);
  // Same range, different bytes: total only, then remembered as the last.
  put(0x100, 64, 4, 0, b);
  put(0x100, 64, 4, 0, b);
  // Destination resource, offset and size are all part of the key.
  put(0x200, 64, 4, 0, b);
  put(0x100, 65, 4, 0, b);
  put(0x100, 64, 5, 0, b);
  // Other kinds.
  put(0x100, 64, 4, 1, b);
  put(0x100, 64, 4, 1, b);
  put(0x300, 0, 9, 2, a);
  put(0x400, 1, 2, 3, a);
  put(0x400, 1, 2, 3, a);
  put(0x400, 1, 2, 4, a);  // out-of-range kind ignored

  const cs::Counts c = cs::advance(60);
  CK(c.copies[0] == 7 && c.bytes[0] == 29);
  CK(c.watched_copies[0] == 7 && c.watched_bytes[0] == 29);
  CK(c.same_copies[0] == 2 && c.same_bytes[0] == 8);
  CK(c.copies[1] == 2 && c.bytes[1] == 8);
  CK(c.watched_copies[1] == 2 && c.watched_bytes[1] == 8);
  CK(c.same_copies[1] == 2 && c.same_bytes[1] == 8);
  CK(c.copies[2] == 1 && c.bytes[2] == 9 && c.same_copies[2] == 0);
  CK(c.watched_copies[2] == 1 && c.watched_bytes[2] == 9);
  CK(c.copies[3] == 2 && c.bytes[3] == 4 && c.same_copies[3] == 1 && c.same_bytes[3] == 2);
  const cs::Counts empty = cs::advance(60);
  for (usize i = 0; i < cs::kClasses; ++i)
    CK(empty.copies[i] == 0 && empty.bytes[i] == 0 && empty.watched_copies[i] == 0 && empty.watched_bytes[i] == 0 &&
       empty.same_copies[i] == 0 && empty.same_bytes[i] == 0);
  cs::reset_for_tests();
}

TEST(gpu_copy_same_same_bytes_same_range_count_as_same) {
  cs::reset_for_tests();
  cs::set_every_for_tests(1);
  const u64 same = cs::hash_bytes(bytes_of("same"));
  const u64 diff = cs::hash_bytes(bytes_of("diff"));
  const auto put = [](u64 hash) {
    cs::count(0, 4);
    cs::record(0x500, 16, 4, 0, hash);
  };
  put(same);
  put(same);
  put(diff);
  const cs::Counts c = cs::advance(1);
  CK(c.copies[0] == 3 && c.bytes[0] == 12);
  CK(c.watched_copies[0] == 3 && c.watched_bytes[0] == 12);
  CK(c.same_copies[0] == 1 && c.same_bytes[0] == 4);
  cs::reset_for_tests();
}

TEST(gpu_copy_same_overlap_restore_counts_as_repeat) {
  cs::reset_for_tests();
  cs::set_every_for_tests(1);
  const u64 aaaa = cs::hash_bytes(bytes_of("AAAA"));
  const u64 bb = cs::hash_bytes(bytes_of("BB"));
  const auto put = [](u64 at, u64 len, u64 hash) {
    cs::count(0, len);
    cs::record(0x600, at, len, 0, hash);
  };
  // AAAA at 64, then BB at 66, then AAAA at 64 again on the same destination.
  // The third copy is not removable: while its bytes match the last copy at
  // the identical range, it restores bytes 66-67 that BB overwrote.
  put(64, 4, aaaa);
  put(66, 2, bb);
  put(64, 4, aaaa);
  const cs::Counts c = cs::advance(1);
  CK(c.copies[0] == 3 && c.bytes[0] == 10);
  CK(c.watched_copies[0] == 3 && c.watched_bytes[0] == 10);
  CK(c.same_copies[0] == 1 && c.same_bytes[0] == 4);
  cs::reset_for_tests();
}

TEST(gpu_copy_same_disjoint_restore_counts_as_repeat) {
  cs::reset_for_tests();
  cs::set_every_for_tests(1);
  const u64 aaaa = cs::hash_bytes(bytes_of("AAAA"));
  const u64 bb = cs::hash_bytes(bytes_of("BB"));
  const auto put = [](u64 at, u64 len, u64 hash) {
    cs::count(0, len);
    cs::record(0x600, at, len, 0, hash);
  };
  // AAAA at 64, then BB at 68, then AAAA at 64 again on the same destination.
  // Here the third copy is removable, but the counter deliberately does not
  // tell this case from the overlapping one above.
  put(64, 4, aaaa);
  put(68, 2, bb);
  put(64, 4, aaaa);
  const cs::Counts c = cs::advance(1);
  CK(c.copies[0] == 3 && c.bytes[0] == 10);
  CK(c.watched_copies[0] == 3 && c.watched_bytes[0] == 10);
  CK(c.same_copies[0] == 1 && c.same_bytes[0] == 4);
  cs::reset_for_tests();
}

TEST(gpu_copy_same_drops_stale_entries) {
  cs::reset_for_tests();
  cs::set_every_for_tests(1);
  const u64 a = cs::hash_bytes(bytes_of("same"));
  const u64 b = cs::hash_bytes(bytes_of("diff"));
  const auto put = [](u64 hash) {
    cs::count(0, 4);
    cs::record(1, 0, 4, 0, hash);
  };
  put(a);
  // Seen again before 120 frames: still remembered.
  (void)cs::advance(60);
  put(a);
  CK(cs::advance(60).same_copies[0] == 1);
  // Not seen for 120 frames: forgotten, so the next copy is not "same".
  CK(cs::advance(120).copies[0] == 0);
  put(a);
  const cs::Counts fresh = cs::advance(1);
  CK(fresh.copies[0] == 1 && fresh.same_copies[0] == 0);
  // A different hash after it is remembered too.
  put(b);
  CK(cs::advance(1).same_copies[0] == 0);
  put(b);
  CK(cs::advance(1).same_copies[0] == 1);
  cs::reset_for_tests();
}

TEST(gpu_copy_same_every_one_records_every_piece) {
  cs::reset_for_tests();
  cs::set_every_for_tests(1);
  CK(cs::every() == 1);
  const u64 h = cs::hash_bytes(bytes_of("same"));
  for (u64 i = 0; i < 64; ++i) {
    const usize dst = 0x1000 + static_cast<usize>(i % 8) * 0x100;
    const u64 at = (i % 4) * 64;
    CK(cs::watched(dst, at));
    cs::count(1, 16);
    cs::record(dst, at, 16, 1, h);
  }
  const cs::Counts c = cs::advance(1);
  CK(c.copies[1] == 64 && c.bytes[1] == 64 * 16);
  CK(c.watched_copies[1] == 64 && c.watched_bytes[1] == 64 * 16);
  // 8 destinations (at follows from dst), each seen 8 times with the same bytes: all but the first are same.
  CK(c.same_copies[1] == 56 && c.same_bytes[1] == 56 * 16);
  cs::reset_for_tests();
}

TEST(gpu_copy_same_watched_is_deterministic_and_samples_one_in_eight) {
  cs::reset_for_tests();
  cs::set_every_for_tests(8);
  u64 watched_count = 0;
  for (u64 i = 0; i < 8000; ++i) {
    const usize dst = 0x10000 + static_cast<usize>(i) * 256;
    const u64 at = i * 16;
    const bool first = cs::watched(dst, at);
    CK(first == cs::watched(dst, at));
    if (first) ++watched_count;
  }
  CK(watched_count >= 8000 / 16 && watched_count <= 8000 / 4);
  cs::reset_for_tests();
}

TEST(gpu_copy_same_totals_count_unwatched_but_same_only_from_watched) {
  cs::reset_for_tests();
  cs::set_every_for_tests(8);
  usize watched_dst = 0;
  usize unwatched_dst = 0;
  bool have_watched = false;
  bool have_unwatched = false;
  for (u64 i = 0; i < 100 && !(have_watched && have_unwatched); ++i) {
    const usize dst = 0x2000 + static_cast<usize>(i) * 64;
    if (cs::watched(dst, 0)) {
      if (!have_watched) {
        watched_dst = dst;
        have_watched = true;
      }
    } else if (!have_unwatched) {
      unwatched_dst = dst;
      have_unwatched = true;
    }
  }
  REQUIRE(have_watched && have_unwatched);
  const u64 h = cs::hash_bytes(bytes_of("same"));
  const auto add = [](usize dst, u64 at, u64 len, u64 hash) {
    cs::count(0, len);
    if (cs::watched(dst, at)) cs::record(dst, at, len, 0, hash);
  };
  // Repeating an unwatched destination is counted in the totals only.
  for (usize i = 0; i < 8; ++i) add(unwatched_dst, 0, 32, h);
  // Watched pieces are recorded: the second to the same range is same.
  add(watched_dst, 0, 32, h);
  add(watched_dst, 0, 32, h);
  const cs::Counts c = cs::advance(1);
  CK(c.copies[0] == 10 && c.bytes[0] == 10 * 32);
  CK(c.watched_copies[0] == 2 && c.watched_bytes[0] == 2 * 32);
  CK(c.same_copies[0] == 1 && c.same_bytes[0] == 32);
  cs::reset_for_tests();
}
