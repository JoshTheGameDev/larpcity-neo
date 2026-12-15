// The display planes of a present, drawn into the window's back buffer (port
// of larp-gpu planes.rs).
//
// The title hands the display one or two planes with each present: its back
// buffer and, where its video settings ask for an interface of its own size,
// a second back buffer its interface is drawn into. Each plane covers the
// whole screen whatever its size. Here the window's back buffer is the
// screen: every plane is drawn over all of it, stretched if it is of another
// size, the base plane as it is and each other one blended over what is
// there by its alpha, its colours taken as already weighted by it (one, one
// minus alpha).
//
// The base is the first plane, except under an HDR output mode with two
// planes: there the interface comes first (sRGB, 8 bits) and the scene
// second (HDR10, 10 bits), and the scene is the base.
//
// The host's shader compiler, its render target slots, the shown window and
// `shows` go through present::PresentHooks.
#pragma once

#include <array>
#include <optional>
#include <string>

#include "larp/core/base.h"
#include "larp/gpu/hud_layout.h"

struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;

namespace larp::gpu::planes {

using hud_layout::Viewport;

// The live exposure offset in EV (LARP_EXPOSURE; kept within -2.0..=2.0,
// 0.0: off).
void ask_exposure(f64 ev) noexcept;
[[nodiscard]] f32 exposure_ev() noexcept;
// Whether an exposure offset other than zero is at work.
[[nodiscard]] bool exposure_active() noexcept;
// The settings menu's status text (empty: off).
[[nodiscard]] std::string exposure_status();

// A viewport inside a back buffer of `buf` that keeps its aspect in the
// shown window's client area, so the stretch onto a 16:10, 21:9 or 32:9
// display leaves square pixels with black bars. None when the aspects agree
// within 1%, when LARP_STRETCH=1, and with no window.
[[nodiscard]] std::optional<Viewport> aspect_viewport(std::array<u32, 2> buf);

// Records into `list`, a list of the layer's own, the draw of `plane` over
// all of `back`: `back` a render target of `size` and `format`, `plane`
// readable by pixel shaders and viewed as `viewed` (DXGI_FORMATs); blended
// over what `back` holds (`blend`) or in place of it. The draw sets the
// list's descriptor heap, root signature, pipeline, target, viewport,
// scissor and topology and puts none of them back. False if nothing was
// drawn.
bool record(ID3D12Device* device, ID3D12GraphicsCommandList* list, ID3D12Resource* back, std::array<u32, 2> size,
            u32 format, ID3D12Resource* plane, u32 viewed, bool blend, bool ui_capture = false);

namespace detail {

// The planes' shaders (HLSL; `corner` and `texel`).
[[nodiscard]] std::string_view source() noexcept;

// ask_exposure's value for `ev`.
[[nodiscard]] f32 exposure_of(f64 ev) noexcept;
// exposure_status's two figures for an offset at work: the signed EV and the
// linear factor.
[[nodiscard]] std::array<std::string, 2> exposure_figures(f32 ev);

[[nodiscard]] std::optional<Viewport> aspect_viewport_for(std::array<u32, 2> buf, std::array<u32, 2> win) noexcept;

// What a plane's draw is given.
struct Drawn {
  // The root constants: the exposure factor's and the paper white's bits,
  // and the flags (1: an HDR base plane; 2: an SDR plane over HDR10; 4: UI capture coverage alpha).
  std::array<u32, 3> constants{};
  Viewport viewport;
  // The target is cleared to black first (bars beside the base plane).
  bool clear = false;
  bool operator==(const Drawn&) const = default;
};
// `native_output` indicates that `size` matches the selected native output.
// With per-draw HUD layout active, `layout_format` holds the source resource's
// format. Other 16:9 planes still need centering at composition.
[[nodiscard]] Drawn drawn(std::array<u32, 2> size, bool blend, bool hdr, f32 exposure_ev, f32 paper_white,
                          std::optional<Viewport> window, bool native_output, u64 source_width,
                          u32 source_height, std::optional<u32> layout_format = std::nullopt,
                          bool ui_capture = false) noexcept;

}  // namespace detail

}  // namespace larp::gpu::planes
