// XGame's host calls on Windows (xgame_io.h), as they were before xgame.cpp
// became platform-neutral.
#include <windows.h>

#include <shellapi.h>

#include "xgame_io.h"

namespace larp::hle::xgame::io {

std::wstring widen(std::string_view utf8) {
  if (utf8.empty()) return {};
  const int size = static_cast<int>(utf8.size());
  const int n = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), size, nullptr, 0);
  if (n <= 0) return {};
  std::wstring out(static_cast<usize>(n), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), size, out.data(), n);
  return out;
}

std::wstring path_wide(const Path& path) { return path.native(); }

// Our own arguments, without the executable.
std::vector<std::wstring> own_args() {
  std::vector<std::wstring> out;
  int count = 0;
  wchar_t** argv = ::CommandLineToArgvW(::GetCommandLineW(), &count);
  if (argv == nullptr) return out;
  for (int i = 1; i < count; ++i) out.emplace_back(argv[i]);
  ::LocalFree(argv);
  return out;
}

[[noreturn]] void sleep_forever() {
  for (;;) ::Sleep(INFINITE);
}

}  // namespace larp::hle::xgame::io
