// The Windows sides of gameinput's mouse (mouse_store.h): the controls store's platform side (the
// environment, a file's bytes, the executable's path) and the capture's os_* over the real cursor and
// Raw Input. The capture engine itself (the state, the window messages, the pad) is in mouse.cpp.
#include "larp/hle/modules/gameinput/mouse.h"

#include <array>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "larp/core/base.h"
#include "larp/core/platform.h"

#include <windows.h>

#include "mouse_store.h"

namespace larp::hle::gameinput::mouse {

// The controls store's platform side (mouse_store.h): the environment, a file's bytes, the executable's path.
namespace store {

/// An environment variable's text (UTF-8); nullopt when unset.
std::optional<std::string> env_text(const wchar_t* name) {
  const DWORD need = GetEnvironmentVariableW(name, nullptr, 0);
  if (need == 0) return std::nullopt;
  std::wstring value(need, L'\0');
  const DWORD got = GetEnvironmentVariableW(name, value.data(), need);
  if (got >= need) return std::nullopt;
  value.resize(got);
  return path_text(Path(value));
}

/// A file's bytes; nullopt when it cannot be read.
std::optional<std::vector<u8>> read_bytes(const Path& path) {
  const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return std::nullopt;
  std::vector<u8> out;
  std::array<u8, 4096> buf{};
  for (;;) {
    DWORD n = 0;
    if (ReadFile(file, buf.data(), static_cast<DWORD>(buf.size()), &n, nullptr) == 0) {
      CloseHandle(file);
      return std::nullopt;
    }
    if (n == 0) break;
    out.insert(out.end(), buf.data(), buf.data() + n);
  }
  CloseHandle(file);
  return out;
}

std::optional<Path> exe_path() {
  std::wstring name(1024, L'\0');
  const DWORD n = GetModuleFileNameW(nullptr, name.data(), static_cast<DWORD>(name.size()));
  if (n == 0 || n >= name.size()) return std::nullopt;
  name.resize(n);
  return Path(name);
}

}  // namespace store

namespace {

/// Pins the cursor to a 1x1 clip at the client area's centre while captured.
/// A clip of the whole client area lets the pointer ride the edges and
/// stalls the relative raw input deltas.
void clip_cursor_to_client_center(HWND hwnd) {
  RECT rc{};
  if (GetClientRect(hwnd, &rc) == 0) return;
  POINT center{(rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2};
  ClientToScreen(hwnd, &center);
  (void)SetCursorPos(center.x, center.y);
  const RECT clip{center.x, center.y, center.x + 1, center.y + 1};
  ClipCursor(&clip);
}

}  // namespace

bool os_register_raw_mouse(uptr hwnd) {
  {
    const std::lock_guard lock(g_mock_mutex);
    if (g_mock.on) {
      g_mock.ops.push_back(detail::OsCall{detail::OsOp::RegisterRaw, hwnd});
      return g_mock.register_result;
    }
  }
  RAWINPUTDEVICE rid{};
  rid.usUsagePage = 0x01;  // HID_USAGE_PAGE_GENERIC
  rid.usUsage = 0x02;      // HID_USAGE_GENERIC_MOUSE
  rid.dwFlags = 0;
  rid.hwndTarget = reinterpret_cast<HWND>(hwnd);
  return RegisterRawInputDevices(&rid, 1, sizeof rid) != 0;
}

void os_clip_center(uptr hwnd) {
  if (mocked(detail::OsOp::ClipCenter, hwnd)) return;
  clip_cursor_to_client_center(reinterpret_cast<HWND>(hwnd));
}

void os_hide_cursor() {
  if (mocked(detail::OsOp::HideCursor, 0)) return;
  while (ShowCursor(FALSE) >= 0) {
  }
}

void os_show_cursor() {
  if (mocked(detail::OsOp::ShowCursor, 0)) return;
  while (ShowCursor(TRUE) < 0) {
  }
}

void os_unclip() {
  if (mocked(detail::OsOp::Unclip, 0)) return;
  ClipCursor(nullptr);
}

void os_post_cursor_sync(uptr hwnd) {
  if (hwnd == 0) return;
  if (mocked(detail::OsOp::PostCursorSync, hwnd)) return;
  (void)PostMessageW(reinterpret_cast<HWND>(hwnd), WM_NULL, 0, 0);
}

std::optional<std::pair<i32, i32>> os_raw_mouse_delta(iptr lparam) {
  {
    const std::lock_guard lock(g_mock_mutex);
    if (g_mock.on) return g_mock.raw_delta;
  }
  RAWINPUT raw{};
  UINT size = sizeof raw;
  const UINT got =
      GetRawInputData(reinterpret_cast<HRAWINPUT>(lparam), RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER));
  if (got == static_cast<UINT>(-1)) return std::nullopt;
  if (raw.header.dwType != RIM_TYPEMOUSE) return std::nullopt;
  // Absolute positions (a tablet, a remote session) are not motion.
  if ((raw.data.mouse.usFlags & 1) != 0) return std::nullopt;
  return std::pair<i32, i32>{raw.data.mouse.lLastX, raw.data.mouse.lLastY};
}

bool os_is_foreground(uptr hwnd) {
  {
    const std::lock_guard lock(g_mock_mutex);
    if (g_mock.on) return false;
  }
  return hwnd != 0 && GetForegroundWindow() == reinterpret_cast<HWND>(hwnd);
}

void os_clear_cursor() { (void)SetCursor(nullptr); }

}  // namespace larp::hle::gameinput::mouse
