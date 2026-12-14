// The Windows side of gameinput's SDL host source (sdl.cpp, built everywhere): `load()`
// opens SDL3.dll beside the executable (or in `LARP_SDL_PATH`'s folder) and `pump()` gives
// this thread's windows their messages, as an app's event loop would.
#include "sdl_internal.h"

#include <format>
#include <optional>
#include <utility>

#include "larp/core/log.h"

#include <windows.h>

namespace larp::hle::gameinput::sdl::detail {

namespace {

template <class F>
bool find(HMODULE module, const char* name, F*& out) {
  out = reinterpret_cast<F*>(GetProcAddress(module, name));
  return out != nullptr;
}

/// The executable's folder.
std::optional<Path> exe_folder(DWORD& error) {
  std::wstring buffer(260, L'\0');
  for (;;) {
    const DWORD n = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (n == 0) {
      error = GetLastError();
      return std::nullopt;
    }
    if (n < buffer.size()) {
      buffer.resize(n);
      return Path(buffer).parent_path();
    }
    buffer.resize(buffer.size() * 2);
  }
}

}  // namespace

/// `SDL3.dll` from `LARP_SDL_PATH`'s folder or the executable's, and its path.
std::expected<std::pair<Api, Path>, std::string> load() {
  Path folder;
  if (auto named = env_path(L"LARP_SDL_PATH")) {
    folder = std::move(*named);
  } else {
    DWORD error = 0;
    auto beside = exe_folder(error);
    if (!beside) {
      return std::unexpected(
          std::format("no SDL3.dll: the executable's folder is not known (os error {})", error));
    }
    folder = std::move(*beside);
  }
  const Path path = folder / L"SDL3.dll";
  const HMODULE module = LoadLibraryW(path.c_str());
  if (module == nullptr) {
    const DWORD error = GetLastError();
    return std::unexpected(std::format("SDL3.dll not loaded from {} (os error {}; LARP_SDL_PATH names its folder)",
                                       path_text(path), error));
  }
  Api api;
  const char* missing = nullptr;
#define LARP_SDL_BIND(field, name) \
  if (missing == nullptr && !find(module, name, api.field)) missing = name
  LARP_SDL_BIND(get_version, "SDL_GetVersion");
  LARP_SDL_BIND(set_main_ready, "SDL_SetMainReady");
  LARP_SDL_BIND(set_hint, "SDL_SetHint");
  LARP_SDL_BIND(init, "SDL_Init");
  LARP_SDL_BIND(quit, "SDL_Quit");
  LARP_SDL_BIND(get_error, "SDL_GetError");
  LARP_SDL_BIND(sdl_free, "SDL_free");
  LARP_SDL_BIND(set_joystick_events_enabled, "SDL_SetJoystickEventsEnabled");
  LARP_SDL_BIND(set_gamepad_events_enabled, "SDL_SetGamepadEventsEnabled");
  LARP_SDL_BIND(update_gamepads, "SDL_UpdateGamepads");
  LARP_SDL_BIND(get_gamepads, "SDL_GetGamepads");
  LARP_SDL_BIND(open_gamepad, "SDL_OpenGamepad");
  LARP_SDL_BIND(close_gamepad, "SDL_CloseGamepad");
  LARP_SDL_BIND(gamepad_connected, "SDL_GamepadConnected");
  LARP_SDL_BIND(get_gamepad_name, "SDL_GetGamepadName");
  LARP_SDL_BIND(get_gamepad_button, "SDL_GetGamepadButton");
  LARP_SDL_BIND(get_gamepad_axis, "SDL_GetGamepadAxis");
  LARP_SDL_BIND(rumble_gamepad, "SDL_RumbleGamepad");
#undef LARP_SDL_BIND
  if (missing != nullptr) return std::unexpected(std::format("{} has no {}", path_text(path), missing));
  return std::pair<Api, Path>{api, path};
}

/// The messages of this thread's windows: any window SDL made on it gets
/// them here, as an app's event loop would give them.
void pump() {
  MSG message{};
  while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != 0) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
}

}  // namespace larp::hle::gameinput::sdl::detail
