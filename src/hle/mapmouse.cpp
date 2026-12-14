// Port of larp-hle mapmouse.rs at 06c7b857 (see mapmouse.h). Log lines keep
// the Rust's text; what it wrote into the sentence is a field here. The hook
// logic and the conversions are platform-neutral here; the window's side
// (the client size, the held buttons, the environment) is the os_* of
// mapmouse_store.h, in mapmouse_win.cpp.
#include "larp/hle/mapmouse.h"
#include "mapmouse_store.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <limits>
#include <mutex>
#include <numbers>
#include <span>
#include <string>

#include "larp/core/base.h"
#include "larp/core/log.h"
#include "larp/hle/modules/gameinput.h"
#include "larp/hle/modules/gameinput/mouse.h"
#include "larp/hle/wm.h"
#include "larp/loader/callhook.h"
namespace larp::hle::mapmouse {

namespace {

using callhook::Regs;
using detail::DragStep;
using detail::MapMouse;
using detail::Press;
using detail::Ui;

constexpr usize PREFERRED = 0x1'4000'0000;
constexpr usize MAP_MGR = 0x074f'c260;
constexpr usize MAP_INPUT_HANDLER_VTABLE = 0x061b'ae50;
constexpr usize MAP_UPDATE_ENTRY = 0x0232'2ea0;
constexpr std::array<u8, 8> MAP_UPDATE_PROLOGUE = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54};
constexpr usize MAP_BIND_INPUT = 0x0232'3df0;
constexpr std::array<u8, 7> MAP_BIND_PROLOGUE = {0x56, 0x57, 0x53, 0x48, 0x83, 0xec, 0x40};
constexpr usize MAP_UNBIND_INPUT = 0x0232'2a20;
constexpr std::array<u8, 5> MAP_UNBIND_PROLOGUE = {0x56, 0x48, 0x83, 0xec, 0x20};
constexpr std::array<u8, 10> MAP_UNBIND_CHECK = {0x56, 0x48, 0x83, 0xec, 0x20, 0x48, 0x83, 0x79, 0x48, 0x00};
constexpr usize MAP_DTOR_ENTRY = 0x0232'2dc0;
constexpr std::array<u8, 6> MAP_DTOR_PROLOGUE = {0x56, 0x57, 0x48, 0x83, 0xec, 0x28};
constexpr usize MAP_GET_CAM_SITE = 0x0232'2ec3;
constexpr usize MAP_GET_CAM_TARGET = 0x0232'4020;
constexpr usize MAP_CENTER_CURSOR_SITE = 0x0232'3392;
constexpr usize MAP_ADD_TARGET_DELTA = 0x022d'aac0;
constexpr std::array<u8, 5> MAP_ADD_TARGET_DELTA_PROLOGUE = {0x56, 0x48, 0x83, 0xec, 0x60};
constexpr usize MAP_ZOOM_STEP_PIVOT = 0x022d'af20;
constexpr std::array<u8, 12> MAP_ZOOM_STEP_PIVOT_PROLOGUE = {0x48, 0x83, 0xec, 0x28, 0x48, 0x83,
                                                             0xb9, 0xc0, 0x01, 0x00, 0x00, 0x00};
constexpr usize MAP_SCREEN_NORM_TO_WORLD = 0x022d'a8c0;
constexpr std::array<u8, 8> MAP_SCREEN_NORM_TO_WORLD_PROLOGUE = {0x56, 0x48, 0x83, 0xec, 0x30, 0x48, 0x89, 0xce};
constexpr usize MAP_SET_INTERIOR_MODE = 0x022d'a980;
constexpr std::array<u8, 8> MAP_SET_INTERIOR_MODE_PROLOGUE = {0x56, 0x57, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48};
constexpr usize MAP_ON_DRAG_POST = 0x022c'9be0;
constexpr std::array<u8, 8> MAP_ON_DRAG_POST_PROLOGUE = {0x56, 0x48, 0x83, 0xec, 0x40, 0xc4, 0xe2, 0x79};
constexpr usize MAP_SET_CURSOR_NORM = 0x0232'46d0;
constexpr std::array<u8, 8> MAP_SET_CURSOR_NORM_PROLOGUE = {0x56, 0x57, 0x53, 0x48, 0x83, 0xec, 0x50, 0xc5};
constexpr usize MAP_INIT_CURSOR = 0x0232'4060;
constexpr std::array<u8, 8> MAP_INIT_CURSOR_PROLOGUE = {0x56, 0x57, 0x48, 0x83, 0xec, 0x48, 0x48, 0x89};
constexpr usize MAP_SET_CURSOR_ACTIVE = 0x0232'40c0;
constexpr std::array<u8, 8> MAP_SET_CURSOR_ACTIVE_PROLOGUE = {0x48, 0x81, 0xc1, 0x59, 0x01, 0x00, 0x00, 0x45};
constexpr usize MAP_MARK_PANNED = 0x0232'4120;
constexpr std::array<u8, 8> MAP_MARK_PANNED_PROLOGUE = {0x38, 0x91, 0x5b, 0x01, 0x00, 0x00, 0x75, 0x01};
constexpr usize MAP_MGR_RESET_IDLE = 0x022d'dfc0;
constexpr std::array<u8, 8> MAP_MGR_RESET_IDLE_PROLOGUE = {0xc7, 0x81, 0xb8, 0x04, 0x00, 0x00, 0x00, 0x00};

/// The map counts as open while its handler updated this recently.
constexpr u64 MAP_UPDATE_STALE_US = 250'000;
constexpr float DEFAULT_MAP_DRAG_SENS = 2.5f;
constexpr float MIN_MAP_DRAG_SENS = 0.05f;
constexpr float MAX_MAP_DRAG_SENS = 50.0f;
/// A press moves this far (squared, client pixels) before it is a drag.
constexpr i32 MAP_DRAG_THRESHOLD_SQ = 16;
/// A pulsed button is held at least this long and for this many polls.
constexpr u64 PULSE_MIN_US = 60'000;
constexpr u32 PULSE_MIN_POLLS = 2;
constexpr u64 PULSE_MAX_US = 150'000;
/// Virtual pixel scale of the touchpad's pan where the ray cast is not used.
constexpr float TOUCHPAD_MAP_PX = 1280.0f;

constexpr bool is_space(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

std::string_view trim(std::string_view s) noexcept {
  while (!s.empty() && is_space(s.front())) s.remove_prefix(1);
  while (!s.empty() && is_space(s.back())) s.remove_suffix(1);
  return s;
}

bool var_is(const char* name, std::string_view value) {
  const auto v = os_env_text(name);
  return v && trim(*v) == value;
}

MapMouse mode() {
  static const MapMouse m = [] {
    const auto v = os_env_text("LARP_MAP_MOUSE");
    return detail::map_mouse(v ? std::optional<std::string_view>(*v) : std::nullopt);
  }();
  return m;
}

/// Whether mouse cursor, clicks, drag and wheel drive the world map.
bool on() {
  static const bool v = gameinput::mouse::mnk_enabled() && mode() != MapMouse::Off;
  return v;
}

/// Whether the `MapInputHandler` / `MapCam` hooks are installed (mouse on
/// the map, or the PlayStation touchpad's pan and pinch zoom).
bool hooks_on() {
  static const bool v = mode() != MapMouse::Off && (on() || gameinput::playstation_touchpad_map_enabled());
  return v;
}

bool wheel_inverted() {
  static const bool v = var_is("LARP_MAP_WHEEL_INVERT", "1");
  return v;
}

bool drag_inverted() {
  static const bool v = var_is("LARP_MAP_DRAG_INVERT", "1");
  return v;
}

float drag_sens() {
  static const float v = [] {
    float sens = DEFAULT_MAP_DRAG_SENS;
    if (const auto text = os_env_text("LARP_MAP_DRAG_SENS")) {
      std::string_view t = trim(*text);
      if (!t.empty() && t.front() == '+') t.remove_prefix(1);
      float parsed = 0.0f;
      const auto r = std::from_chars(t.data(), t.data() + t.size(), parsed);
      if (r.ec == std::errc{} && r.ptr == t.data() + t.size() && std::isfinite(parsed)) sens = parsed;
    }
    return std::clamp(sens, MIN_MAP_DRAG_SENS, MAX_MAP_DRAG_SENS);
  }();
  return v;
}

/// The image, once the map hooks are in (0: not hooked).
std::atomic<uptr> g_base{0};
std::atomic<uptr> g_map_cam_after{0};
std::atomic<uptr> g_live_map_handler{0};
std::atomic<uptr> g_live_map_cam{0};
std::atomic<u64> g_last_map_update_us{0};
std::atomic<bool> g_zoom_ok{false};
std::atomic<bool> g_helpers_ok{false};
std::atomic<bool> g_raycast_ok{false};
std::atomic<bool> g_logged_active{false};
std::atomic<bool> g_logged_drag{false};
std::atomic<bool> g_logged_zoom{false};
/// The Windows cursor over the window, as a share of its client area.
std::atomic<u32> g_cursor_nx{0x3f00'0000};
std::atomic<u32> g_cursor_ny{0x3f00'0000};
/// The mouse has moved on the open map: the map's cursor follows it.
std::atomic<bool> g_cursor_active{false};
std::atomic<i32> g_wheel_delta{0};
std::mutex g_drag_mutex;
std::optional<DragStep> g_drag_step;
std::mutex g_ui_mutex;
Ui g_ui;

/// Calls of the `MapCam` getter under way on this thread: their real return.
thread_local std::vector<u64> t_map_cam_calls;

constexpr u64 sat_sub(u64 a, u64 b) noexcept { return a > b ? a - b : 0; }

u64 now_us() noexcept {
  static const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  return static_cast<u64>(
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
}

constexpr bool ptr_ok(u64 at) noexcept { return at >= 0x10000 && (at >> 47) == 0 && (at & 3) == 0; }

template <class T>
T rd(u64 at) noexcept {
  T v;
  std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uptr>(at)), sizeof v);
  return v;
}

template <class T>
void wr(u64 at, T v) noexcept {
  std::memcpy(reinterpret_cast<void*>(static_cast<uptr>(at)), &v, sizeof v);
}

/// A title function at `at`.
template <class F>
F* title_fn(u64 at) noexcept {
  return reinterpret_cast<F*>(static_cast<uptr>(at));
}

usize image_size(uptr base) noexcept {
  const uptr nt = base + rd<u32>(base + 0x3c);
  return rd<u32>(nt + 0x50);
}

bool bytes_match(uptr base, usize rva, std::span<const u8> expected) noexcept {
  if (rva + expected.size() > image_size(base)) return false;
  return std::memcmp(reinterpret_cast<const void*>(base + rva), expected.data(), expected.size()) == 0;
}

struct alignas(16) AlignedVec4 {
  float v[4];
};

std::array<float, 2> cursor_norm() noexcept {
  return {std::bit_cast<float>(g_cursor_nx.load(std::memory_order_relaxed)),
          std::bit_cast<float>(g_cursor_ny.load(std::memory_order_relaxed))};
}

void set_cursor_norm(std::array<float, 2> norm) noexcept {
  g_cursor_nx.store(std::bit_cast<u32>(norm[0]), std::memory_order_relaxed);
  g_cursor_ny.store(std::bit_cast<u32>(norm[1]), std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// The title's map.
// ---------------------------------------------------------------------------

std::optional<u64> widget_from_holder(u64 holder) noexcept {
  if (!ptr_ok(holder)) return std::nullopt;
  // A validated widget holder (`0x14530dc70` reads +0x10).
  const u64 w = rd<u64>(holder + 0x10);
  if (ptr_ok(w)) return w;
  return std::nullopt;
}

bool is_widget_visible(u64 w) noexcept {
  if (!ptr_ok(w)) return false;
  // A validated `fwuiWidget*`: vtable pointer and visibility bytes as
  // `0x14530e200` and `0x142a2b0b9..0x142a2b0c9` read them.
  if (!ptr_ok(rd<u64>(w))) return false;
  const u32 flags = rd<u32>(w + 0x148);
  return (flags & 0x400) == 0 && rd<u8>(w + 0x153) == 1 && rd<u8>(w + 0x155) == 1;
}

/// `handler` is the map's input handler, active and bound to input.
bool is_map_handler_bound(uptr base, u64 handler) noexcept {
  if (base == 0 || !ptr_ok(handler)) return false;
  // Vtable `0x1461bae50`, the root behaviour's active byte (+0x3c) and the
  // live input binding (+0x48).
  if (rd<u64>(handler) != static_cast<u64>(base + MAP_INPUT_HANDLER_VTABLE)) return false;
  if (rd<u8>(handler + 0x3c) == 0) return false;
  return ptr_ok(rd<u64>(handler + 0x48));
}

bool is_map_active_at(uptr base, u64 handler, u64 map_cam_override, bool recent_update) noexcept {
  if (!recent_update || !is_map_handler_bound(base, handler)) return false;
  // The `MapCam` is checked as a visible widget with a viewport context at
  // +0x1c0.
  u64 map_cam = 0;
  if (ptr_ok(map_cam_override) && (map_cam_override & 0x0f) == 0) {
    map_cam = map_cam_override;
  } else if (const auto cam = widget_from_holder(rd<u64>(handler + 0x30))) {
    map_cam = *cam;
  } else {
    return false;
  }
  return is_widget_visible(map_cam) && ptr_ok(rd<u64>(map_cam + 0x1c0));
}

void forget_map() noexcept {
  g_live_map_handler.store(0, std::memory_order_release);
  g_live_map_cam.store(0, std::memory_order_release);
  g_last_map_update_us.store(0, std::memory_order_release);
  g_cursor_active.store(false, std::memory_order_relaxed);
}

void map_update_entered(Regs* regs) {
  const u64 handler = regs->rcx;
  const uptr base = g_base.load(std::memory_order_acquire);
  if (base == 0 || !ptr_ok(handler)) return;
  // Pointer-validated; vtable checked before the binding.
  if (rd<u64>(handler) != static_cast<u64>(base + MAP_INPUT_HANDLER_VTABLE)) return;
  if (is_map_handler_bound(base, handler)) {
    g_live_map_handler.store(static_cast<uptr>(handler), std::memory_order_release);
    g_last_map_update_us.store(now_us(), std::memory_order_release);
  } else if (g_live_map_handler.load(std::memory_order_relaxed) == static_cast<uptr>(handler)) {
    forget_map();
  }
}

void map_bind_entered(Regs* regs) {
  const u64 handler = regs->rcx;
  const uptr base = g_base.load(std::memory_order_acquire);
  if (base == 0 || !ptr_ok(handler)) return;
  // Pointer-validated; vtable and live binding checked.
  if (rd<u64>(handler) != static_cast<u64>(base + MAP_INPUT_HANDLER_VTABLE) || !is_map_handler_bound(base, handler)) {
    return;
  }
  g_live_map_handler.store(static_cast<uptr>(handler), std::memory_order_release);
  g_last_map_update_us.store(now_us(), std::memory_order_release);
  if (const auto cam = widget_from_holder(rd<u64>(handler + 0x30)); cam && (*cam & 0x0f) == 0) {
    g_live_map_cam.store(static_cast<uptr>(*cam), std::memory_order_release);
  }
}

void map_unbind_or_dtor_entered(Regs* regs) {
  const uptr handler = static_cast<uptr>(regs->rcx);
  if (handler != 0 && g_live_map_handler.load(std::memory_order_acquire) == handler) forget_map();
}

/// Before the title centres the map's cursor: put it where the mouse is.
void map_center_cursor_before(Regs* regs) {
  if (gameinput::f10_open() || !g_cursor_active.load(std::memory_order_relaxed)) return;
  const uptr base = g_base.load(std::memory_order_acquire);
  if (base == 0 || !ptr_ok(regs->rcx) || !ptr_ok(regs->rdx)) return;
  const std::array<float, 2> norm = cursor_norm();
  // `rdx` points to the call's cursor buffer on the stack.
  wr<std::array<float, 2>>(regs->rdx, norm);
  if (g_helpers_ok.load(std::memory_order_relaxed) && rd<u8>(regs->rcx + 0x159) == 0) {
    title_fn<void(u64, u8)>(base + MAP_SET_CURSOR_ACTIVE)(regs->rcx, 1);
  }
}

void map_get_cam_before(Regs* regs) {
  const uptr after = g_map_cam_after.load(std::memory_order_relaxed);
  if (after == 0) return;
  t_map_cam_calls.push_back(regs->ret);
  regs->ret = after;
}

/// The world points under the drag's two cursor positions, through the map's
/// own screen-to-world call: the map moves exactly with the mouse.
std::optional<std::array<float, 2>> raycast_map_drag_world_delta(uptr base, u64 map_cam, std::array<float, 2> prev_norm,
                                                                 std::array<float, 2> cur_norm, float sens,
                                                                 bool invert) {
  if (!g_raycast_ok.load(std::memory_order_relaxed) || prev_norm == cur_norm || !std::isfinite(prev_norm[0]) ||
      !std::isfinite(prev_norm[1]) || !std::isfinite(cur_norm[0]) || !std::isfinite(cur_norm[1])) {
    return std::nullopt;
  }
  // `map_cam` is a live `MapCam*`; the call's prologue matched at install.
  const u64 vp_ctx = rd<u64>(map_cam + 0x1c0);
  if (!ptr_ok(vp_ctx)) return std::nullopt;
  const float z_plane = rd<float>(map_cam + 0x308);
  if (!std::isfinite(z_plane)) return std::nullopt;
  const auto to_world = title_fn<u8(u64, const float*, float, float*)>(base + MAP_SCREEN_NORM_TO_WORLD);
  const auto [safe_prev, safe_cur] = detail::clamp_drag_ray_pair(prev_norm, cur_norm);
  const AlignedVec4 a{{safe_prev[0], safe_prev[1], 0.0f, 0.0f}};
  const AlignedVec4 b{{safe_cur[0], safe_cur[1], 0.0f, 0.0f}};
  const float nan = std::numeric_limits<float>::quiet_NaN();
  AlignedVec4 wa{{nan, nan, nan, nan}};
  AlignedVec4 wb{{nan, nan, nan, nan}};
  if (to_world(vp_ctx, a.v, z_plane, wa.v) == 0 || to_world(vp_ctx, b.v, z_plane, wb.v) == 0) return std::nullopt;
  const float user_mul = (sens / DEFAULT_MAP_DRAG_SENS) * (invert ? -1.0f : 1.0f);
  const float dx = (wa.v[0] - wb.v[0]) * user_mul;
  const float dy = (wa.v[1] - wb.v[1]) * user_mul;
  if (!std::isfinite(dx) || !std::isfinite(dy) || (dx == 0.0f && dy == 0.0f) || std::hypot(dx, dy) > 8'000.0f) {
    return std::nullopt;
  }
  return std::array<float, 2>{dx, dy};
}

/// Turns the map's cursor on if it is off, as `MapInputHandler::OnInputEvent` does.
void ensure_map_cursor_ready(uptr base, u64 handler) {
  if (!g_helpers_ok.load(std::memory_order_relaxed)) return;
  // A live handler on the map's thread; prologues matched at install.
  if (rd<u8>(handler + 0x159) == 0) {
    title_fn<void(u64)>(base + MAP_INIT_CURSOR)(handler);
    title_fn<void(u64, u8)>(base + MAP_SET_CURSOR_ACTIVE)(handler, 1);
  }
}

/// Stops a pan the title is easing toward, so the drag wins.
void cancel_map_pan_lerp(u64 map_cam) noexcept {
  if (rd<u32>(map_cam + 0x350) != 0) {
    wr<u32>(map_cam + 0x350, 0);
    wr<u32>(map_cam + 0x478, 0);
  }
}

/// Tells the map it was panned or zoomed (its idle timer, the "panned" flag).
void notify_map_pan_or_zoom(uptr base, u64 handler) {
  if (!g_helpers_ok.load(std::memory_order_relaxed)) return;
  const u64 map_mgr = rd<u64>(base + MAP_MGR);
  if (ptr_ok(map_mgr)) title_fn<void(u64)>(base + MAP_MGR_RESET_IDLE)(map_mgr);
  title_fn<void(u64, u8)>(base + MAP_MARK_PANNED)(handler, 1);
}

void after_pan_or_zoom(uptr base, u64 map_cam, u64 handler) {
  if (!g_helpers_ok.load(std::memory_order_relaxed)) return;
  wr<u8>(map_cam + 0x48b, 2);
  title_fn<void(u64)>(base + MAP_ON_DRAG_POST)(map_cam);
  notify_map_pan_or_zoom(base, handler);
}

std::pair<std::optional<DragStep>, i32> take_map_inputs() {
  std::optional<DragStep> step;
  {
    const std::lock_guard lock(g_drag_mutex);
    step = g_drag_step;
    g_drag_step.reset();
  }
  return {step, g_wheel_delta.exchange(0, std::memory_order_acq_rel)};
}

/// The map's `MapCam` getter returned (on the title's map thread): put the
/// map's cursor where the mouse is, and apply the drag and the wheel.
void map_cam_returned(u64 rax, u64* slot) {
  if (t_map_cam_calls.empty()) {
    // The Rust's `hook_return_lost`: the real return address is gone.
    LARP_LOG(Error, "mapmouse", "the return of a hooked call was lost: the map camera hook (mapmouse)");
    std::abort();
  }
  *slot = t_map_cam_calls.back();
  t_map_cam_calls.pop_back();
  const uptr base = g_base.load(std::memory_order_acquire);
  if (base == 0 || !ptr_ok(rax) || (rax & 0x0f) != 0) {
    (void)take_map_inputs();
    return;
  }
  g_live_map_cam.store(static_cast<uptr>(rax), std::memory_order_release);
  const u64 handler = g_live_map_handler.load(std::memory_order_acquire);
  // Both pointer-validated before the map's state is read.
  if (!is_map_active_at(base, handler, rax, true)) {
    (void)take_map_inputs();
    return;
  }
  g_last_map_update_us.store(now_us(), std::memory_order_release);
  if (!g_logged_active.exchange(true, std::memory_order_relaxed)) {
    LARP_LOG(Info, "mapmouse",
             "mouse and keyboard: the world map is open (mouse cursor, click, drag and wheel on it)");
  }
  // While the map is still opening, keep what was queued.
  if (rd<u32>(rax + 0x450) != 0) return;
  const auto [drag_step, wheel_delta] = take_map_inputs();
  const bool mouse_cursor = g_cursor_active.load(std::memory_order_relaxed);
  if (!mouse_cursor && !drag_step && wheel_delta == 0) return;
  // `handler` and `rax` are validated this frame, and every helper's
  // prologue matched at install.
  if (g_helpers_ok.load(std::memory_order_relaxed) && mouse_cursor) {
    ensure_map_cursor_ready(base, handler);
    // Keeps the cursor from locking onto a blip or pulling the map toward it.
    wr<u8>(rax + 0x48b, 2);
    const std::array<float, 2> norm = cursor_norm();
    title_fn<void(u64, const float*)>(base + MAP_SET_CURSOR_NORM)(handler, norm.data());
    title_fn<void(u64, u8)>(base + MAP_SET_CURSOR_ACTIVE)(handler, 1);
  }
  if (drag_step) {
    const DragStep& drag = *drag_step;
    ensure_map_cursor_ready(base, handler);
    cancel_map_pan_lerp(rax);
    const float sens = drag_sens();
    const bool invert = drag_inverted();
    std::array<float, 2> world{};
    if (const auto cast = raycast_map_drag_world_delta(base, rax, drag.prev_norm, drag.cur_norm, sens, invert)) {
      world = *cast;
    } else {
      const float heading = rd<float>(rax + 0x238);
      const float zoom = rd<float>(rax + 0x314);
      world = detail::map_drag_world_delta(drag.dx_px, drag.dy_px, heading, zoom, sens, invert);
    }
    if (std::isfinite(world[0]) && std::isfinite(world[1]) && (world[0] != 0.0f || world[1] != 0.0f)) {
      const AlignedVec4 delta{{world[0], world[1], 0.0f, 0.0f}};
      (void)title_fn<u8(u64, const float*)>(base + MAP_ADD_TARGET_DELTA)(rax, delta.v);
      after_pan_or_zoom(base, rax, handler);
      if (!g_logged_drag.exchange(true, std::memory_order_relaxed)) {
        LARP_LOG(Info, "mapmouse", "mouse and keyboard: map dragged", log_arg("dx_px", drag.dx_px),
                 log_arg("dy_px", drag.dy_px), log_arg("world_dx", world[0]), log_arg("world_dy", world[1]));
      }
    }
  }
  if (wheel_delta != 0 && g_zoom_ok.load(std::memory_order_relaxed)) {
    ensure_map_cursor_ready(base, handler);
    cancel_map_pan_lerp(rax);
    const bool in_interior = rd<u8>(rax + 0x3cc) != 0;
    if (in_interior) {
      // Wheel down in an interior's view: back to the world map.
      if (wheel_delta < 0 && g_helpers_ok.load(std::memory_order_relaxed)) {
        const u64 map_mgr = rd<u64>(base + MAP_MGR);
        const bool locked = ptr_ok(map_mgr) && rd<u8>(map_mgr + 0x486) != 0;
        if (!locked) {
          title_fn<void(u64, u8, u8)>(base + MAP_SET_INTERIOR_MODE)(rax, 0, 1);
          title_fn<void(u64, u8)>(base + MAP_SET_CURSOR_ACTIVE)(handler, 1);
          notify_map_pan_or_zoom(base, handler);
        }
      }
    } else {
      const float steps = std::clamp(static_cast<float>(wheel_delta) / 120.0f, -12.0f, 12.0f);
      const float factor = std::pow(1.24f, steps);
      if (std::isfinite(factor) && factor > 0.0f) {
        const std::array<float, 2> n = cursor_norm();
        const AlignedVec4 pivot{{n[0], n[1], 0.0f, 0.0f}};
        (void)title_fn<u8(u64, float, const float*)>(base + MAP_ZOOM_STEP_PIVOT)(rax, factor, pivot.v);
        after_pan_or_zoom(base, rax, handler);
        if (!g_logged_zoom.exchange(true, std::memory_order_relaxed)) {
          LARP_LOG(Info, "mapmouse", "mouse and keyboard: map zoomed at the cursor",
                   log_arg("wheel_delta", wheel_delta), log_arg("factor", factor), log_arg("nx", n[0]),
                   log_arg("ny", n[1]));
        }
      }
    }
  }
}

// ---------------------------------------------------------------------------
// The mouse on the map (the window's thread, and the pad's poll).
// ---------------------------------------------------------------------------

std::optional<std::array<float, 2>> client_norm(void* hwnd, i32 x, i32 y) noexcept {
  const auto size = os_client_size(hwnd);
  if (!size) return std::nullopt;
  return detail::client_norm(x, y, size->first, size->second);
}

constexpr i32 sat_add(i32 a, i32 b) noexcept {
  const i64 s = static_cast<i64>(a) + b;
  return s > std::numeric_limits<i32>::max()   ? std::numeric_limits<i32>::max()
         : s < std::numeric_limits<i32>::min() ? std::numeric_limits<i32>::min()
                                               : static_cast<i32>(s);
}

void queue_drag(i32 dx, i32 dy, std::array<float, 2> prev_norm, std::array<float, 2> cur_norm) {
  const std::lock_guard lock(g_drag_mutex);
  if (g_drag_step) {
    g_drag_step->cur_norm = cur_norm;
    g_drag_step->dx_px = sat_add(g_drag_step->dx_px, dx);
    g_drag_step->dy_px = sat_add(g_drag_step->dy_px, dy);
  } else {
    g_drag_step = DragStep{prev_norm, cur_norm, dx, dy};
  }
}

}  // namespace

namespace detail {

std::optional<std::array<float, 2>> client_norm(i32 x, i32 y, i32 width, i32 height) noexcept {
  if (width <= 0 || height <= 0) return std::nullopt;
  return std::array<float, 2>{std::clamp(static_cast<float>(x) / static_cast<float>(width), 0.0f, 1.0f),
                              std::clamp(static_cast<float>(y) / static_cast<float>(height), 0.0f, 1.0f)};
}

MapMouse map_mouse(std::optional<std::string_view> value) noexcept {
  if (!value) return MapMouse::Full;
  const std::string_view v = trim(*value);
  if (v == "0") return MapMouse::Off;
  if (v.size() == 5) {
    const char* want = "wheel";
    bool same = true;
    for (usize i = 0; i < 5; ++i) {
      const char c = v[i] >= 'A' && v[i] <= 'Z' ? static_cast<char>(v[i] - 'A' + 'a') : v[i];
      same = same && c == want[i];
    }
    if (same) return MapMouse::Wheel;
  }
  return MapMouse::Full;
}

std::array<float, 2> map_stage_to_output(std::array<float, 2> point, std::pair<u32, u32> stage,
                                         std::pair<u32, u32> output) noexcept {
  const float sw = static_cast<float>(stage.first);
  const float sh = static_cast<float>(stage.second);
  const float scale = std::min(sw, sh * 16.0f / 9.0f) / 3840.0f;
  const float ox = std::max((sw - sh * 16.0f / 9.0f) * 0.5f, 0.0f);
  const float oy = std::max((sh - sw * 9.0f / 16.0f) * 0.5f, 0.0f);
  return {(point[0] * scale + ox) * static_cast<float>(output.first) / sw,
          (point[1] * scale + oy) * static_cast<float>(output.second) / sh};
}

std::array<float, 2> map_drag_world_delta(i32 dx_px, i32 dy_px, float heading_deg, float zoom, float sens,
                                          bool invert) noexcept {
  if (dx_px == 0 && dy_px == 0) return {0.0f, 0.0f};
  const float sign = invert ? -1.0f : 1.0f;
  const float u = -static_cast<float>(dx_px) * sign;
  const float v = static_cast<float>(dy_px) * sign;
  const float safe_zoom = std::isfinite(zoom) && zoom > 0.05f ? zoom : 1.0f;
  const float scale = sens / safe_zoom;
  const float rad = std::isfinite(heading_deg) ? heading_deg * (std::numbers::pi_v<float> / 180.0f) : 0.0f;
  const float sin_h = std::sin(rad);
  const float cos_h = std::cos(rad);
  return {(u * cos_h + v * sin_h) * scale, (v * cos_h - u * sin_h) * scale};
}

std::pair<std::array<float, 2>, std::array<float, 2>> clamp_drag_ray_pair(std::array<float, 2> prev_norm,
                                                                          std::array<float, 2> cur_norm) noexcept {
  const auto in_safe_viewport = [](const std::array<float, 2>& p) {
    return p[0] >= 0.02f && p[0] <= 0.98f && p[1] >= 0.12f && p[1] <= 0.98f;
  };
  if (in_safe_viewport(prev_norm) && in_safe_viewport(cur_norm)) return {prev_norm, cur_norm};
  const float dnx = std::clamp(cur_norm[0] - prev_norm[0], -0.8f, 0.8f);
  const float dny = std::clamp(cur_norm[1] - prev_norm[1], -0.7f, 0.7f);
  return {{0.5f - 0.5f * dnx, 0.5f - 0.5f * dny}, {0.5f + 0.5f * dnx, 0.5f + 0.5f * dny}};
}

void accumulate_touchpad_drag(std::optional<DragStep>& slot, float dnx, float dny) noexcept {
  if (!std::isfinite(dnx) || !std::isfinite(dny) || (dnx == 0.0f && dny == 0.0f)) return;
  // Rust's `as i32` of a rounded float saturates.
  const auto px = [](float n) {
    const float r = std::round(n * TOUCHPAD_MAP_PX);
    if (r >= 2147483648.0f) return std::numeric_limits<i32>::max();
    if (r <= -2147483648.0f) return std::numeric_limits<i32>::min();
    return static_cast<i32>(r);
  };
  const i32 dx_px = px(dnx);
  const i32 dy_px = px(dny);
  if (slot) {
    slot->cur_norm[0] = std::clamp(slot->cur_norm[0] + dnx, 0.05f, 0.95f);
    slot->cur_norm[1] = std::clamp(slot->cur_norm[1] + dny, 0.15f, 0.95f);
    slot->dx_px = sat_add(slot->dx_px, dx_px);
    slot->dy_px = sat_add(slot->dy_px, dy_px);
  } else {
    slot = DragStep{{0.5f, 0.5f}, {std::clamp(0.5f + dnx, 0.05f, 0.95f), std::clamp(0.5f + dny, 0.15f, 0.95f)},
                    dx_px, dy_px};
  }
}

void Ui::push(Press press, u64 now) {
  std::erase_if(pulses, [&](const Pulse& p) { return p.press == press; });
  pulses.push_back(Pulse{press, now, 0});
}

bool Ui::sync(bool on_map_now) {
  if (on_map_now != on_map) {
    *this = Ui{};
    on_map = on_map_now;
    if (on_map_now) {
      // Plain key state queries.
      const auto down = [](int vk) { return os_key_down(vk); };
      swallow_lmb = down(0x01);
      swallow_rmb = down(0x02);
      swallow_mmb = down(0x04);
    }
  }
  return on_map_now;
}

std::optional<Moved> Ui::moved(i32 x, i32 y, std::array<float, 2> norm) noexcept {
  std::optional<Moved> out;
  for (std::optional<Held>* button : {&lmb, &mmb}) {
    if (!*button) continue;
    Held& held = **button;
    std::optional<Moved> step;
    if (held.dragged) {
      step = Moved{x - held.last.first, y - held.last.second, held.last_norm};
    } else {
      const i32 dx = x - held.origin.first;
      const i32 dy = y - held.origin.second;
      if (dx * dx + dy * dy >= MAP_DRAG_THRESHOLD_SQ) {
        held.dragged = true;
        step = Moved{dx, dy, held.last_norm};
      }
    }
    if (held.dragged) {
      held.last = {x, y};
      held.last_norm = norm;
    }
    // Both buttons dragging: one of them moves the map.
    if (!out) out = step;
  }
  return out;
}

i32 wheel_delta(uptr wparam, bool invert) noexcept {
  const i32 delta = static_cast<i16>(static_cast<u16>((wparam >> 16) & 0xffff));
  return invert ? -delta : delta;
}

std::optional<Press> wheel_press(i32 delta) noexcept {
  if (delta > 0) return Press::RightTrigger;
  if (delta < 0) return Press::LeftTrigger;
  return std::nullopt;
}

}  // namespace detail

bool wheel_only() { return on() && mode() == MapMouse::Wheel; }

bool is_map_active() {
  const uptr base = g_base.load(std::memory_order_acquire);
  if (base == 0 || gameinput::f10_open()) return false;
  const u64 handler = g_live_map_handler.load(std::memory_order_acquire);
  const u64 map_cam = g_live_map_cam.load(std::memory_order_acquire);
  const u64 last = g_last_map_update_us.load(std::memory_order_acquire);
  const bool recent = last != 0 && sat_sub(now_us(), last) <= MAP_UPDATE_STALE_US;
  // The base is set only for the matching build.
  return is_map_active_at(base, handler, map_cam, recent);
}

void on_touchpad_drag(float dnx, float dny) {
  if (g_base.load(std::memory_order_acquire) == 0 || !is_map_active()) return;
  if (!std::isfinite(dnx) || !std::isfinite(dny) || (dnx == 0.0f && dny == 0.0f)) return;
  // Keep the centred gamepad reticle active instead of a stale mouse corner.
  g_cursor_active.store(false, std::memory_order_relaxed);
  set_cursor_norm({0.5f, 0.5f});
  const std::lock_guard lock(g_drag_mutex);
  detail::accumulate_touchpad_drag(g_drag_step, dnx, dny);
}

void on_touchpad_zoom(i32 delta) {
  if (g_base.load(std::memory_order_acquire) == 0 || delta == 0 || !is_map_active()) return;
  g_cursor_active.store(false, std::memory_order_relaxed);
  set_cursor_norm({0.5f, 0.5f});
  if (g_zoom_ok.load(std::memory_order_relaxed)) g_wheel_delta.fetch_add(delta, std::memory_order_relaxed);
}

void on_message(void* hwnd, u32 message, uptr wparam, iptr lparam) {
  if (!on() || g_base.load(std::memory_order_relaxed) == 0) return;
  const std::lock_guard lock(g_ui_mutex);
  Ui& ui = g_ui;
  if (!ui.sync(is_map_active())) return;
  const i32 x = static_cast<i16>(static_cast<u16>(lparam & 0xffff));
  const i32 y = static_cast<i16>(static_cast<u16>((lparam >> 16) & 0xffff));
  const u64 now = now_us();
  namespace wm = larp::hle::wm;
  switch (message) {
    case wm::kWmMouseMove: {
      const auto norm = client_norm(hwnd, x, y);
      if (!norm) return;
      set_cursor_norm(*norm);
      g_cursor_active.store(true, std::memory_order_relaxed);
      if (const auto step = ui.moved(x, y, *norm); step && (step->dx != 0 || step->dy != 0)) {
        queue_drag(step->dx, step->dy, step->prev_norm, *norm);
      }
      break;
    }
    case wm::kWmLButtonDown:
    case wm::kWmMButtonDown: {
      const std::array<float, 2> norm = client_norm(hwnd, x, y).value_or(cursor_norm());
      set_cursor_norm(norm);
      g_cursor_active.store(true, std::memory_order_relaxed);
      const detail::Held held{{x, y}, {x, y}, norm, false};
      if (message == wm::kWmLButtonDown) {
        if (!ui.swallow_lmb) ui.lmb = held;
      } else if (!ui.swallow_mmb) {
        ui.mmb = held;
      }
      break;
    }
    case wm::kWmLButtonUp: {
      ui.swallow_lmb = false;
      const std::optional<detail::Held> held = ui.lmb;
      ui.lmb.reset();
      if (held && !held->dragged) ui.push(Press::A, now);
      break;
    }
    case wm::kWmMButtonUp: {
      ui.swallow_mmb = false;
      const std::optional<detail::Held> held = ui.mmb;
      ui.mmb.reset();
      if (held && !held->dragged) ui.push(Press::X, now);
      break;
    }
    case wm::kWmRButtonDown:
      if (!ui.swallow_rmb) ui.push(Press::B, now);
      break;
    case wm::kWmRButtonUp:
      ui.swallow_rmb = false;
      break;
    case wm::kWmXButtonDown:
      switch ((wparam >> 16) & 0xffff) {
        case 1: ui.push(Press::LeftShoulder, now); break;
        case 2: ui.push(Press::RightShoulder, now); break;
        default: break;
      }
      break;
    case wm::kWmMouseWheel: {
      const i32 delta = detail::wheel_delta(wparam, wheel_inverted());
      const bool only_wheel = mode() == MapMouse::Wheel;
      if (!only_wheel) g_cursor_active.store(true, std::memory_order_relaxed);
      if (g_zoom_ok.load(std::memory_order_relaxed) && !only_wheel) {
        g_wheel_delta.fetch_add(delta, std::memory_order_relaxed);
      } else if (const auto press = detail::wheel_press(delta)) {
        // No zoom call, or no cursor to zoom around (wheel only): the
        // triggers zoom.
        ui.push(*press, now);
      }
      break;
    }
    default: break;
  }
}

void on_focus_lost() {
  {
    const std::lock_guard lock(g_ui_mutex);
    const bool on_map = g_ui.on_map;
    g_ui = Ui{};
    g_ui.on_map = on_map;
  }
  {
    const std::lock_guard lock(g_drag_mutex);
    g_drag_step.reset();
  }
  g_wheel_delta.store(0, std::memory_order_relaxed);
}

MapPad pad() {
  MapPad out;
  if (!on() || g_base.load(std::memory_order_relaxed) == 0) return out;
  const std::lock_guard lock(g_ui_mutex);
  Ui& ui = g_ui;
  if (!ui.sync(is_map_active())) return out;
  const u64 now = now_us();
  std::erase_if(ui.pulses, [&](const detail::Pulse& p) {
    const u64 age = sat_sub(now, p.start_us);
    return !(age < PULSE_MAX_US && (age < PULSE_MIN_US || p.polls < PULSE_MIN_POLLS));
  });
  for (detail::Pulse& p : ui.pulses) {
    p.polls += 1;
    switch (p.press) {
      case Press::A: out.a = true; break;
      case Press::B: out.b = true; break;
      case Press::X: out.x = true; break;
      case Press::LeftShoulder: out.left_shoulder = true; break;
      case Press::RightShoulder: out.right_shoulder = true; break;
      case Press::LeftTrigger: out.left_trigger = true; break;
      case Press::RightTrigger: out.right_trigger = true; break;
    }
  }
  return out;
}

void install(uptr base) {
  if (!hooks_on()) return;
  if (!bytes_match(base, MAP_UPDATE_ENTRY, MAP_UPDATE_PROLOGUE) || !bytes_match(base, MAP_BIND_INPUT, MAP_BIND_PROLOGUE) ||
      !bytes_match(base, MAP_DTOR_ENTRY, MAP_DTOR_PROLOGUE)) {
    LARP_LOG(Info, "mapmouse", "mouse and keyboard: not build 1.0.2.1's map: no mouse on the map");
    return;
  }
  // SEAM: the virtual HUD's map hover coordinate hook (`map_hover_coordinates`
  // at site 0x142323009, target 0x142324d50) is placed by the Rust when
  // `larp_gpu::hud_layout::virtual_hud()` is on and a native output size is
  // chosen. Neither is exported to this build yet; detail::map_stage_to_output
  // is the conversion it applies.
  g_base.store(base, std::memory_order_release);
  // The caller's promise; `hook_entry` checks the prologue.
  if (const Result<void> r = callhook::hook_entry(base + MAP_UPDATE_ENTRY, MAP_UPDATE_PROLOGUE, map_update_entered);
      !r) {
    g_base.store(0, std::memory_order_release);
    LARP_LOG(Warn, "mapmouse", "mouse and keyboard: no mouse on the map (its update differs)",
             log_arg("error", errc_text(r.error().code)));
    return;
  }
  if (const Result<void> r = callhook::hook_entry(base + MAP_BIND_INPUT, MAP_BIND_PROLOGUE, map_bind_entered); !r) {
    LARP_LOG(Warn, "mapmouse", "mouse and keyboard: map bind hook not placed",
             log_arg("error", errc_text(r.error().code)));
  }
  if (bytes_match(base, MAP_UNBIND_INPUT, MAP_UNBIND_CHECK)) {
    if (const Result<void> r =
            callhook::hook_entry(base + MAP_UNBIND_INPUT, MAP_UNBIND_PROLOGUE, map_unbind_or_dtor_entered);
        !r) {
      LARP_LOG(Warn, "mapmouse", "mouse and keyboard: map unbind hook not placed",
               log_arg("error", errc_text(r.error().code)));
    }
  }
  if (const Result<void> r = callhook::hook_entry(base + MAP_DTOR_ENTRY, MAP_DTOR_PROLOGUE, map_unbind_or_dtor_entered);
      !r) {
    LARP_LOG(Warn, "mapmouse", "mouse and keyboard: map destructor hook not placed",
             log_arg("error", errc_text(r.error().code)));
  }
  if (!bytes_match(base, MAP_ADD_TARGET_DELTA, MAP_ADD_TARGET_DELTA_PROLOGUE)) {
    LARP_LOG(Warn, "mapmouse",
             "mouse and keyboard: the map's pan call differs: clicks only, no cursor, drag or wheel zoom");
    return;
  }
  const Result<uptr> stub = callhook::after_stub(map_cam_returned);
  if (!stub) {
    LARP_LOG(Warn, "mapmouse", "mouse and keyboard: map cursor, drag and zoom off (after_stub failed)",
             log_arg("error", errc_text(stub.error().code)));
    return;
  }
  g_map_cam_after.store(*stub, std::memory_order_relaxed);
  // The caller's promise; `redirect_call` checks the call's target.
  if (const Result<void> r =
          callhook::redirect_call(base + MAP_GET_CAM_SITE, base + MAP_GET_CAM_TARGET, map_get_cam_before);
      !r) {
    LARP_LOG(Warn, "mapmouse", "mouse and keyboard: map cursor, drag and zoom off (call site differs)",
             log_arg("error", errc_text(r.error().code)));
    return;
  }
  const bool zoom_ok = bytes_match(base, MAP_ZOOM_STEP_PIVOT, MAP_ZOOM_STEP_PIVOT_PROLOGUE);
  g_zoom_ok.store(zoom_ok, std::memory_order_release);
  const bool raycast_ok = bytes_match(base, MAP_SCREEN_NORM_TO_WORLD, MAP_SCREEN_NORM_TO_WORLD_PROLOGUE);
  g_raycast_ok.store(raycast_ok, std::memory_order_release);
  const bool helpers_ok = bytes_match(base, MAP_SET_INTERIOR_MODE, MAP_SET_INTERIOR_MODE_PROLOGUE) &&
                          bytes_match(base, MAP_ON_DRAG_POST, MAP_ON_DRAG_POST_PROLOGUE) &&
                          bytes_match(base, MAP_SET_CURSOR_NORM, MAP_SET_CURSOR_NORM_PROLOGUE) &&
                          bytes_match(base, MAP_INIT_CURSOR, MAP_INIT_CURSOR_PROLOGUE) &&
                          bytes_match(base, MAP_SET_CURSOR_ACTIVE, MAP_SET_CURSOR_ACTIVE_PROLOGUE) &&
                          bytes_match(base, MAP_MARK_PANNED, MAP_MARK_PANNED_PROLOGUE) &&
                          bytes_match(base, MAP_MGR_RESET_IDLE, MAP_MGR_RESET_IDLE_PROLOGUE);
  g_helpers_ok.store(helpers_ok, std::memory_order_release);
  bool cursor_kept = false;
  if (helpers_ok) {
    const Result<void> r =
        callhook::redirect_call(base + MAP_CENTER_CURSOR_SITE, base + MAP_SET_CURSOR_NORM, map_center_cursor_before);
    cursor_kept = r.has_value();
    if (!r) {
      LARP_LOG(Warn, "mapmouse", "mouse and keyboard: map cursor centring hook not placed",
               log_arg("error", errc_text(r.error().code)));
    }
  }
  LARP_LOG(Info, "mapmouse",
           "mouse and keyboard: map mouse hooks installed (click = A, drag pans, wheel zooms, right click = B)",
           log_arg("at", std::format("{:#x}", PREFERRED + MAP_GET_CAM_SITE)), log_arg("zoom_ok", zoom_ok),
           log_arg("raycast_ok", raycast_ok), log_arg("helpers_ok", helpers_ok), log_arg("cursor_kept", cursor_kept),
           log_arg("drag_sens", drag_sens()));
}

}  // namespace larp::hle::mapmouse
