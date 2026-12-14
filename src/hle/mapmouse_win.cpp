// The world map mouse's Windows side (mapmouse_store.h): the environment, the window's client size and the
// held buttons. The hook logic and the conversions are in mapmouse.cpp, built everywhere.
#include "mapmouse_store.h"

#include <windows.h>

namespace larp::hle::mapmouse {

std::optional<std::string> os_env_text(const char* name) {
  char buffer[256];
  const DWORD n = GetEnvironmentVariableA(name, buffer, sizeof buffer);
  if (n == 0 && GetLastError() == ERROR_ENVVAR_NOT_FOUND) return std::nullopt;
  if (n >= sizeof buffer) return std::nullopt;
  return std::string(buffer, n);
}

std::optional<std::pair<i32, i32>> os_client_size(void* hwnd) {
  RECT rect{};
  if (GetClientRect(static_cast<HWND>(hwnd), &rect) == 0) return std::nullopt;
  return std::pair<i32, i32>{rect.right - rect.left, rect.bottom - rect.top};
}

bool os_key_down(i32 vk) { return GetAsyncKeyState(vk) < 0; }

}  // namespace larp::hle::mapmouse
