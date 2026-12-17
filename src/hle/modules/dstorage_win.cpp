// The Windows side of DirectStorage (dstorage_io.h): files, positioned
// reads, events and the workers' threads. The module itself is dstorage.cpp.
#include <windows.h>

#include <algorithm>
#include <string>
#include <string_view>

#include <winioctl.h>

#include "larp/hle/modules/files.h"
#include "larp/hle/modules/placement.h"

#include "dstorage_io.h"

namespace larp::hle::dstorage::io {
namespace {

// Files are null for none here, INVALID_HANDLE_VALUE (or null) to Win32.
void* handle_or_null(HANDLE h) { return h == INVALID_HANDLE_VALUE ? nullptr : h; }

struct Start {
  void (*run)(void*);
  void* arg;
};

DWORD WINAPI thread_main(void* p) {
  const Start start = *static_cast<Start*>(p);
  delete static_cast<Start*>(p);
  placement::background_thread();
  start.run(start.arg);
  return 0;
}

}  // namespace

Opened open(const wchar_t* wide_path) {
  // Goes through `files`, so paths on our virtual drives work too.
  void* handle = files::CreateFileW(wide_path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  const DWORD error = handle == INVALID_HANDLE_VALUE ? GetLastError() : 0;
  const std::wstring_view wide(wide_path);
  std::string name;
  name.reserve(wide.size());
  if (!wide.empty()) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr,
                                      nullptr);
    name.resize(static_cast<usize>(n));
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), name.data(), n, nullptr, nullptr);
  }
  return Opened{handle_or_null(handle), std::move(name), static_cast<u32>(error)};
}

void* open_host(const Path& path, Share share) {
  const DWORD mode = share == Share::None   ? 0
                     : share == Share::Read ? FILE_SHARE_READ
                                            : FILE_SHARE_READ | FILE_SHARE_WRITE;
  return handle_or_null(CreateFileW(path.c_str(), GENERIC_READ, mode, nullptr, OPEN_EXISTING, 0, nullptr));
}

std::expected<void*, u32> reopen(void* file) {
  const HANDLE h = ReOpenFile(file, GENERIC_READ, FILE_SHARE_READ, 0);
  if (h == nullptr || h == INVALID_HANDLE_VALUE) return std::unexpected(static_cast<u32>(GetLastError()));
  return h;
}

void close(void* file) { CloseHandle(file); }

std::expected<usize, u32> read_at(void* file, u64 offset, std::span<u8> out) {
  OVERLAPPED o{};
  o.Offset = static_cast<DWORD>(offset);
  o.OffsetHigh = static_cast<DWORD>(offset >> 32);
  DWORD n = 0;
  const DWORD want = static_cast<DWORD>(std::min<usize>(out.size(), 1u << 30));
  if (!ReadFile(file, out.data(), want, &n, &o)) return std::unexpected(static_cast<u32>(GetLastError()));
  return n;
}

std::expected<u64, u32> size(void* file) {
  LARGE_INTEGER n{};
  if (!GetFileSizeEx(file, &n)) return std::unexpected(static_cast<u32>(GetLastError()));
  return static_cast<u64>(n.QuadPart);
}

std::optional<bool> seek_penalty(void* file) {
  // `\\?\Volume{...}\the\path`: the volume is the part before the 4th `\`.
  std::wstring path(512, L'\0');
  for (;;) {
    const DWORD n = GetFinalPathNameByHandleW(file, path.data(), static_cast<DWORD>(path.size()), VOLUME_NAME_GUID);
    if (n == 0) return std::nullopt;
    if (n >= path.size()) {
      path.resize(usize{n} + 1);
      continue;
    }
    path.resize(n);
    break;
  }
  usize end = std::wstring::npos;
  for (usize i = 0, seen = 0; i < path.size(); ++i) {
    if (path[i] == L'\\' && ++seen == 4) {
      end = i;
      break;
    }
  }
  if (end == std::wstring::npos) return std::nullopt;
  path.resize(end);
  // No access is asked for, only the query.
  const HANDLE volume =
      CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
  if (volume == INVALID_HANDLE_VALUE) return std::nullopt;
  STORAGE_PROPERTY_QUERY query{};
  query.PropertyId = StorageDeviceSeekPenaltyProperty;
  query.QueryType = PropertyStandardQuery;
  DEVICE_SEEK_PENALTY_DESCRIPTOR answer{};
  DWORD size = 0;
  const BOOL ok = DeviceIoControl(volume, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof query, &answer, sizeof answer,
                                  &size, nullptr);
  CloseHandle(volume);
  if (ok == 0 || size < sizeof answer) return std::nullopt;
  return answer.IncursSeekPenalty != FALSE;
}

bool signal(void* event) { return event != nullptr && SetEvent(event) != 0; }

usize parallelism() { return GetActiveProcessorCount(ALL_PROCESSOR_GROUPS); }

std::optional<u64> ram_gib() {
  MEMORYSTATUSEX mem{};
  mem.dwLength = sizeof mem;
  return GlobalMemoryStatusEx(&mem) != 0 ? std::optional<u64>(mem.ullTotalPhys >> 30) : std::nullopt;
}

bool start_worker(void (*run)(void*), void* arg, usize index) {
  auto* start = new Start{run, arg};
  const HANDLE t = CreateThread(nullptr, 0, thread_main, start, 0, nullptr);
  if (t == nullptr) {
    delete start;
    return false;
  }
  const std::wstring name = L"dstorage " + std::to_wstring(index);
  SetThreadDescription(t, name.c_str());
  CloseHandle(t);
  return true;
}

void lower_worker_priority() { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); }

}  // namespace larp::hle::dstorage::io
