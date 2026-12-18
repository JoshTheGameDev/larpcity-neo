// The window system's side of the overlay gate (larp/core/overlay_gate.h): is one of the mod menu's windows
// in front of the game right now?
//
// Kerosene is a plugin of ViceHook's, and ViceHook is loaded into this process, so every window the
// menu makes belongs to the game's own process. That is what makes it findable without the mod's
// cooperation: the foreground window is either the game's or it is somebody else's within this process.
// The game's window is known - the one the swap chain presents to - and a menu drawn over a borderless
// game is a layered or topmost window, so a window of this process that is neither the game's nor its
// child and is drawn in that band is the overlay.
//
// A window of another process is never the overlay: the shell, a screen recorder, or a chat program
// taking the screen must not leave the game without input.
#include "larp/core/overlay_gate.h"

#include <array>
#include <cstdlib>
#include <format>
#include <mutex>
#include <string>
#include <string_view>

#include <windows.h>

#include "larp/core/log.h"

namespace larp::overlay_gate::platform {

namespace {

std::mutex g_lock;
// The game's window, remembered so the common case is one comparison. Re-read when it changes, which
// is a new session.
HWND game = nullptr;
std::string extra_names;  // LARP_OVERLAY_WINDOW's words, lower-cased and space separated
bool extra_read = false;
bool said_match = false;

/// Lower-cased `text`, for comparing class names (Windows' are not case sensitive).
[[nodiscard]] std::string lower(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) out.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c);
  return out;
}

/// The words of LARP_OVERLAY_WINDOW: class names to match as well as the built-in ones, separated by
/// a comma, a semicolon or a space.
void read_extra_names_locked() {
  if (extra_read) return;
  extra_read = true;
  if (const char* const names = std::getenv("LARP_OVERLAY_WINDOW")) {
    std::string_view rest{names};
    while (!rest.empty()) {
      usize end = 0;
      while (end < rest.size() && rest[end] != ',' && rest[end] != ';' && rest[end] != ' ') ++end;
      if (end > 0) {
        if (!extra_names.empty()) extra_names.push_back(' ');
        extra_names += lower(rest.substr(0, end));
      }
      rest = end < rest.size() ? rest.substr(end + 1) : std::string_view{};
    }
  }
}

// The built-in class names live in the header (overlay_gate.h) so the rule can be tested without a
// desktop; this adds LARP_OVERLAY_WINDOW's words on top of them.
bool class_is_overlay(const std::string& name) {
  if (name.empty()) return false;
  if (overlay_class_matches(name)) return true;
  read_extra_names_locked();
  return a_word_of(extra_names, name);
}

/// The class name of `window`, lower-cased, or "" when it has none.
[[nodiscard]] std::string class_of(HWND window) {
  wchar_t wide[256] = {};
  const int length = GetClassNameW(window, wide, static_cast<int>(std::size(wide)));
  if (length <= 0) return {};
  std::string out;
  for (int i = 0; i < length && wide[i] != 0; ++i) {
    const wchar_t c = wide[i];
    // Class names are ASCII in practice; anything else becomes '?', which matches no name.
    out.push_back(c < 0x20 || c > 0x7e ? '?' : static_cast<char>(c));
  }
  return lower(out);
}

/// Whether `window` is drawn over the game: in the topmost band, or a layered window, which is how a
/// menu painted over a borderless game is made.
bool drawn_over_the_game(HWND window) {
  const LONG_PTR ex = GetWindowLongPtrW(window, GWL_EXSTYLE);
  return (ex & (WS_EX_TOPMOST | WS_EX_LAYERED)) != 0;
}

/// Whether `window` is the game window's own child (its IME window, its tooltips): the game's input.
bool is_game_child(HWND window, HWND game_window) {
  for (HWND parent = GetParent(window); parent != nullptr; parent = GetParent(parent)) {
    if (parent == game_window) return true;
    if (parent == GetAncestor(window, GA_ROOT)) break;  // climbed past the top of its own tree
  }
  return false;
}

}  // namespace

Probe probe() noexcept {
  Probe out;
  const HWND front = GetForegroundWindow();
  if (front == nullptr) return out;
  std::lock_guard held(g_lock);
  const HWND game_window = reinterpret_cast<HWND>(game_window_number());
  if (game_window == nullptr) return out;  // no window yet: nothing to be in front of
  if (game_window != game) {
    game = game_window;  // a new session's window: what was matched before means nothing
    said_match = false;
  }
  if (front == game_window) return out;  // the game has its screen: the usual answer, nothing further

  DWORD game_pid = 0;
  GetWindowThreadProcessId(game_window, &game_pid);
  DWORD front_pid = 0;
  GetWindowThreadProcessId(front, &front_pid);
  const bool of_this_process = front_pid != 0 && front_pid == game_pid;
  const bool child = of_this_process && is_game_child(front, game_window);
  const std::string name = of_this_process && !child ? class_of(front) : std::string{};
  const bool named = of_this_process && !child && class_is_overlay(name);
  const bool band = of_this_process && !child && drawn_over_the_game(front);
  if (!foreground_is_overlay(of_this_process, front == game_window, child, named, band)) {
    // LARP_OVERLAY_DIAG: say what the front window really was, so a menu that does not hold the input
    // can be named and added to LARP_OVERLAY_WINDOW.
    if (diagnostics()) {
      char title[160] = {};
      const int tl = GetWindowTextA(front, title, static_cast<int>(std::size(title)));
      const std::string text = std::format("class='{}' title='{}' of_this_process={} child={} named={} topmost_or_layered={}",
                                           name, tl > 0 ? title : "", of_this_process, child, named, band);
      note_front_window(text);
    }
    return out;
  }

  out.raw = true;
  out.source = named ? named_window : layered_topmost;
  out.window = name.empty() ? std::string("a window of the game's own process") : name;
  if (!said_match) {
    said_match = true;
    log_text(Level::Info, "larp::overlay_gate", std::format("overlay window {} matched by {}", out.window,
                                                       named ? "its class name" : "the topmost/layered band"));
  }
  return out;
}

void forget() noexcept {
  std::lock_guard held(g_lock);
  game = nullptr;
  said_match = false;
}

}  // namespace larp::overlay_gate::platform
