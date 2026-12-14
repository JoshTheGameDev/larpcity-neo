// What store.cpp (neutral) takes from the platform: its two files, read and
// written at a position, a title file's size and time, and the writer's
// thread; not part of the module's interface. store_win.cpp does it with
// CreateFileW, ReadFile/WriteFile at an OVERLAPPED offset,
// SetFileInformationByHandle, GetFileInformationByHandle and CreateThread.
// The store appends to its files and cuts them, so there is no whole-file
// write or removal here.
#pragma once

#include <optional>
#include <span>

#include "larp/core/base.h"
#include "larp/core/platform.h"

namespace larp::hle::dstorage::store::io {

// A file is the platform's handle, null for none.

// One of the store's files for reading and writing, created if it is not
// there; others may read it but not write (a second process does not write
// the same store).
[[nodiscard]] void* open_store(const Path& path);
// An existing store file for reading, beside its writer.
[[nodiscard]] void* open_reader(const Path& path);
void close(void* file);

// All of `out` from `at`; false if the file ends before it or a read fails.
[[nodiscard]] bool read_at(void* file, u64 at, std::span<u8> out);
// All of `bytes` at `at`, growing the file.
[[nodiscard]] bool write_at(void* file, u64 at, std::span<const u8> bytes);
[[nodiscard]] std::optional<u64> size(void* file);
// Cuts (or extends) the file to `len` bytes.
[[nodiscard]] bool set_size(void* file, u64 len);

// A title file's size and last write time (the platform's own unit: it only
// tells versions of a file apart, and is part of the store's keys).
struct Info {
  u64 size = 0;
  u64 time = 0;
};
// `file` is the handle the title's file was opened with (dstorage_io.h).
[[nodiscard]] std::optional<Info> file_info(void* file);

// The bytes free on the volume that holds `dir`; none when the host does not say.
[[nodiscard]] std::optional<u64> free_bytes(const Path& dir);
// The calling thread's last host error, as a Win32 code (the log's).
[[nodiscard]] u32 last_error();
// Starts the store's thread running `run(arg)`, never joined; false if it
// could not start (`run` is then not called).
[[nodiscard]] bool start_writer(void (*run)(void*), void* arg);

}  // namespace larp::hle::dstorage::store::io
