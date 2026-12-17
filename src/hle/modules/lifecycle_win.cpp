// The title's life cycle on Windows (port of larp-hle modules/lifecycle.rs):
// the title's window through the host's user32, the theme, the IME, the
// relaunch and the end of the process; the neutral part is lifecycle.cpp.
#include "larp/hle/modules/lifecycle.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>

#include "larp/core/log.h"
#include "larp/core/platform.h"
#include "larp/hle/gpu_hooks.h"
#include "larp/hle/modules/gameinput.h"
#include "larp/hle/modules/placement.h"
#include "lifecycle_internal.h"

#include <windows.h>

namespace larp::hle::lifecycle {

using internal::trimmed;

namespace {

// The window procedure each subclassed title window had before ours, by
// window. Kept here and not in a window property (`SetPropW`), which makes a
// global atom and fails with ERROR_NOT_ENOUGH_MEMORY when the session's
// global atom table is full.
struct TitleProcs {
  std::mutex mu;
  std::unordered_map<uptr, LONG_PTR> by_window;
};
TitleProcs& title_procs() {
  static TitleProcs* p = new TitleProcs;
  return *p;
}

std::optional<std::string> environment(const wchar_t* name) {
  wchar_t text[64];
  const DWORD n = ::GetEnvironmentVariableW(name, text, static_cast<DWORD>(std::size(text)));
  if (n >= std::size(text)) return std::string("?");  // longer than any value read here
  if (n == 0 && ::GetLastError() == ERROR_ENVVAR_NOT_FOUND) return std::nullopt;
  std::string out;
  for (DWORD i = 0; i < n; ++i) out.push_back(text[i] < 0x80 ? static_cast<char>(text[i]) : '?');
  return out;
}

// ---- the title bar's theme (modules/theme.rs) ----

std::optional<u32> apps_use_light_theme() {
  DWORD value = 0;
  DWORD size = sizeof value;
  const LSTATUS status =
      ::RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &size);
  if (status != ERROR_SUCCESS) return std::nullopt;
  return static_cast<u32>(value);
}

void theme_apply(HWND hwnd) {
  std::optional<std::string> setting = environment(L"LARP_DARK_TITLE");
  if (!setting) setting = environment(L"DARNER_DARK_TITLE");
  const std::optional<bool> dark = detail::wants_dark(
      detail::theme_mode(setting ? std::optional<std::string_view>(*setting) : std::nullopt), apps_use_light_theme());
  if (!dark) return;
  using SetAttribute = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
  static const SetAttribute set_attribute = []() -> SetAttribute {
    const HMODULE dwm = ::LoadLibraryW(L"dwmapi.dll");
    return dwm ? reinterpret_cast<SetAttribute>(reinterpret_cast<void*>(::GetProcAddress(dwm, "DwmSetWindowAttribute")))
               : nullptr;
  }();
  if (set_attribute == nullptr) return;
  const BOOL value = *dark ? TRUE : FALSE;
  // DWMWA_USE_IMMERSIVE_DARK_MODE (20), or 19 as older systems number it.
  if (set_attribute(hwnd, 20, &value, sizeof value) < 0 && set_attribute(hwnd, 19, &value, sizeof value) < 0) return;
  ::SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
  LARP_LOG(Debug, "hle", "title bar theme applied", log_arg("dark", *dark));
}

// WM_SETTINGCHANGE: the system's colours changed.
void theme_apply_for_setting(HWND hwnd, LPARAM lparam) {
  if (lparam == 0) return;
  const wchar_t* const text = reinterpret_cast<const wchar_t*>(lparam);
  usize len = 0;
  while (len < 64 && text[len] != 0) ++len;
  if (std::wstring_view(text, len) == L"ImmersiveColorSet") theme_apply(hwnd);
}

// Detaches the Windows IME from `hwnd`, so that input methods never show
// candidate boxes or take keys during play. Opt out with `LARP_IME_DETACH=0`.
void detach_ime(HWND hwnd) {
  static const bool enabled = []() {
    const std::optional<std::string> v = environment(L"LARP_IME_DETACH");
    return !(v && trimmed(*v) == "0");
  }();
  if (!enabled || hwnd == nullptr) return;
  using Associate = BOOL(WINAPI*)(HWND, void*, DWORD);
  static const Associate associate = []() -> Associate {
    const HMODULE imm = ::LoadLibraryW(L"imm32.dll");
    return imm ? reinterpret_cast<Associate>(reinterpret_cast<void*>(::GetProcAddress(imm, "ImmAssociateContextEx")))
               : nullptr;
  }();
  // A null context with no flags detaches the IME from this window only.
  if (associate != nullptr) (void)associate(hwnd, nullptr, 0);
}

// Set in the environment of a relaunched `larp`: an inherited handle of the
// process it replaces.
const wchar_t kRelaunchedFrom[] = L"LARP_RELAUNCHED_FROM";

std::string utf8(std::wstring_view wide) {
  if (wide.empty()) return {};
  const int size = static_cast<int>(wide.size());
  const int n = ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), size, nullptr, 0, nullptr, nullptr);
  if (n <= 0) return {};
  std::string out(static_cast<usize>(n), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), size, out.data(), n, nullptr, nullptr);
  return out;
}

