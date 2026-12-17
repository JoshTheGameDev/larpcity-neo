// `larp` on Windows: wmain sets up the standard streams and the console, reads the switch file and hands the
// command line, in UTF-8, to larp_main (main.cpp).
#include <cstdio>
#include <initializer_list>
#include <optional>
#include <string>
#include <vector>

#include <fcntl.h>
#include <io.h>
#include <windows.h>

#include "console_utf8.h"
#include "larp/core/base.h"
#include "main.h"
#include "neo_switches.h"

namespace {

using namespace larp;

std::string utf8(const wchar_t* wide) {
  const int n = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
  std::string out(n > 0 ? static_cast<usize>(n) - 1 : 0, '\0');
  if (n > 1) WideCharToMultiByte(CP_UTF8, 0, wide, -1, out.data(), n, nullptr, nullptr);
  return out;
}

}  // namespace

namespace larp::app::platform {

std::optional<std::string> log_variable() {
  char value[256] = {};
  const DWORD n = GetEnvironmentVariableA("LARP_LOG", value, sizeof value);
  if (n > 0 && n < sizeof value) return std::string(value, n);
  return std::nullopt;
}

}  // namespace larp::app::platform

int wmain(int argc, wchar_t** argv) {
  // Lines end in \n alone, as the Rust's println! and eprintln! write them: the C runtime's text mode would
  // make each one \r\n in a file or pipe the output goes to (`larp inspect ... > imports.txt`, logs\play.log).
  // A stream with no handle (started detached) has no descriptor, and _setmode would stop the program on it.
  // In binary mode the C runtime writes wide output (wprintf, fwprintf, std::wcout and wcerr, _putws) to these
  // streams as raw UTF-16, not converted: write UTF-8 through the narrow calls. Nothing outside the tests writes
  // wide output to them.
  for (std::FILE* stream : {stdout, stderr}) {
    if (const int fd = _fileno(stream); fd >= 0) _setmode(fd, _O_BINARY);
  }
  // The switch file beside the program, before anything reads a LARP_ variable (neo_switches.h).
  larp::app::neo::read_switch_file();
  // A console the text goes to reads it as UTF-8, from the first line printed (console_utf8.h).
  larp::app::console::show_utf8();
  std::vector<std::string> args;
  for (int i = 1; i < argc; ++i) args.push_back(utf8(argv[i]));
  return larp_main(std::move(args));
}
