// settings.cpp's operating system on Windows (settings_platform.h).
#include "settings_platform.h"

#include <windows.h>

namespace larp::hle::settings::platform {

bool replace(const Path& fresh, const Path& path, u32* error) {
  if (!MoveFileExW(fresh.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    *error = GetLastError();
    return false;
  }
  return true;
}

bool missing(const Path& path) {
  return GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES &&
         (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND);
}

u32 thread_id() { return GetCurrentThreadId(); }

}  // namespace larp::hle::settings::platform
