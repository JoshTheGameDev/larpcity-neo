// The mouse on the title's world map (build 1.0.2.1; RVAs from the preferred
// base 0x140000000), with mouse and keyboard on (not `LARP_CONTROLS=pad`;
// `LARP_MAP_MOUSE=0` turns this part off). Port of larp-hle mapmouse.rs at
// 06c7b857 (itself from Darner's mousehook.rs and gameinput.rs: the map
// hooks and the map's share of its UI mouse state); implemented in
// src/hle/mapmouse.cpp, with the window's side behind the os_* of
// src/hle/mapmouse_store.h (mapmouse_win.cpp).
//
// While the map is open the mouse is let go (gameinput/mouse.h releases its
// capture and takes it back when the map closes) and:
// - the map's own cursor follows the Windows cursor;
// - a left click (no drag) presses A: a waypoint where the cursor is, or the
//   blip under it;
// - left or middle drag pans the map 1:1 under the cursor
//   (`LARP_MAP_DRAG_SENS`, default 2.5; `LARP_MAP_DRAG_INVERT=1`);
// - the wheel zooms around the cursor (`LARP_MAP_WHEEL_INVERT=1` turns it
//   around); in an interior, wheel down leaves the interior view;
// - a middle click presses X, a right click B (back), the side buttons LB
//   and RB.
//
// `LARP_MAP_MOUSE=wheel` keeps only the wheel: the mouse is not let go, no
// cursor shows, moving the mouse does nothing on the map, the map is moved
// with the keys, and each wheel notch zooms as a trigger press does. The
// buttons keep their pad buttons, as in play.
//
// Hooks: `MapInputHandler` update / bind / unbind / destructor (which handler
// is live), the call that fetches the handler's `MapCam` (where the cursor,
// drag and zoom are applied, on the title's own map thread), and the call
// that centres the map's cursor (kept where the mouse is). Every hook and
// helper waits for its prologue to match that build's bytes.
//
// Not here (seams, see mapmouse.cpp): the PlayStation touchpad's switch
// (`gameinput::playstation_touchpad_map_enabled`, its module is not ported:
// off) and the virtual HUD's hover-coordinate hook (it needs the GPU layer's
// `hud_layout` and the native output size, which have no export yet).
#pragma once

#include <array>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "larp/core/base.h"

namespace larp::hle::mapmouse {

/// What the map's clicks press on the pad in one poll (gameinput/mouse.h
/// turns it into pad bits).
struct MapPad {
  bool a = false;
  bool b = false;
  bool x = false;
  bool left_shoulder = false;
  bool right_shoulder = false;
  bool left_trigger = false;
  bool right_trigger = false;

