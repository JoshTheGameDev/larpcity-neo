// launcher_stub: stands in for larp.exe in the launcher's tests. It writes what it was started with to
// stub-record.txt in the folder above its own (the package's folder, when it is copied to bin\larp.exe):
//
//   cwd=<working folder>
//   arg=<argument>            one line for each, in order
//   env=<NAME>=<value>        every variable whose name starts with LARP_, sorted by name
//
// in UTF-8, says a line on stdout and one on stderr (for the log), and ends with the number in
// stub-exit.txt beside itself (0 without the file). With stub-crash.txt beside it, it first writes a crash
// file as larp.exe names them into logs\ of the working folder. tests/launcher/fixtures/launch-*.ps1 write
// the same record from the package script's own lines.
#include <fcntl.h>
#include <io.h>
#include <windows.h>

#include <algorithm>
#include <cwchar>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

std::string utf8(const std::wstring& text) {
  if (text.empty()) return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
  std::string out(static_cast<size_t>(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n, nullptr, nullptr);
  return out;
}

bool write_all(const std::wstring& file, const std::string& bytes) {
  const HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  DWORD put = 0;
  const BOOL ok = WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &put, nullptr);
  CloseHandle(h);
  return ok != 0 && put == bytes.size();
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  wchar_t exe[32768];
  const DWORD n = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
  std::wstring folder(exe, n);
  folder.erase(folder.find_last_of(L'\\'));
  const std::wstring above = folder.substr(0, folder.find_last_of(L'\\'));

  wchar_t cwd[32768];
  const DWORD c = GetCurrentDirectoryW(static_cast<DWORD>(std::size(cwd)), cwd);
  std::string record = "cwd=" + utf8(std::wstring(cwd, c)) + "\n";
  for (int i = 1; i < argc; ++i) record += "arg=" + utf8(argv[i]) + "\n";
  std::vector<std::string> vars;
  if (wchar_t* const block = GetEnvironmentStringsW()) {
    for (const wchar_t* at = block; *at != L'\0'; at += wcslen(at) + 1) {
      if (_wcsnicmp(at, L"LARP_", 5) == 0) vars.push_back(utf8(at));
    }
    FreeEnvironmentStringsW(block);
  }
  std::sort(vars.begin(), vars.end(), [](const std::string& a, const std::string& b) {
    return a.substr(0, a.find('=')) < b.substr(0, b.find('='));
  });
  for (const std::string& var : vars) record += "env=" + var + "\n";
  if (!write_all(above + L"\\stub-record.txt", record)) return 99;

  // Lines end in \n alone, as larp.exe writes them (its stdout and stderr are in binary mode).
  _setmode(_fileno(stdout), _O_BINARY);
  _setmode(_fileno(stderr), _O_BINARY);
  std::fputs("stub: a line on stdout\n", stdout);
  std::fflush(stdout);
  std::fputs("stub: a line on stderr\n", stderr);
  std::fflush(stderr);

  if (GetFileAttributesW((folder + L"\\stub-crash.txt").c_str()) != INVALID_FILE_ATTRIBUTES) {
    CreateDirectoryW(L"logs", nullptr);
    write_all(L"logs\\crash-20990101-000000.txt", "larp crashed: a made-up crash of the stub\r\nmore lines\r\n");
  }
  int code = 0;
  if (FILE* const f = _wfopen((folder + L"\\stub-exit.txt").c_str(), L"r")) {
    if (std::fscanf(f, "%d", &code) != 1) code = 0;
    std::fclose(f);
  }
  return code;
}
