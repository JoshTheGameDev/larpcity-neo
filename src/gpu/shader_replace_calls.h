#pragma once

#include "larp/gpu/shader_replace.h"

namespace larp::gpu::shader_replace::detail {

// File, directory and environment callbacks supplied by the platform.
[[nodiscard]] ReplaceCalls platform_calls() noexcept;
[[nodiscard]] bool valid_utf8(std::string_view s) noexcept;

}  // namespace larp::gpu::shader_replace::detail