  friend constexpr bool operator==(const MapPad&, const MapPad&) = default;
};

/// Whether the map takes only the wheel (`LARP_MAP_MOUSE=wheel`): the mouse
/// is not let go when the map opens.
[[nodiscard]] bool wheel_only();

/// Whether the title's interactive world map is open and updating (and the
/// F10 menu is closed).
[[nodiscard]] bool is_map_active();

/// Queues a PlayStation touchpad pan delta (normalized viewport units) for
/// the active world map camera.
void on_touchpad_drag(float dnx, float dny);
/// Queues a PlayStation touchpad pinch-zoom delta (`WM_MOUSEWHEEL` units)
/// pivoted around the screen's centre on the active world map.
void on_touchpad_zoom(i32 delta);

/// The window's mouse messages (its thread). The title still gets them.
void on_message(void* hwnd, u32 message, uptr wparam, iptr lparam);

/// The window lost the focus: no button-up messages are coming.
void on_focus_lost();

/// The map's share of one poll of the pad: the clicks' pulses.
[[nodiscard]] MapPad pad();

/// Places the map hooks when the image is build 1.0.2.1.
///
/// `base` must be the mapped title image, and no title thread runs yet.
/// Every hook's prologue is checked inside the image first, so another build
/// gets no hook.
void install(uptr base);

/// The pure parts, for the implementation and its tests.
namespace detail {

/// What the mouse does on the world map (`LARP_MAP_MOUSE`).
enum class MapMouse : u8 {
  /// `0`: nothing; the map is left to the keys.
  Off,
  /// `wheel`: only the wheel, which zooms as the triggers do.
  Wheel,
  /// Anything else: cursor, click, drag and wheel.
  Full,
};
[[nodiscard]] MapMouse map_mouse(std::optional<std::string_view> value) noexcept;

/// A client pixel (x, y) as a share of the window's client area, clamped to
/// it; nullopt when the area is empty.
[[nodiscard]] std::optional<std::array<float, 2>> client_norm(i32 x, i32 y, i32 width, i32 height) noexcept;

/// The centred authored stage (3840 wide) as the map camera's output pixels.
[[nodiscard]] std::array<float, 2> map_stage_to_output(std::array<float, 2> point, std::pair<u32, u32> stage,
                                                       std::pair<u32, u32> output) noexcept;

/// A client-pixel drag as a world delta for `MapCam::AddTargetDelta`, turned
/// by the map's heading (degrees) and scaled by its zoom.
[[nodiscard]] std::array<float, 2> map_drag_world_delta(i32 dx_px, i32 dy_px, float heading_deg, float zoom,
                                                        float sens, bool invert) noexcept;

/// The drag's two cursor positions as they are cast: themselves inside the
/// safe part of the viewport, else the same step about its centre.
[[nodiscard]] std::pair<std::array<float, 2>, std::array<float, 2>> clamp_drag_ray_pair(
    std::array<float, 2> prev_norm, std::array<float, 2> cur_norm) noexcept;

struct DragStep {
  std::array<float, 2> prev_norm{};
  std::array<float, 2> cur_norm{};
  i32 dx_px = 0;
  i32 dy_px = 0;

  friend constexpr bool operator==(const DragStep&, const DragStep&) = default;
};

/// A touchpad pan added to the drag waiting in `slot`.
void accumulate_touchpad_drag(std::optional<DragStep>& slot, float dnx, float dny) noexcept;

enum class Press : u8 { A, B, X, LeftShoulder, RightShoulder, LeftTrigger, RightTrigger };

struct Pulse {
  Press press;
  u64 start_us;
  u32 polls;
};

/// One mouse button held on the map: where it went down and was last seen.
struct Held {
  std::pair<i32, i32> origin{};
  std::pair<i32, i32> last{};
  std::array<float, 2> last_norm{};
  bool dragged = false;
};

/// A drag step: the pixels moved and where it started (normalized).
struct Moved {
  i32 dx;
  i32 dy;
  std::array<float, 2> prev_norm;

  friend constexpr bool operator==(const Moved&, const Moved&) = default;
};

struct Ui {
  /// The map was open at the last look.
  bool on_map = false;
  std::optional<Held> lmb;
  std::optional<Held> mmb;
  /// Buttons held when the map opened: theirs until let go.
  bool swallow_lmb = false;
  bool swallow_mmb = false;
  bool swallow_rmb = false;
  std::vector<Pulse> pulses;

  /// A press starts its pulse (again, if one of it runs).
  void push(Press press, u64 now);
  /// Follows the map opening and closing; true while it is open. Reads the
  /// mouse buttons held as the map opens.
  bool sync(bool on_map_now);
  /// A move to (x, y): the drag it makes, if any.
  std::optional<Moved> moved(i32 x, i32 y, std::array<float, 2> norm) noexcept;
};

/// A `WM_MOUSEWHEEL`'s turn (its `wparam`'s high word: 120 a notch, up
/// positive), the other way round with `invert`.
[[nodiscard]] i32 wheel_delta(uptr wparam, bool invert) noexcept;

/// The trigger a wheel turn presses where the wheel zooms by presses: the
/// right one (in) up, the left one (out) down; one press a message.
[[nodiscard]] std::optional<Press> wheel_press(i32 delta) noexcept;

}  // namespace detail

}  // namespace larp::hle::mapmouse
