// What lifecycle.cpp (neutral) and lifecycle_win.cpp share; not part of the
// module's interface.
#pragma once

#include <string_view>

namespace larp::hle::lifecycle::internal {

// Ends the process as the console ends a suspended title: input shut down,
// the compiled host pipelines kept for the next run, then the process exits
// with 0.
void end_process();

// `v` without leading and trailing white space (ASCII).
[[nodiscard]] std::string_view trimmed(std::string_view v);

}  // namespace larp::hle::lifecycle::internal
