// larp-hle modules/storage: `disk_free` reports what the host disk under a
// folder has free; a drive that cannot be queried reports the `~u64{0}`
// sentinel. Windows-only (`GetDiskFreeSpaceExW`).
#include <filesystem>

#include "check.h"
#include "larp/hle/modules/storage.h"

using namespace larp;

namespace {

TEST(storage_disk_free_reports_host_free_space) {
  const std::filesystem::path dir = check::temp_dir();
  CHECK(hle::storage::disk_free(dir) != ~u64{0});
}

TEST(storage_disk_free_unknown_for_missing_folder) {
  const std::filesystem::path missing = check::temp_dir() / "does-not-exist";
  CHECK(!std::filesystem::exists(missing));
  CHECK(hle::storage::disk_free(missing) == ~u64{0});
}

}  // namespace
