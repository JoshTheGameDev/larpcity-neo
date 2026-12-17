// Persistent local storage on Windows: disk-space queries and the virtual-drive path;
// the platform-neutral code lives in storage.cpp.
#include "larp/hle/modules/storage.h"

#include <algorithm>
#include <filesystem>
#include <system_error>

#include "larp/hle/modules/files.h"
#include "larp/hle/runtime.h"

#include <windows.h>

namespace larp::hle::storage {

namespace fs = std::filesystem;

u64 disk_free(const Path& dir) {
  ULARGE_INTEGER free_bytes{};
  if (::GetDiskFreeSpaceExW(dir.c_str(), &free_bytes, nullptr, nullptr) != 0) return free_bytes.QuadPart;
  return ~u64{0};
}

namespace detail {

u64 used_bytes(const Path& dir) {
  std::error_code ec;
  fs::directory_iterator it(dir, ec);
  if (ec) return 0;
  u64 total = 0;
  for (const fs::directory_iterator end; it != end;) {
    std::error_code entry_ec;
    const fs::file_status status = it->symlink_status(entry_ec);
    if (!entry_ec) {
      if (fs::is_directory(status)) {
        total += used_bytes(it->path());
      } else if (!fs::is_symlink(status)) {
        const std::uintmax_t size = it->file_size(entry_ec);
        if (!entry_ec) total += static_cast<u64>(size);
      }
    }
    std::error_code step;
    it.increment(step);
    if (step) break;
  }
  return total;
}

// On the console storage is a drive of its own, and titles rely on it:
// Minecraft keeps only what precedes the path's last `:\` and mounts that as
// a drive, so a host folder such as `C:\Users\..` would make it write to the
// root of `C:`.
std::optional<std::string> folder() {
  const Path storage = runtime::title().storage;
  if (storage.empty()) return std::nullopt;
  const std::optional<char> letter = files::mount(storage);
  if (!letter) return std::nullopt;
  std::string out;
  out += *letter;
  out += ":\\";
  return out;
}

SpaceInfo space() {
  const runtime::Title title = runtime::title();
  const u64 used = used_bytes(title.storage);
  const u64 free_bytes = title.storage_bytes > used ? title.storage_bytes - used : 0;
  SpaceInfo out{};
  // Writable now: the quota's rest, as far as the host disk allows.
  out.available_free = std::min(free_bytes, disk_free(title.storage));
  out.total_free = free_bytes;
  out.used = used;
  out.total = title.storage_bytes;
  return out;
}

}  // namespace detail

}  // namespace larp::hle::storage
