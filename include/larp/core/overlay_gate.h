// The overlay window's hold on the input. A mod menu (Kerosene, through ViceHook) paints its window
// over the game and takes keyboard focus with it; the title is never told, so the game keeps playing
// behind the menu while a page is being read. This holds the title's input - and its frame generation,
// whose history a menu page breaks - for as long as the overlay has the screen, and returns both once
// the overlay closes.
//
// The rule and the hold's timing are here; the probe of the window system is in overlay_gate_win.cpp, so
// the rule can be tested without a desktop.
#pragma once

#include <atomic>
#include <string>
#include <string_view>

#include "larp/core/base.h"

namespace larp::overlay_gate {

// How the current answer was reached, for the log.
enum Source : u32 {
  none = 0,
  named_window = 1u << 0,  // the foreground window is one of the overlay's own classes
  layered_topmost = 1u << 1,  // ...or a layered, topmost window of this process over the game
};

// What the platform's probe found.
namespace platform {
struct Probe {
  bool raw = false;  // an overlay window of this process has the screen now
  u32 source = none;
  std::string window;  // what it was, for the log
};

[[nodiscard]] Probe probe() noexcept;
void forget() noexcept;  // the tests, and a rebuild of the cached window handles

// LARP_OVERLAY_DIAG=1: the platform's side calls this with a short description of each window it found
// in front while the game did not have the screen, so a menu that does not match - and so does not
// hold the input - can still be seen in the log.
[[nodiscard]] bool diagnostics() noexcept;
void note_front_window(std::string_view text) noexcept;
}  // namespace platform

// The game's own window, as a number (an HWND), 0 until the layer knows it: the probe needs it to tell
// the game's window from an overlay window of the same process. larp-core does not know about the GPU
// layer that owns the window, so the layer gives the gate a way to ask, the same way it gives the
// input its hooks. Without it the gate simply never holds, which is the safe answer.
inline std::atomic<u64> g_game_window{0};
[[nodiscard]] inline u64 game_window_number() noexcept { return g_game_window.load(std::memory_order_relaxed); }
/// Says which window is the game's (an HWND as a number). Called by the GPU layer when it makes the
/// window the swap chain presents to.
inline void set_game_window(u64 window) noexcept { g_game_window.store(window, std::memory_order_relaxed); }

/// Whether a foreground window means the overlay has the input rather than the game: a window of the
/// game's own process that is neither the game window nor its child, and that is either named as one
/// of the overlay's windows or layered and topmost over it. A window of another process is somebody
/// else's and is left alone: a screen recorder's or the shell's foreground window is not this overlay,
/// and holding the title's input for it would leave the game unresponsive whenever anything else took
/// the screen.
[[nodiscard]] constexpr bool foreground_is_overlay(bool of_this_process, bool is_game_window,
                                                   bool is_child_of_game_window,
                                                   bool named_overlay_window,
                                                   bool layered_and_topmost) noexcept {
  if (!of_this_process || is_game_window) return false;
  if (is_child_of_game_window) return false;  // the game's own child window: the game keeps its input
  return named_overlay_window || layered_and_topmost;
}

/// The class names a mod menu's overlay window is drawn with, matched as a prefix so a versioned class
/// still hits. Lower-cased, as Windows' class names compare without case. LARP_OVERLAY_WINDOW adds more.
inline constexpr std::string_view kOverlayClassHeads[] = {
    "kerosene",       // Kerosene
    "vicehook",       // ViceHook itself
    "asi overlay",    // "ASI Overlay"
    "overlay",        // a plain "Overlay" class
    "menuloader",     // Script-Hook-style menus
    "xinput overlay",
    "nightram",
};

/// Whether a lower-cased window class name is one of the overlay's, matched as a prefix.
[[nodiscard]] constexpr bool overlay_class_matches(std::string_view name) noexcept {
  for (const std::string_view head : kOverlayClassHeads) {
    if (name.size() >= head.size() && name.compare(0, head.size(), head) == 0) return true;
  }
  return false;
}

/// Whether `word` is one of the `list`'s words, the list space separated and padded by the caller.
[[nodiscard]] constexpr bool a_word_of(std::string_view list, std::string_view word) noexcept {
  if (word.empty()) return false;
  const std::string padded = std::string{" "} + std::string{list} + " ";
  const std::string needle = " " + std::string{word} + " ";
  return padded.find(needle) != std::string_view::npos;
}

/// Looks at the windows (at most every few milliseconds) and updates the hold. Called from the input's
/// poll and from the present, which each ask for themselves.
void sample() noexcept;

/// Whether the title's input is held right now.
[[nodiscard]] bool held() noexcept;

/// What the switches say: LARP_OVERLAY_GATE (default on) whether the title's input is held; and
/// LARP_OVERLAY_FG (default on) whether frame generation stands aside with it.
[[nodiscard]] bool gate_enabled() noexcept;
[[nodiscard]] bool fg_enabled() noexcept;

/// How the current answer was reached.
[[nodiscard]] u32 sources() noexcept;

/// The line for the log, "" when nothing changed since the last one.
[[nodiscard]] std::string status_line() noexcept;

/// The switches are read once at the first use; these are for the tests.
void set_switches_for_tests(bool gate, bool fg) noexcept;
void reset_for_tests() noexcept;

/// The tests drive the state machine with a clock of their own: `at_us` is "now" in microseconds.
/// `raw` is what the platform's probe would have said. The hold runs for the same length as in play.
void sample_at_for_tests(bool raw, u64 at_us) noexcept;
[[nodiscard]] bool held_for_tests(u64 at_us) noexcept;

}  // namespace larp::overlay_gate
