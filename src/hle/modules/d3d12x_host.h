// The host call of d3d12x.cpp, one per platform (d3d12x_win.cpp on Windows);
// not part of the module's interface.
#pragma once

#include "larp/core/base.h"

namespace larp::hle::d3d12x::host {

// Ends this process at once with `code`, as the console ends a title.
void end_process(u32 code) noexcept;

}  // namespace larp::hle::d3d12x::host
