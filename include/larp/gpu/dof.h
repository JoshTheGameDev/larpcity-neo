// The title's depth of field, as its programs name it (port of larp-gpu
// dof.rs). Nothing here changes what is drawn: the list is what a switch for
// the effect (LARP_DOF) would act on, and there is none yet.
//
// What the containers the title creates its pipelines with say (the
// PS_<name>_<hash>_Wrapped each holds, and its PSV0 bindings; build
// 1.0.2.1). No pass was watched running: the roles are read from the names,
// and what a register holds from who binds it. One effect in two forms, the
// same registers in both (t75, t78, t84, b8 / b9; by the names depth, the
// scene's colour, the lens):
// - compute: the lens (Focus, Lens), 8x8 tiles classed (Classify) into raw
//   buffers (u9 to u11; Args resets the first two), then the prefilter, the
//   blur and the composite into u7, each also binding u11; and the title's
//   own CS_SkipPrefilterColor and CS_SkipComposite, the second binding a
//   subset of what CS_Composite binds (b8, b9, s3, t80, u7, u11);
// - pixel: the same passes as draws (Downsample first).
//
// The temporal resolve has variants for a frame with the effect
// (AwareResolve): they are not passes of it and are never to be dropped.
//
// What is not known, and why there is no switch:
// - which form a frame runs (the title creates every permutation and binds
//   what it needs), and which of the passes a frame without blur runs;
// - what the composite's target holds when its dispatch is dropped. It is an
//   output the next pass reads: without the composite it keeps an earlier
//   frame's content or none. LARP_SKIP_PIPELINES drops exactly so, which
//   makes it the check and not the switch;
// - whether CS_SkipComposite run in CS_Composite's place (its bindings fit)
//   gives the unblurred picture: t80 is read by both and its content at the
//   composite is not established.
//
// The check, in game, at a place with visible blur: a diagnostics build with
// LARP_RECORD=8bdf6815,0e0a8a26,fc1d3a0b,456f02b5 says which composites run
// and keeps what each reads and writes (t80 among it);
// LARP_SKIP_PIPELINES=8bdf68156179f2a0 (or the pixel composites) then shows
// what the dropped pass leaves behind.
#pragma once

#include <span>
#include <string_view>

#include "larp/core/base.h"

namespace larp::gpu::dof {

// What a program of the effect does.
enum class Role : u8 {
  // The autofocus: the scene's depth reduced to a focus distance.
  Focus,
  // The lens parameters the other passes read.
  Lens,
  // Depth, or colour with the circle of confusion, at the blur's size.
  Downsample,
  // Tiles classed for the passes after it.
  Classify,
  // The reset of the buffers the classing fills.
  Args,
  Prefilter,
  // By its name, what runs where the prefilter is skipped.
  SkipPrefilter,
  Blur,
  // The blur put over the scene's colour.
  Composite,
  // By its name, what runs where the composite is skipped.
  SkipComposite,
  // The temporal resolve of a frame with the effect: not a pass of it.
  AwareResolve,
};

// A program of the effect: the first 16 digits of its container's hash (as
// the layer prints it), its stage as the layer names it, and the title's
// name for it.
struct Program {
  std::string_view hash;
  std::string_view stage;
  std::string_view name;
  Role role;
  bool operator==(const Program&) const = default;
};

// The programs of build 1.0.2.1, in the order the title creates them.
[[nodiscard]] std::span<const Program> programs() noexcept;

// The effect's program with this hash (16 lower-case hex digits), if it is
// one (else null).
[[nodiscard]] const Program* program(std::string_view hash) noexcept;

// Runtime toggle to skip optional Depth of Field passes (default false).
void set_skip(bool skip) noexcept;
[[nodiscard]] bool skip_enabled() noexcept;
[[nodiscard]] bool skip_program(std::string_view hash) noexcept;

}  // namespace larp::gpu::dof
