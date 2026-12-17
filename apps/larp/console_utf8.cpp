#include "console_utf8.h"

#include <cstdlib>

#include <windows.h>

namespace larp::app::console {

namespace {

// The console's output code page before show_utf8, 0 when it was not changed.
UINT g_was = 0;

void put_back() {
  if (g_was != 0) SetConsoleOutputCP(g_was);
}

// Ctrl+C and the like end the process without `exit`'s functions: put the code page back first, and leave the
// rest to the handlers before this one (start.cpp's notice) and the system's, which ends the process.
BOOL WINAPI on_console_end(DWORD) {
  put_back();
  return FALSE;
}

bool is_console(DWORD which) {
  const HANDLE handle = GetStdHandle(which);
  DWORD mode = 0;
  return handle != nullptr && handle != INVALID_HANDLE_VALUE && GetConsoleMode(handle, &mode) != 0;
}

}  // namespace

void show_utf8() {
  if (!is_console(STD_OUTPUT_HANDLE) && !is_console(STD_ERROR_HANDLE)) return;
  const UINT was = GetConsoleOutputCP();
  if (was == 0 || was == CP_UTF8 || SetConsoleOutputCP(CP_UTF8) == 0) return;
  g_was = was;
  std::atexit(&put_back);
  SetConsoleCtrlHandler(&on_console_end, TRUE);
}

}  // namespace larp::app::console
