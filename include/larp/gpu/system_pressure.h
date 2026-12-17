#pragma once

#include "larp/gpu/cardmem.h"

namespace larp::gpu::cardmem::detail {

// Diagnostic only. Adapted from Larp More Better af6892cd, cardmem.rs
// (GPL-3.0-or-later, CuddlyBlanket/larp-frontier 3355eda). Observe all
// adapters. A failed query breaks the streak without consuming cooldown.
struct SystemPressure {
  static constexpr u32 kSustained = 12;
  static constexpr u32 kCooldown = 30;
  u64 samples = 0, missing = 0, streak = 0, peak = 0, events = 0;
  u32 cooldown = 0;

  constexpr void observe(const std::optional<Figures>& f) noexcept {
    ++samples;
    if (!f || !f->system) {
      streak = 0;
      ++missing;
      return;
    }
    if (f->used > f->system) {
      if (++streak > peak) peak = streak;
      if (streak < kSustained) return;
      if (!cooldown) {
        ++events;
        cooldown = kCooldown;
        return;
      }
    } else {
      streak = 0;
    }
    if (cooldown) --cooldown;
  }
};

// A diagnostic reader never refreshes DXGI or waits for a placement.
[[nodiscard]] std::optional<SystemPressure> sampled_pressure();

}  // namespace larp::gpu::cardmem::detail
