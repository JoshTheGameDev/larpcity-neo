// The host calls of xgame.cpp, one per platform (xgame_win.cpp on Windows);
// not part of the module's interface.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "larp/core/base.h"
#include "larp/core/platform.h"

namespace larp::hle::xgame::io {

// UTF-8 as a wide string; empty on empty input or conversion failure.
[[nodiscard]] std::wstring widen(std::string_view utf8);
// A host path as a wide string.
[[nodiscard]] std::wstring path_wide(const Path& path);
// Our own arguments, without the executable.
[[nodiscard]] std::vector<std::wstring> own_args();
// Blocks the calling thread until the process ends.
[[noreturn]] void sleep_forever();

}  // namespace larp::hle::xgame::io