struct Fitted {
  i32 x, y, width, height;
};

// A console title sizes its window to its render target (3840x2160 on a
// Series X), which can exceed the host's screen. A top-level window larger
// than the work area is shrunk to fit, keeping its proportions, and centred;
// what it shows is scaled to it (the swap chain stretches).
Fitted fit(HWND parent, i32 x, i32 y, i32 width, i32 height) {
  RECT rect{};
  const BOOL known = ::SystemParametersInfoW(SPI_GETWORKAREA, 0, &rect, 0);
  const detail::Area area{static_cast<i32>(rect.left), static_cast<i32>(rect.top), static_cast<i32>(rect.right),
                          static_cast<i32>(rect.bottom)};
  const std::pair<i32, i32> fitted = detail::fit_into(area, width, height);
  if (parent != nullptr || known == 0 || (fitted.first == width && fitted.second == height)) {
    return {x, y, width, height};
  }
  LARP_LOG(Debug, "hle", "title window: fitted to the screen", log_arg("width", width), log_arg("height", height),
           log_arg("to_width", fitted.first), log_arg("to_height", fitted.second));
  const i32 w = fitted.first;
  const i32 h = fitted.second;
  const i32 left = area.left + (area.right - area.left - w) / 2;
  const i32 top = area.top + (area.bottom - area.top - h) / 2;
  return {left, top, w, h};
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
  // A user close (close button, Alt+F4, window or taskbar menu); a console
  // title never sees one, nor a WM_CLOSE from it.
  if (message == WM_SYSCOMMAND && (wparam & 0xFFF0) == static_cast<WPARAM>(SC_CLOSE)) {
    end_title("window closed", {});
    return 0;
  }
  // Alt or F10 puts a window into menu mode: the system runs a modal menu
  // loop on the thread that owns the window, which is the title's. The title
  // then stops (no frames, no input) until a key ends the loop, and nothing
  // shows it, since the window has no menu bar; the title aborts itself
  // about half a minute later. A console has no window menu. The mouse still
  // opens it from the title bar.
  if (message == WM_SYSCOMMAND && (wparam & 0xFFF0) == static_cast<WPARAM>(SC_KEYMENU)) return 0;
  // Alt+Enter is the layer's (a console title has no such key): the window
  // the picture is shown in becomes a borderless one over its monitor, or
  // goes back.
  if (message == WM_SETTINGCHANGE) theme_apply_for_setting(hwnd, lparam);
  if (message == WM_SETFOCUS) detach_ime(hwnd);
  if (alt_enter(hwnd, message, wparam, lparam)) return 0;
  // Mouse and keyboard (the input modules' handler): buttons, the wheel, the
  // cursor. A handled message answers 0, as the Rust's.
  if (window_input(hwnd, message, wparam, lparam)) return 0;
  LONG_PTR title = 0;
  {
    TitleProcs& procs = title_procs();
    const std::lock_guard guard(procs.mu);
    if (const auto it = procs.by_window.find(reinterpret_cast<uptr>(hwnd)); it != procs.by_window.end()) {
      title = it->second;
      if (message == WM_NCDESTROY) procs.by_window.erase(it);
    }
  }
  // The procedure, or the system's ANSI/Unicode call token, `hook` kept;
  // the default procedure without one, not a call of nothing.
  if (title == 0) return ::DefWindowProcW(hwnd, message, wparam, lparam);
  return ::CallWindowProcW(reinterpret_cast<WNDPROC>(title), hwnd, message, wparam, lparam);
}

