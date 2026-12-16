// LARP_SKIP_COMPUTE's parser (rr.h detail::parse_skip_list): which items are
// program hashes and which are refused.
#include <string>
#include <vector>

#include "check.h"
#include "larp/gpu/rr.h"

using namespace larp;
namespace rr = larp::gpu::rr;

TEST(rr_skip_list_takes_hex16_items) {
  std::vector<std::string> bad;
  const auto got = rr::detail::parse_skip_list(" 191ecaed66eea3b1 ,559D9F0184E15FE3", &bad);
  REQUIRE(got.size() == 2);
  CHECK(got[0] == 0x191e'caed'66ee'a3b1ull);
  CHECK(got[1] == 0x559d'9f01'84e1'5fe3ull);
  CHECK(bad.empty());
}

TEST(rr_skip_list_refuses_other_items) {
  std::vector<std::string> bad;
  // too short, too long, not hex, a prefix, a sign; empty items and a repeat are dropped quietly
  const auto got = rr::detail::parse_skip_list(
      "abc,191ecaed66eea3b100,191ecaed66eea3bz,0x191ecaed66eea3,-91ecaed66eea3b1,,191ecaed66eea3b1,191ecaed66eea3b1",
      &bad);
  REQUIRE(got.size() == 1);
  CHECK(got[0] == 0x191e'caed'66ee'a3b1ull);
  CHECK(bad.size() == 5);
  CHECK(rr::detail::parse_skip_list("").empty());
  CHECK(rr::detail::parse_skip_list(" , ").empty());
}
