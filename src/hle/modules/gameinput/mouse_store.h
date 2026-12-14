// gameinput's controls store and its mouse capture, shared by mouse.cpp (the store and the settings read from it
// and the capture engine itself) and mouse_win.cpp (the store's and the capture's Windows side: raw input, the
// cursor, the foreground window). The platform side is the functions and the os_* below.
#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "larp/core/base.h"
#include "larp/core/platform.h"
#include "larp/hle/modules/gameinput.h"
#include "larp/hle/modules/gameinput/controls.h"
#include "larp/hle/modules/gameinput/mouse.h"

namespace larp::hle::gameinput::mouse::store {

/// The released build's log target for these lines.
inline constexpr char kModule[] = "larp_hle::modules::gameinput::mouse";

constexpr bool is_space(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

inline std::string_view trim(std::string_view s) noexcept {
  while (!s.empty() && is_space(s.front())) s.remove_prefix(1);
  while (!s.empty() && is_space(s.back())) s.remove_suffix(1);
  return s;
}

// ---- The platform side (mouse_win.cpp) ----

/// An environment variable's text (UTF-8); nullopt when unset.
std::optional<std::string> env_text(const wchar_t* name);
/// A file's bytes; nullopt when it cannot be read.
std::optional<std::vector<u8>> read_bytes(const Path& path);
/// The running executable's path, where controls.ini is looked for first.
std::optional<Path> exe_path();

// ---- The store (mouse.cpp) ----

extern std::atomic<bool> g_store_init;
extern std::atomic<bool> g_live_enabled;
extern std::atomic<u64> g_config_rev;
extern std::atomic<u32> g_sens_bits;
extern std::atomic<bool> g_invert_y;
extern std::atomic<bool> g_wheel_invert;
extern std::atomic<bool> g_lmb_melee;
extern std::atomic<u32> g_ads_sens_bits;
extern std::atomic<u32> g_walk_scale_bits;
extern std::atomic<u8> g_vehicle_auto_center;
extern std::atomic<bool> g_keyboard_driving;
extern std::atomic<u32> g_drag_range_bits;
extern std::atomic<bool> g_flight_mouse;

struct LiveStore {
  controls::Controls controls;
  std::shared_ptr<const Bindings> bindings;
};

extern std::mutex g_store_mutex;
extern std::unique_ptr<LiveStore> g_store;

/// `first`, else `second` (the variable's older name).
std::optional<std::string> env_either(const wchar_t* first, const wchar_t* second);
void sync_atomics(const LiveStore& s);
std::string names_of(std::span<const u8> vks);
/// `controls.ini`, looked for and read as the released build does, and the environment's part.
controls::Controls read_controls();
/// The store, read at the first call (g_store_mutex held).
LiveStore& store_locked();
void init_store();
/// The bindings in use.
std::shared_ptr<const Bindings> load_config();
float ads_multiplier() noexcept;
float drag_range() noexcept;

}  // namespace larp::hle::gameinput::mouse::store

namespace larp::hle::gameinput::mouse {

// ---- The capture's test mock (mouse.cpp) ----

/// The mock the tests put under the capture (detail::mock_os): while on, no
/// os_* call reaches the system and the calls are noted in `ops`.
struct MockOs {
  bool on = false;
  bool register_result = true;
  std::optional<std::pair<i32, i32>> raw_delta;
  std::vector<detail::OsCall> ops;
};
extern std::mutex g_mock_mutex;
extern MockOs g_mock;

/// Notes `op` in the mock; false when there is none (the system is asked).
bool mocked(detail::OsOp op, uptr hwnd);

// ---- The capture's platform side (mouse_win.cpp) ----

/// Registers raw mouse input for `hwnd`.
bool os_register_raw_mouse(uptr hwnd);
/// Pins the cursor to a 1x1 clip at the client area's centre while captured.
void os_clip_center(uptr hwnd);
/// Hides the cursor.
void os_hide_cursor();
/// Shows the cursor again.
void os_show_cursor();
/// Lifts the clip.
void os_unclip();
/// Posts a null message to `hwnd`, so its thread reconciles its cursor.
void os_post_cursor_sync(uptr hwnd);
/// The relative delta of a WM_INPUT record's lParam.
std::optional<std::pair<i32, i32>> os_raw_mouse_delta(iptr lparam);
/// Whether `hwnd` is the foreground window.
bool os_is_foreground(uptr hwnd);
/// Clears the cursor (WM_SETCURSOR over the client area in pad mode).
void os_clear_cursor();

}  // namespace larp::hle::gameinput::mouse