// Puts our procedure in front of the title's. The title's procedure is kept
// before ours can run, so every forwarded message reaches it.
void hook(HWND hwnd) {
  if (hwnd == nullptr) return;
  const LONG_PTR ours = reinterpret_cast<LONG_PTR>(&window_proc);
  const LONG_PTR previous = ::GetWindowLongPtrW(hwnd, GWLP_WNDPROC);
  if (previous == 0 || previous == ours) return;
  TitleProcs& procs = title_procs();
  const uptr key = reinterpret_cast<uptr>(hwnd);
  {
    const std::lock_guard guard(procs.mu);
    procs.by_window[key] = previous;
  }
  ::SetLastError(0);
  const LONG_PTR replaced = ::SetWindowLongPtrW(hwnd, GWLP_WNDPROC, ours);
  if (replaced == 0 && ::GetLastError() != 0) {
    const DWORD error = ::GetLastError();
    {
      const std::lock_guard guard(procs.mu);
      procs.by_window.erase(key);
    }
    LARP_LOG(Warn, "hle", "title window: failed to install window procedure; leaving original intact",
             log_arg("hwnd", key), log_arg("error", static_cast<u32>(error)));
    return;
  }
  if (replaced != 0 && replaced != previous && replaced != ours) {
    const std::lock_guard guard(procs.mu);
    procs.by_window[key] = replaced;
  }
  theme_apply(hwnd);
  detach_ime(hwnd);
}

std::wstring current_exe() {
  std::wstring out(MAX_PATH, L'\0');
  for (;;) {
    const DWORD n = ::GetModuleFileNameW(nullptr, out.data(), static_cast<DWORD>(out.size()));
    if (n == 0) return {};
    if (n < out.size()) {
      out.resize(n);
      return out;
    }
    out.resize(out.size() * 2);
  }
}

// One argument, quoted as the C runtime's command-line parser reads it.
void append_arg(std::wstring& command, std::wstring_view arg) {
  if (!command.empty()) command += L' ';
  const bool quote = arg.empty() || arg.find_first_of(L" \t") != std::wstring_view::npos;
  if (quote) command += L'"';
  usize backslashes = 0;
  for (const wchar_t c : arg) {
    if (c == L'\\') {
      ++backslashes;
    } else {
      if (c == L'"') command.append(backslashes + 1, L'\\');
      backslashes = 0;
    }
    command += c;
  }
  if (quote) {
    command.append(backslashes, L'\\');
    command += L'"';
  }
}

bool same_name(std::wstring_view a, std::wstring_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (usize i = 0; i < a.size(); ++i) {
    const wchar_t x = a[i] >= L'a' && a[i] <= L'z' ? static_cast<wchar_t>(a[i] - 32) : a[i];
    const wchar_t y = b[i] >= L'a' && b[i] <= L'z' ? static_cast<wchar_t>(b[i] - 32) : b[i];
    if (x != y) return false;
  }
  return true;
}

// Our environment with `name` set to `value`, as a block for the child (ours
// stays as it is).
std::vector<wchar_t> environment_with(std::wstring_view name, std::wstring_view value) {
  std::vector<wchar_t> block;
  if (wchar_t* strings = ::GetEnvironmentStringsW()) {
    for (const wchar_t* s = strings; *s != 0;) {
      const std::wstring_view entry(s);
      // A name may start with `=` (the per-drive current directories).
      const usize eq = entry.find(L'=', 1);
      const bool same = eq != std::wstring_view::npos && same_name(entry.substr(0, eq), name);
      if (!same) block.insert(block.end(), s, s + entry.size() + 1);
      s += entry.size() + 1;
    }
    ::FreeEnvironmentStringsW(strings);
  }
  block.insert(block.end(), name.begin(), name.end());
  block.push_back(L'=');
  block.insert(block.end(), value.begin(), value.end());
  block.push_back(0);
  block.push_back(0);
  return block;
}

// A decimal `usize` as the Rust parses one: an optional `+`, digits, no
// overflow.
std::optional<usize> parse_usize(std::wstring_view text) noexcept {
  if (!text.empty() && text.front() == L'+') text.remove_prefix(1);
  if (text.empty()) return std::nullopt;
  usize value = 0;
  for (const wchar_t c : text) {
    if (c < L'0' || c > L'9') return std::nullopt;
    const usize digit = static_cast<usize>(c - L'0');
    if (value > (~usize{0} - digit) / 10) return std::nullopt;
    value = value * 10 + digit;
  }
  return value;
}

}  // namespace

// Compiled host pipelines kept for the next run, then the process ends, as
// the console ends a suspended title.
void internal::end_process() {
  gameinput::shutdown();
  save_pipeline_cache();
  ::TerminateProcess(::GetCurrentProcess(), 0);
}

