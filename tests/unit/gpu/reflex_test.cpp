// Reflex (reflex.rs): the Rust's test of LARP_REFLEX_SLEEP's values, and the
// port's own of the frames' numbers and the markers the driver is given,
// through functions standing in for NVAPI's.
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "check.h"
#include "larp/gpu/reflex.h"

using namespace larp;
namespace rx = larp::gpu::reflex;
namespace rd = larp::gpu::reflex::detail;

namespace {

std::vector<std::pair<u64, u32>> g_marks;
int g_modes = 0;
int g_sleeps = 0;
rd::SleepMode g_mode{};

i32 __cdecl fake_mode(void*, rd::SleepMode* mode) {
  g_mode = *mode;
  g_modes += 1;
  return 0;
}
i32 __cdecl fake_sleep(void*) {
  g_sleeps += 1;
  return 0;
}
i32 __cdecl fake_marker(void*, rd::Marker* marker) {
  g_marks.emplace_back(marker->frame, marker->kind);
  return marker->version == (88u | 1u << 16) ? 0 : 1;
}

void start() {
  g_marks.clear();
  g_modes = 0;
  g_sleeps = 0;
  rd::reset(rd::Api{false, nullptr, fake_mode, fake_sleep, fake_marker});
}

using Marks = std::vector<std::pair<u64, u32>>;

}  // namespace

TEST(gpu_reflex_sleep_defaults_on_and_honors_disable_values) {
  CHECK(rd::parse_sleep_enabled(std::nullopt));
  CHECK(rd::parse_sleep_enabled(""));
  CHECK(rd::parse_sleep_enabled("1"));
  CHECK(rd::parse_sleep_enabled("true"));
  CHECK(!rd::parse_sleep_enabled("0"));
  CHECK(!rd::parse_sleep_enabled("off"));
  CHECK(!rd::parse_sleep_enabled("FALSE"));
  CHECK(!rd::parse_sleep_enabled(" no "));
}

TEST(gpu_reflex_a_frame_from_tick_to_present) {
  start();
  rx::set(rx::Mode::Boost);
  CHECK(rx::status() == "Given to the driver at the title's next frame.");
  rx::tick_begin();
  // The mode was given first, with markers used.
  CHECK(g_modes == 1);
  CHECK(g_mode.version == (44u | 1u << 16));
  CHECK(g_mode.low_latency == 1 && g_mode.boost == 1 && g_mode.use_markers == 1 && g_mode.minimum_interval_us == 0);
  CHECK(rx::status().empty());
  rx::frame_built();
  rx::frame_built();  // a tick's second flip: nothing
  rx::tick_end();
  rx::frame_posted(0);
  rx::submit_begin();
  const u64 frame = rx::present_begin();
  CHECK(frame == 1);
  CHECK(rx::presenting() == 1);
  rx::present_end(frame);
  CHECK(g_marks == (Marks{{1, 0}, {1, 1}, {1, 2}, {1, 3}, {1, 4}, {1, 5}}));
  // A present with nothing posted takes a number of its own; a frame shown
  // again (its token set) is not posted.
  g_marks.clear();
  rx::frame_posted(7);
  rx::submit_begin();
  const u64 own = rx::present_begin();
  CHECK(own == 2);
  rx::present_end(own);
  CHECK(g_marks == (Marks{{2, 2}, {2, 3}, {2, 4}, {2, 5}}));
  // The line: the sleeps (one, if LARP_REFLEX_SLEEP does not turn it off), the presents.
  rd::set_slept(3000, 2000);
  const auto [sleeps, debug] = rd::lines();
  REQUIRE(debug.has_value());
  if (g_sleeps == 1) {
    REQUIRE(sleeps.has_value());
    CHECK(*sleeps ==
          "  Reflex: 1 sleeps before a game tick since the last line, 3.0 ms on average, the longest 2.0 ms");
  }
  CHECK(debug->find("presents with a tick's frame number 1 and with one of their own 1;") != std::string::npos);
  CHECK(debug->ends_with("calls refused 0"));
  // Off: nothing is marked, the present has no frame.
  rx::set(rx::Mode::Off);
  g_marks.clear();
  CHECK(rx::present_begin() == 0);
  CHECK(g_modes == 2 && g_mode.low_latency == 0);
  CHECK(g_marks.empty() && rx::presenting() == 0);
  CHECK(!rd::lines().second);
  rd::reset(std::nullopt);
}

TEST(gpu_reflex_posted_frames_past_four_were_not_run) {
  start();
  rx::set(rx::Mode::On);
  rx::submit_begin();  // gives the mode; frame 1
  for (int i = 0; i < 6; ++i) rx::frame_posted(0);  // frames 2 to 7: 2 and 3 fall out
  g_marks.clear();
  rx::submit_begin();
  CHECK(g_marks == (Marks{{4, 2}}));
  const auto debug = rd::lines().second;
  REQUIRE(debug.has_value());
  CHECK(debug->find("posted ones the submit thread did not 2;") != std::string::npos);
  CHECK(rd::debug_line({}).find("0 sleeps before a game tick, 0.0 ms on average") != std::string::npos);
  CHECK(!rd::sleeps_line({}));
  rd::reset(std::nullopt);
}

TEST(gpu_reflex_split_present_markers_order_submit_end_before_present_start) {
  start();
  rx::set(rx::Mode::On);
  rx::tick_begin();
  rx::frame_built();
  rx::tick_end();
  rx::frame_posted(0);
  rx::submit_begin();
  g_marks.clear();
  const u64 frame = rx::claim_present_frame();
  CHECK(frame == 1);
  CHECK(rx::presenting() == 1);
  CHECK(g_marks.empty());
  rx::mark_submit_end(frame);
  rx::mark_present_start(frame);
  rx::present_end(frame);
  CHECK(g_marks == (Marks{{1, 3}, {1, 4}, {1, 5}}));
  rd::reset(std::nullopt);
}

TEST(gpu_reflex_claim_present_frame_stays_strictly_monotonic) {
  start();
  rx::set(rx::Mode::On);
  rx::tick_begin();
  rx::frame_built();
  rx::tick_end();

  rx::submit_begin();
  const u64 first = rx::claim_present_frame();
  CHECK(first == 2);

  // Posting the older built frame (1) after frame 2 has already been claimed must not move backwards.
  rx::frame_posted(0);
  rx::submit_begin();
  const u64 second = rx::claim_present_frame();
  CHECK(second > first);

  rd::reset(std::nullopt);
}
