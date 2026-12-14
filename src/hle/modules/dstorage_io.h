// What dstorage.cpp (neutral) takes from the platform: opening and reading
// files at a position, signalling an event and the workers' threads; not part
// of the module's interface. dstorage_win.cpp does it with
// files::CreateFileW, ReadFile at an OVERLAPPED offset, SetEvent and
// CreateThread.
#pragma once

#include <expected>
#include <optional>
#include <span>
#include <string>

#include "larp/core/base.h"
#include "larp/core/platform.h"

namespace larp::hle::dstorage::io {

// The factory slot uses native wide characters on Windows. A platform with
// 32-bit wchar_t still receives UTF-16 code units from the caller.
#if defined(_WIN32)
using PathChar = wchar_t;
#else
using PathChar = char16_t;
#endif
static_assert(sizeof(PathChar) == 2);

// A file is the platform's handle, null for none. A host error is the Win32
// error code (another platform gives the code Windows would).

struct Opened {
  void* file = nullptr;
  // The title's path as UTF-8 (the log's, and the store's key).
  std::string name;
  // Why `file` is null.
  u32 os_error = 0;
};

// Opens the title's path for reading (a path on a virtual drive too); others
// may read the file meanwhile.
[[nodiscard]] Opened open(const PathChar* path);
// What others may do with a host file opened by open_host.
enum class Share : u8 { None, Read, ReadWrite };
// A host file opened for reading (the module's tests); null if it does not
// open.
[[nodiscard]] void* open_host(const Path& path, Share share);
// The file opened again, a file object of its own.
[[nodiscard]] std::expected<void*, u32> reopen(void* file);
void close(void* file);

// One read at `offset`, of at most `out`; the bytes read (0: the end).
[[nodiscard]] std::expected<usize, u32> read_at(void* file, u64 offset, std::span<u8> out);
// Whether the drive under `file` pays for seeks (a spinning disk), where
// reads side by side could cost more seeks than they save; none if the host
// cannot tell (a network share, a RAM disk without the query).
[[nodiscard]] std::optional<bool> seek_penalty(void* file);

// Signals the title's event; false if it is none. No slot the title calls
// takes an event yet (the fence signal and the error event log as missing).
bool signal(void* event);

// The host's logical processors, and its installed memory in GiB (none if
// it cannot tell).
[[nodiscard]] usize parallelism();
[[nodiscard]] std::optional<u64> ram_gib();
// Starts worker `index`, a thread running `run(arg)` that is never joined;
// false if it could not start.
[[nodiscard]] bool start_worker(void (*run)(void*), void* arg, usize index);
// Puts the calling worker below the title's threads.
void lower_worker_priority();

}  // namespace larp::hle::dstorage::io
