#pragma once

#include <string>
#include <string_view>

#include "larp/core/base.h"

namespace larp::app::rt_ultra {

enum class Mode : u8 { Off = 0, Crisp = 1, RawBypass = 2 };
enum class ProbeMode : u8 { Fast32px = 0, Ultra16px = 1, Native8px = 2 };
enum class SrResMode : u8 { Auto = 0, Half = 1, Full = 2 };

[[nodiscard]] bool active() noexcept;
[[nodiscard]] bool hooks_installed() noexcept;
[[nodiscard]] bool is_half_res_sr() noexcept;
[[nodiscard]] Mode mode() noexcept;
[[nodiscard]] ProbeMode probe_mode() noexcept;
[[nodiscard]] SrResMode sr_res_mode() noexcept;
[[nodiscard]] f32 dist_scale() noexcept;
[[nodiscard]] u32 rtgi_batch() noexcept;
[[nodiscard]] std::string status();

void set_mode(Mode m) noexcept;
void set_probe_mode(ProbeMode p) noexcept;
void set_sr_res_mode(SrResMode m) noexcept;
void set_dist_scale(f32 scale) noexcept;
void set_rtgi_batch(u32 batch) noexcept;

void install(std::string_view blake3_hex, uptr base);

}  // namespace larp::app::rt_ultra
