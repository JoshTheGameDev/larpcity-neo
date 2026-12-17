// The loader's image code shared by image.cpp and image_win.cpp.
#pragma once

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "larp/core/arena.h"
#include "larp/core/log.h"
#include "larp/loader/image.h"

namespace larp::loader::detail {

struct MainState {
  std::shared_ptr<const LoadedImage> image;
  std::vector<TitleDll> dlls;
  void (*on_start)() = nullptr;
  Result<u32> result{u32{0}};
};

// The file and the arena an image's info points into.
struct Backing {
  std::vector<u8> file;
  Arena arena;
};

[[nodiscard]] LogArg hex(const char* name, u64 value) noexcept;
[[nodiscard]] std::string shown(const Path& path);
[[nodiscard]] std::string to_ascii_lowercase(std::string_view s);
[[nodiscard]] bool eq_ignore_ascii_case(std::string_view a, std::string_view b) noexcept;
[[nodiscard]] std::string symbol_text(const pe::ImportSymbol& symbol);
// Derived game data stays out of the repository.
[[nodiscard]] Result<void> ensure_outside_repo(const Path& dir) noexcept;
[[nodiscard]] Result<void> write_if_changed(const Path& path, std::span<const u8> bytes) noexcept;

// Puts the prepared image in memory as a module of the platform (image_win.cpp).
[[nodiscard]] Result<LoadedImage> load_with(const PreparedImage& prepared, const Path& dir,
                                            std::shared_ptr<const void> backing) noexcept;

}  // namespace larp::loader::detail
