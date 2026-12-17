// What reflex.cpp takes from the platform (reflex_win.cpp on Windows): the
// driver's functions and the environment; not part of the module's interface.
#pragma once

#include <optional>
#include <string>

#include "larp/gpu/reflex.h"

namespace larp::gpu::reflex::host {

// The driver's functions, or why there are none; made once.
struct Loaded {
  bool ok = false;
  detail::Api api;
  std::string why;
};

// Loads the driver's low latency functions (NVAPI), or Streamline's when its
// frame generation has them.
[[nodiscard]] Loaded load();
// LARP_REFLEX_SLEEP's value, none where it is not set.
[[nodiscard]] std::optional<std::string> sleep_setting();

}  // namespace larp::gpu::reflex::host
