// The world map mouse's platform side, shared by mapmouse.cpp (the hook logic and the conversions) and its
// os_* side in mapmouse_win.cpp: the environment, the window's client size and the buttons held when the map
// opens (as gameinput's mouse_store.h has it for the capture).
#pragma once

#include <optional>
#include <string>
#include <utility>

#include "larp/core/base.h"

namespace larp::hle::mapmouse {

/// An environment variable's text; nullopt when unset (or longer than the
/// buffer, on Windows).
std::optional<std::string> os_env_text(const char* name);
/// The window's client size in pixels; nullopt when it cannot be asked or
/// has none.
std::optional<std::pair<i32, i32>> os_client_size(void* hwnd);
/// Whether the virtual key `vk` is held right now.
bool os_key_down(i32 vk);

}  // namespace larp::hle::mapmouse