void* CreateWindowExW(u32 ex_style, const wchar_t* cls, const wchar_t* name, u32 style, i32 x, i32 y, i32 width,
                      i32 height, void* parent, void* menu, void* instance, const void* param) {
  const Fitted f = fit(static_cast<HWND>(parent), x, y, width, height);
  // The title's own arguments, forwarded (the size fitted).
  const HWND hwnd =
      ::CreateWindowExW(ex_style, cls, name, style, f.x, f.y, f.width, f.height, static_cast<HWND>(parent),
                        static_cast<HMENU>(menu), static_cast<HINSTANCE>(instance), const_cast<void*>(param));
  hook(hwnd);
  return hwnd;
}

void* CreateWindowExA(u32 ex_style, const char* cls, const char* name, u32 style, i32 x, i32 y, i32 width,
                      i32 height, void* parent, void* menu, void* instance, const void* param) {
  const Fitted f = fit(static_cast<HWND>(parent), x, y, width, height);
  const HWND hwnd =
      ::CreateWindowExA(ex_style, cls, name, style, f.x, f.y, f.width, f.height, static_cast<HWND>(parent),
                        static_cast<HMENU>(menu), static_cast<HINSTANCE>(instance), const_cast<void*>(param));
  hook(hwnd);
  return hwnd;
}

namespace detail {

bool keeps_title_proc(void* hwnd) {
  TitleProcs& procs = title_procs();
  const std::lock_guard guard(procs.mu);
  return procs.by_window.contains(reinterpret_cast<uptr>(hwnd));
}

void hook_window(void* hwnd) { hook(static_cast<HWND>(hwnd)); }

}  // namespace detail

void relaunch(std::vector<std::wstring> args) {
  HANDLE me = nullptr;
  // An inheritable duplicate of our own process handle.
  const bool duplicated = ::DuplicateHandle(::GetCurrentProcess(), ::GetCurrentProcess(), ::GetCurrentProcess(), &me,
                                            0, TRUE, DUPLICATE_SAME_ACCESS) != 0;
  const std::wstring exe = current_exe();
  std::wstring command;
  append_arg(command, exe);
  std::wstring shown;
  for (const std::wstring& arg : args) {
    append_arg(command, arg);
    append_arg(shown, arg);
  }
  std::vector<wchar_t> environment;
  if (duplicated) environment = environment_with(kRelaunchedFrom, std::to_wstring(reinterpret_cast<usize>(me)));
  STARTUPINFOW startup{};
  startup.cb = sizeof startup;
  PROCESS_INFORMATION child{};
  DWORD error = 0;
  bool spawned = false;
  if (exe.empty()) {
    error = ::GetLastError();
  } else {
    spawned = ::CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_UNICODE_ENVIRONMENT,
                               duplicated ? environment.data() : nullptr, nullptr, &startup, &child) != 0;
    if (!spawned) error = ::GetLastError();
  }
  const std::string text = utf8(shown);
  if (spawned) {
    LARP_LOG(Info, "hle", "relaunch: started", log_arg("pid", static_cast<u32>(child.dwProcessId)),
             log_arg("args", text));
    ::CloseHandle(child.hThread);
    ::CloseHandle(child.hProcess);
  } else {
    LARP_LOG(Warn, "hle", "relaunch: failed, the title just ends", log_arg("e", static_cast<u32>(error)),
             log_arg("args", text));
  }
}

void wait_for_previous() {
  wchar_t text[64];
  const DWORD n = ::GetEnvironmentVariableW(kRelaunchedFrom, text, static_cast<DWORD>(std::size(text)));
  if (n == 0 || n >= std::size(text)) return;
  const std::optional<usize> value = parse_usize(std::wstring_view(text, n));
  if (!value) return;
  // Our own variable, removed before any other thread reads it.
  ::SetEnvironmentVariableW(kRelaunchedFrom, nullptr);
  // The inherited process handle the previous process gave us.
  const HANDLE handle = reinterpret_cast<HANDLE>(*value);
  ::WaitForSingleObject(handle, 30'000);
  ::CloseHandle(handle);
}

HleModule module() {
  static constexpr std::string_view kDlls[] = {
      "api-ms-win-core-psm-appnotify-*",
      "ext-ms-win-rtcore-ntuser-window-*",
  };
  HleModule out;
  out.name = "lifecycle";
  out.dlls = kDlls;
  out.exports = {
      LARP_HLE_EXPORT(RegisterAppStateChangeNotification),
      LARP_HLE_EXPORT(UnregisterAppStateChangeNotification),
      LARP_HLE_EXPORT(RegisterAppConstrainedChangeNotification),
      LARP_HLE_EXPORT(UnregisterAppConstrainedChangeNotification),
      LARP_HLE_EXPORT(CreateWindowExW),
      LARP_HLE_EXPORT(CreateWindowExA),
  };
  return out;
}

}  // namespace larp::hle::lifecycle
