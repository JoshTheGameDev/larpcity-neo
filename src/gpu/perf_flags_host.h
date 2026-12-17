// What perf_flags.cpp takes from the platform (perf_flags_win.cpp on
// Windows): the environment; not part of the module's interface.
#pragma once

#include <optional>
#include <string>

namespace larp::gpu::perf_flags::host {

// The variable's value, none where it is not set or holds 64 bytes or more.
[[nodiscard]] std::optional<std::string> environment(const char* var);

}  // namespace larp::gpu::perf_flags::host
