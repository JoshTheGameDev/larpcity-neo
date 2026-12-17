// larp.exe's text in a console (apps/larp/console_utf8.h), checked where a console shows it: in a pseudoconsole
// of this test's own (no window), larp.exe is asked to inspect a file whose path has letters outside any OEM
// code page's reach in one, and the console's screen must show the error line with the path as written. The
// console starts at code page 437, not UTF-8, so a code page larp.exe did not put back shows whatever the machine's
// default is; it must be 437 again after larp.exe ended.
//
//   larp_console_check <larp.exe>
//
// The check runs in a second process of this program inside the pseudoconsole (`--inside`), which starts larp.exe
// on that console and reads the screen back; this one makes the pseudoconsole, drains what it renders, and gives
// back the inside process' exit code and what it found wrong (through a file: its own stderr is the console).
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>

namespace {

// A missing file, so larp.exe says it cannot read it: e acute, Cyrillic and the euro sign.
constexpr std::wstring_view kPath = L"C:\\larp-console-test\\Caf\u00E9 \u0418\u0433\u0440\u044B \u20AC\\missing.exe";

// The console's output code page before larp.exe starts: OEM United States, which every Windows has, and not UTF-8.
constexpr UINT kStartPage = 437;

std::wstring quoted(std::wstring_view text) { return L"\"" + std::wstring(text) + L"\""; }

std::string utf8(std::wstring_view text) {
  if (text.empty()) return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
  std::string out(static_cast<size_t>(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n, nullptr, nullptr);
  return out;
}

int inside(const wchar_t* larp, const wchar_t* report_path) {
  SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
  const HANDLE out = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                                 OPEN_EXISTING, 0, nullptr);
  const HANDLE in = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                                OPEN_EXISTING, 0, nullptr);
  if (out == INVALID_HANDLE_VALUE || in == INVALID_HANDLE_VALUE) return 10;
  if (SetConsoleOutputCP(kStartPage) == 0 || GetConsoleOutputCP() != kStartPage) return 14;
  const UINT before = kStartPage;
  std::wstring command = quoted(larp) + L" inspect " + quoted(kPath);
  STARTUPINFOW start{};
  start.cb = sizeof start;
  start.dwFlags = STARTF_USESTDHANDLES;
  start.hStdInput = in;
  start.hStdOutput = out;
  start.hStdError = out;
  PROCESS_INFORMATION child{};
  if (CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &start, &child) == 0)
    return 11;
  if (WaitForSingleObject(child.hProcess, 60'000) != WAIT_OBJECT_0) {
    TerminateProcess(child.hProcess, 1);
    return 12;
  }
  CloseHandle(child.hThread);
  CloseHandle(child.hProcess);
  const UINT after = GetConsoleOutputCP();

  CONSOLE_SCREEN_BUFFER_INFO info{};
  if (GetConsoleScreenBufferInfo(out, &info) == 0) return 13;
  std::wstring screen;
  for (SHORT y = 0; y <= info.dwCursorPosition.Y; ++y) {
    std::wstring row(static_cast<size_t>(info.dwSize.X), L' ');
    DWORD got = 0;
    ReadConsoleOutputCharacterW(out, row.data(), static_cast<DWORD>(row.size()), COORD{0, y}, &got);
    row.resize(got);
    while (!row.empty() && row.back() == L' ') row.pop_back();
    screen += row + L"\n";
  }
  const std::wstring want = L"Error: reading " + std::wstring(kPath) + L"\n";
  std::wstring report;
  if (screen.find(want) == std::wstring::npos)
    report += L"the console does not show the path as written; its screen:\n" + screen;
  if (after != before)
    report += L"the console's output code page was " + std::to_wstring(before) + L" before larp.exe and is " +
              std::to_wstring(after) + L" after it\n";
  const int code = report.empty() ? 0 : 1;
  if (FILE* file = _wfopen(report_path, L"wb")) {
    const std::string bytes = utf8(report);
    std::fwrite(bytes.data(), 1, bytes.size(), file);
    std::fclose(file);
  }
  return code;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc == 4 && std::wstring_view(argv[1]) == L"--inside") return inside(argv[2], argv[3]);
  if (argc != 2) {
    std::fwprintf(stderr, L"usage: larp_console_check <larp.exe>\n");
    return 2;
  }
  wchar_t self[MAX_PATH];
  const DWORD n = GetModuleFileNameW(nullptr, self, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return 3;
  wchar_t temp[MAX_PATH];
  const DWORD t = GetTempPathW(MAX_PATH, temp);
  if (t == 0 || t >= MAX_PATH) return 3;
  const std::wstring report_path =
      std::wstring(temp, t) + L"larp_console_check_" + std::to_wstring(GetCurrentProcessId()) + L".txt";
  std::wstring command =
      quoted(std::wstring_view(self, n)) + L" --inside " + quoted(argv[1]) + L" " + quoted(report_path);

  HANDLE in_read = nullptr, in_write = nullptr, out_read = nullptr, out_write = nullptr;
  if (CreatePipe(&in_read, &in_write, nullptr, 0) == 0 || CreatePipe(&out_read, &out_write, nullptr, 0) == 0) return 4;
  HPCON console = nullptr;
  if (FAILED(CreatePseudoConsole(COORD{200, 50}, in_read, out_write, 0, &console))) return 5;
  // What the pseudoconsole renders is not looked at, but must be read for it to go on.
  std::thread drain([out_read] {
    char bytes[4096];
    DWORD got = 0;
    while (ReadFile(out_read, bytes, sizeof bytes, &got, nullptr) != 0 && got != 0) {
    }
  });
  SIZE_T size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
  std::vector<char> list(size);
  const auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(list.data());
  InitializeProcThreadAttributeList(attributes, 1, 0, &size);
  UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, console, sizeof console, nullptr,
                            nullptr);
  STARTUPINFOEXW start{};
  start.StartupInfo.cb = sizeof start;
  start.StartupInfo.dwFlags = STARTF_USESTDHANDLES;  // none of ours: the pseudoconsole's own
  start.lpAttributeList = attributes;
  PROCESS_INFORMATION child{};
  int code = 6;
  if (CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                     &start.StartupInfo, &child) != 0) {
    DWORD exit = 7;
    if (WaitForSingleObject(child.hProcess, 90'000) == WAIT_OBJECT_0) GetExitCodeProcess(child.hProcess, &exit);
    code = static_cast<int>(exit);
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
  }
  DeleteProcThreadAttributeList(attributes);
  ClosePseudoConsole(console);
  CloseHandle(out_write);
  drain.join();
  CloseHandle(out_read);
  CloseHandle(in_read);
  CloseHandle(in_write);
  if (FILE* file = _wfopen(report_path.c_str(), L"rb")) {
    char bytes[4096];
    size_t got = 0;
    while ((got = std::fread(bytes, 1, sizeof bytes, file)) != 0) std::fwrite(bytes, 1, got, stderr);
    std::fclose(file);
    DeleteFileW(report_path.c_str());
  }
  if (code > 1) std::fprintf(stderr, "larp_console_check: could not run the check (%d)\n", code);
  return code;
}
