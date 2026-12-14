// Direct 1:1 mouse camera (`LARP_MOUSE_CAMERA=direct`, the default while
// mouse and keyboard is on), for build 1.0.2.1 (RVAs from the preferred base
// 0x140000000). `LARP_MOUSE_CAMERA=stick` (or `0`, `off`, `false`, `no`,
// `emulated`) gives the right stick's camera back (gameinput/mouse.h).
// Port of larp-hle mousehook.rs at 06c7b857 (itself from Darner's
// mousehook.rs); implemented in src/hle/mousehook.cpp, with the environment
// read in src/hle/mousehook_win.cpp.
//
// Hooks `look_pull` (0x140e4e3d0), the one consumer that fills the
// `LookInputBlock` (heading, pitch) radian deltas for both of the title's
// look cameras. When it returns, the raw mouse motion since the last call,
// times the sensitivity and the title's own zoom scale (block +0x30, +0x34),
// is added to the deltas at +0x00 (heading) and +0x04 (pitch): no stick, no
// dead zone, no smoothing, no acceleration. While the weapon / radio wheel
// is open, or the title has not asked for the camera lately (menus, the
// map), the mouse goes to the right stick as before. Nothing is hooked
// unless the hook's prologue matches that build's bytes.
#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "larp/core/base.h"

namespace larp::hle::mousehook {

/// Whether the direct camera hook is installed.
[[nodiscard]] bool active() noexcept;

/// Refreshes the cached radial-wheel state (the 8 ms input poll's thread);
/// returns it.
bool refresh_radial_wheel_cache();

/// Raw mouse motion (counts), from `WM_INPUT` while the mouse is captured.
void add_motion(i32 dx, i32 dy) noexcept;

/// Drops motion not yet given to the camera (the mouse was let go).
void clear_motion() noexcept;

/// Whether the mouse turns the camera directly now: the hook is in, the
/// title asked for the camera lately, and no weapon / radio wheel is open.
/// Otherwise the mouse goes to the right stick.
[[nodiscard]] bool camera_live();

/// Whether the title shows its weapon / equipment / radio wheel
/// (`hud_quick_select`), and no pause or shop menu.
[[nodiscard]] bool is_radial_wheel_active();

/// Places the look hook when `LARP_MOUSE_CAMERA` asks for the direct camera
/// and the image is build 1.0.2.1 (its hook's prologue matches).
///
/// `base` must be the mapped title image, and no title thread runs yet.
void install(uptr base);

/// The pure parts, for the implementation and its tests.
namespace detail {

/// An environment variable's text; nullopt when unset.
[[nodiscard]] std::optional<std::string> env_text(const char* name);

/// `LARP_MOUSE_CAMERA`'s value: on unless it says `0`, `off`, `false`, `no`,
/// `stick` or `emulated` (trimmed, any case); unset or empty: on.
[[nodiscard]] bool parse_direct_camera(std::optional<std::string_view> value);

/// Whether `at` can be a pointer of the title's: at least 0x10000, in the
/// lower half, a multiple of 4.
[[nodiscard]] constexpr bool ptr_ok(u64 at) noexcept { return at >= 0x10000 && (at >> 47) == 0 && (at & 3) == 0; }

/// The offset in the image of the HUD components' standard state function
/// (their vtable's +0x28), by which hud_comp_visible knows one.
inline constexpr usize HUD_STD_STATE_VFN = 0x04df'8430;

/// Whether the HUD component `hash` is shown, from the HUD manager's sorted
/// table (`count` 16-byte entries at `entries`: hash, +8 the component).
/// `entries` must point at `count` entries of a live table; `base` is the
/// image's (only compared with).
[[nodiscard]] bool hud_comp_visible(uptr base, u64 entries, usize count, u32 hash) noexcept;

/// `LARP_MOUSE_CAMERA_SENS`: radians per count at a sensitivity of 1, if
/// finite and in 0.00005..0.05, else 0.0015.
[[nodiscard]] float camera_sens(std::optional<std::string_view> value) noexcept;

}  // namespace detail

}  // namespace larp::hle::mousehook
