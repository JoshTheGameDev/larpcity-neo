// The decoded-result store's files and thread on Windows (store_io.h): the
// neutral half is store.cpp.
#include <windows.h>

#include <algorithm>
#include <memory>

#include "store_io.h"

namespace larp::hle::dstorage::store::io {
namespace {

void* handle_or_null(HANDLE h) { return h == INVALID_HANDLE_VALUE ? nullptr : h; }

struct Start {
  void (*run)(void*);
  void* arg;
};

DWORD WINAPI thread_main(void* p) {
  const std::unique_ptr<Start> start(static_cast<Start*>(p));
  SetThreadDescription(GetCurrentThread(), L"dstorage store");
  start->run(start->arg);
  return 0;
}

}  // namespace

void* open_store(const Path& path) {
  return handle_or_null(CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, nullptr));
}

void* open_reader(const Path& path) {
  return handle_or_null(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
}

void close(void* file) { CloseHandle(static_cast<HANDLE>(file)); }

bool read_at(void* file, u64 at, std::span<u8> out) {
  u8* bytes = out.data();
  usize len = out.size();
  while (len > 0) {
    OVERLAPPED o{};
    o.Offset = static_cast<DWORD>(at);
    o.OffsetHigh = static_cast<DWORD>(at >> 32);
    DWORD n = 0;
    const DWORD want = static_cast<DWORD>(std::min<usize>(len, 1u << 30));
    if (!ReadFile(static_cast<HANDLE>(file), bytes, want, &n, &o) || n == 0) return false;
    bytes += n;
    len -= n;
    at += n;
  }
  return true;
}

bool write_at(void* file, u64 at, std::span<const u8> in) {
  const u8* bytes = in.data();
  usize len = in.size();
  while (len > 0) {
    OVERLAPPED o{};
    o.Offset = static_cast<DWORD>(at);
    o.OffsetHigh = static_cast<DWORD>(at >> 32);
    DWORD n = 0;
    const DWORD want = static_cast<DWORD>(std::min<usize>(len, 1u << 30));
    if (!WriteFile(static_cast<HANDLE>(file), bytes, want, &n, &o) || n == 0) return false;
    bytes += n;
    len -= n;
    at += n;
  }
  return true;
}

std::optional<u64> size(void* file) {
  LARGE_INTEGER n;
  if (!GetFileSizeEx(static_cast<HANDLE>(file), &n)) return std::nullopt;
  return static_cast<u64>(n.QuadPart);
}

bool set_size(void* file, u64 len) {
  FILE_END_OF_FILE_INFO e{};
  e.EndOfFile.QuadPart = static_cast<LONGLONG>(len);
  return SetFileInformationByHandle(static_cast<HANDLE>(file), FileEndOfFileInfo, &e, sizeof e) != 0;
}

std::optional<Info> file_info(void* file) {
  BY_HANDLE_FILE_INFORMATION info;
  if (!GetFileInformationByHandle(static_cast<HANDLE>(file), &info)) return std::nullopt;
  return Info{u64{info.nFileSizeHigh} << 32 | info.nFileSizeLow,
              u64{info.ftLastWriteTime.dwHighDateTime} << 32 | info.ftLastWriteTime.dwLowDateTime};
}

std::optional<u64> free_bytes(const Path& dir) {
  ULARGE_INTEGER free{};
  if (!::GetDiskFreeSpaceExW(dir.c_str(), &free, nullptr, nullptr)) return std::nullopt;
  return free.QuadPart;
}

u32 last_error() { return static_cast<u32>(GetLastError()); }

bool start_writer(void (*run)(void*), void* arg) {
  auto start = std::make_unique<Start>(Start{run, arg});
  const HANDLE t = CreateThread(nullptr, 0, thread_main, start.get(), 0, nullptr);
  if (t == nullptr) return false;
  (void)start.release();  // the thread's now
  CloseHandle(t);
  return true;
}

}  // namespace larp::hle::dstorage::store::io
