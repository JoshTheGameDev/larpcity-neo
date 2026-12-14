// The three things settings.cpp asks of the operating system: settings_win.cpp on Windows.
#pragma once

#include "larp/core/base.h"
#include "larp/core/platform.h"

namespace larp::hle::settings::platform {

// Puts the file `fresh` in the place of `path`, replacing it. False with the system's error number in *error.
[[nodiscard]] bool replace(const Path& fresh, const Path& path, u32* error);

// Whether nothing is at `path` (it, or a folder on the way, does not exist), as against there but unreadable.
[[nodiscard]] bool missing(const Path& path);

// The calling thread's id, for the log.
[[nodiscard]] u32 thread_id();

}  // namespace larp::hle::settings::platform
