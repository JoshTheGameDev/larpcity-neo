// What sdl.cpp (the platform-neutral host source over SDL3's gamepad API, built everywhere)
// takes from the platform: the `Api` table's declaration and the two platform sides, `load()`
// and `pump()`. Not part of the module's interface (include/larp/hle/modules/gameinput/sdl.h).
#pragma once

#include <expected>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "larp/core/base.h"
#include "larp/core/platform.h"
#include "larp/hle/modules/gameinput/sdl.h"

namespace larp::hle::gameinput::sdl::detail {

using Gamepad = void*;  // SDL_Gamepad*

/// The SDL functions used, with their signatures from SDL 3.4's headers.
struct Api {
  int (*get_version)() = nullptr;
  void (*set_main_ready)() = nullptr;
  bool (*set_hint)(const char*, const char*) = nullptr;
  bool (*init)(u32) = nullptr;
  void (*quit)() = nullptr;
  const char* (*get_error)() = nullptr;
  void (*sdl_free)(void*) = nullptr;
  void (*set_joystick_events_enabled)(bool) = nullptr;
  void (*set_gamepad_events_enabled)(bool) = nullptr;
  void (*update_gamepads)() = nullptr;
  u32* (*get_gamepads)(int*) = nullptr;
  Gamepad (*open_gamepad)(u32) = nullptr;
  void (*close_gamepad)(Gamepad) = nullptr;
  bool (*gamepad_connected)(Gamepad) = nullptr;
  const char* (*get_gamepad_name)(Gamepad) = nullptr;
  bool (*get_gamepad_button)(Gamepad, int) = nullptr;
  i16 (*get_gamepad_axis)(Gamepad, int) = nullptr;
  bool (*rumble_gamepad)(Gamepad, u16, u16, u32) = nullptr;

  /// SDL's message for the last error on this thread.
  [[nodiscard]] std::string error() const;
  /// The pads SDL lists now, in the order they connected; nullopt when SDL
  /// fails to say.
  [[nodiscard]] std::optional<std::vector<u32>> gamepads() const;
};

/// A C string of SDL's, or "" for none.
std::string text(const char* s);

/// The SDL table and where it was loaded from (for the log line): SDL3.dll from
/// `LARP_SDL_PATH`'s folder or the executable's.
[[nodiscard]] std::expected<std::pair<Api, Path>, std::string> load();

/// What a tick does for this thread's own windows before reading the pads: their messages.
void pump();

}  // namespace larp::hle::gameinput::sdl::detail
