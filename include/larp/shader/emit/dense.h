#pragma once

namespace larp::shader::emit {
inline constexpr unsigned kOptDense = 1u << 21;
// Graphics stages share a root signature. Do not consume space needed
// by a paired stage when testing compact bindings in compute shaders.
inline constexpr unsigned kOptComputeWords = 1u << 27;
[[nodiscard]] constexpr bool word_stage_allowed(unsigned passes, bool compute) {
  return compute || !(passes & kOptComputeWords);
}
}
