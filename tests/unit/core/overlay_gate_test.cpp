// The overlay gate: which foreground window means the mod menu has the input, and how long the hold
// runs once it does. The window system is not asked here - src/core/overlay_gate_win.cpp is the only
// place that asks it - so the rule and the timing are what these cover.
#include "check.h"
#include "larp/core/overlay_gate.h"

using namespace larp;
using namespace larp::overlay_gate;

TEST(overlay_gate_leaves_the_game_and_other_programs_alone) {
  CHECK(!foreground_is_overlay(true, true, false, true, true));  // the game's own window, whatever else
  CHECK(!foreground_is_overlay(true, true, false, false, false));
  CHECK(!foreground_is_overlay(true, false, true, true, true));  // the game's IME window or a tooltip
  CHECK(!foreground_is_overlay(false, false, false, true, true));  // somebody else's window, even named
  CHECK(!foreground_is_overlay(false, false, false, false, false));
}

TEST(overlay_gate_holds_its_own_window) {
  // Named as an overlay's class, or merely a layered/topmost window of this process over the game.
  CHECK(foreground_is_overlay(true, false, false, true, false));
  CHECK(foreground_is_overlay(true, false, false, false, true));
  CHECK(foreground_is_overlay(true, false, false, false, false) == false);  // an ordinary window of ours
}

TEST(overlay_gate_names_the_menus_it_knows) {
  CHECK(overlay_class_matches("kerosene"));
  CHECK(overlay_class_matches("keroseneoverlaywindow-v2"));  // a versioned class still hits
  CHECK(overlay_class_matches("vicehook"));
  CHECK(overlay_class_matches("asi overlay"));
  CHECK(!overlay_class_matches(""));
  CHECK(!overlay_class_matches("keros"));           // too short to be the name
  CHECK(!overlay_class_matches("window"));          // the game's own class
  CHECK(!overlay_class_matches("x_input_overlay"));
  CHECK(a_word_of("kerosene foo_bar", "foo_bar"));
  CHECK(!a_word_of("kerosene foo_bar", "foo"));     // a word, not a piece of one
}

TEST(overlay_gate_hold_needs_to_see_the_window_twice) {
  reset_for_tests();
  const u64 t0 = 1'000'000;
  sample_at_for_tests(true, t0);
  CHECK(!held_for_tests(t0));  // one sample is not enough
  sample_at_for_tests(true, t0 + 8'000);
  CHECK(held_for_tests(t0 + 8'000));
}

TEST(overlay_gate_hold_runs_on_after_the_last_sighting) {
  reset_for_tests();
  const u64 t0 = 2'000'000;
  sample_at_for_tests(true, t0);
  sample_at_for_tests(true, t0 + 8'000);  // seen twice: the hold now runs 30 ms past this
  CHECK(held_for_tests(t0 + 8'000));
  sample_at_for_tests(false, t0 + 16'000);
  CHECK(held_for_tests(t0 + 16'000));  // one sample that missed it does not hand the input back
  CHECK(held_for_tests(t0 + 30'000));  // still inside the hold that ran from the last sighting
  sample_at_for_tests(false, t0 + 45'000);
  CHECK(!held_for_tests(t0 + 45'000));  // past it: the title's input is back
}

TEST(overlay_gate_a_window_that_blinks_keeps_the_hold) {
  reset_for_tests();
  const u64 t0 = 3'000'000;
  sample_at_for_tests(true, t0);
  sample_at_for_tests(true, t0 + 8'000);
  CHECK(held_for_tests(t0 + 8'000));
  // The menu blinks for a sample and is seen again: the hold must never have been dropped.
  sample_at_for_tests(false, t0 + 16'000);
  CHECK(held_for_tests(t0 + 16'000));
  sample_at_for_tests(true, t0 + 24'000);
  CHECK(held_for_tests(t0 + 24'000));
  CHECK(held_for_tests(t0 + 40'000));  // re-seen, so the hold ran on from 24 ms
  sample_at_for_tests(false, t0 + 70'000);
  CHECK(!held_for_tests(t0 + 70'000));
}

TEST(overlay_gate_a_single_sighting_never_holds) {
  reset_for_tests();
  const u64 t0 = 4'000'000;
  sample_at_for_tests(true, t0);
  sample_at_for_tests(false, t0 + 8'000);
  sample_at_for_tests(false, t0 + 16'000);
  CHECK(!held_for_tests(t0 + 16'000));  // a window that lived for one sample changes nothing
}

TEST(overlay_gate_switches_off_leave_it_alone) {
  set_switches_for_tests(false, true);  // LARP_OVERLAY_GATE=0
  const u64 t0 = 5'000'000;
  sample_at_for_tests(true, t0);
  sample_at_for_tests(true, t0 + 8'000);
  CHECK(!held());  // the gate is off, so the title keeps its input whatever the windows say
  set_switches_for_tests(true, true);
  reset_for_tests();
}
