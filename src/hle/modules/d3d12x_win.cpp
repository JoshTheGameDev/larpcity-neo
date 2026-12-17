// d3d12x.cpp's host call on Windows (d3d12x_host.h), as it was before it
// became platform-neutral.
#include <windows.h>

#include "d3d12x_host.h"

namespace larp::hle::d3d12x::host {

void end_process(u32 code) noexcept { TerminateProcess(GetCurrentProcess(), code); }

}  // namespace larp::hle::d3d12x::host
