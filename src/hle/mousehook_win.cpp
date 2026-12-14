#include "larp/hle/mousehook.h"

#include <windows.h>

#include <string>

namespace larp::hle::mousehook::detail {

std::optional<std::string> env_text(const char* name) {
  char buffer[256];
  const DWORD n = GetEnvironmentVariableA(name, buffer, sizeof buffer);
  if (n == 0 && GetLastError() == ERROR_ENVVAR_NOT_FOUND) return std::nullopt;
  if (n >= sizeof buffer) return std::nullopt;
  return std::string(buffer, n);
}

}  // namespace larp::hle::mousehook::detail
