#include "perf_flags_host.h"

#include <windows.h>

#include <string>

namespace larp::gpu::perf_flags::host {

std::optional<std::string> environment(const char* var) {
  char value[64];
  const DWORD n = GetEnvironmentVariableA(var, value, sizeof value);
  if (n == 0 || n >= sizeof value) return std::nullopt;
  return std::string(value, n);
}

}  // namespace larp::gpu::perf_flags::host
