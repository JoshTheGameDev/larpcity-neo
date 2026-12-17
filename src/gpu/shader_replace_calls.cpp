#include "shader_replace_calls.h"

#include "larp/core/log.h"
#include "larp/gpu/host.h"
#include "larp/shader/emit/emit.h"

namespace larp::gpu::shader_replace {

// Whether `s` is valid UTF-8 (as Rust's str).
bool detail::valid_utf8(std::string_view s) noexcept {
  usize i = 0;
  while (i < s.size()) {
    const auto c = static_cast<u8>(s[i]);
    usize n = 0;
    u32 cp = 0;
    if (c < 0x80) {
      ++i;
      continue;
    }
    if (c >= 0xC2 && c <= 0xDF) {
      n = 1;
      cp = c & 0x1Fu;
    } else if (c >= 0xE0 && c <= 0xEF) {
      n = 2;
      cp = c & 0x0Fu;
    } else if (c >= 0xF0 && c <= 0xF4) {
      n = 3;
      cp = c & 0x07u;
    } else {
      return false;
    }
    if (i + n >= s.size()) return false;
    for (usize k = 1; k <= n; ++k) {
      const auto d = static_cast<u8>(s[i + k]);
      if ((d & 0xC0) != 0x80) return false;
      cp = (cp << 6) | (d & 0x3Fu);
    }
    if ((n == 2 && cp < 0x800) || (n == 3 && (cp < 0x10000 || cp > 0x10FFFF)) || (cp >= 0xD800 && cp <= 0xDFFF)) {
      return false;
    }
    i += n + 1;
  }
  return true;
}

namespace {

void log_line(bool warn, std::string_view text) {
  log_text(warn ? Level::Warn : Level::Info, "larp_gpu::shader_replace", text);
}

void log_debug_line(std::string_view text) { log_text(Level::Debug, "larp_gpu::shader_replace", text); }

std::pair<std::optional<u32>, bool> nvidia_shadow_info() {
  host::Host* h = host::host_if_initialized();
  if (h == nullptr) return {std::nullopt, false};
  const std::optional<u32> version = h->nvidia_driver_version();
  const bool blackwell = h->is_nvidia_blackwell();
  return {version, blackwell};
}

}  // namespace

ReplaceCalls real_replace_calls() noexcept {
  ReplaceCalls c = detail::platform_calls();
  c.log = &log_line;
  c.log_debug = &log_debug_line;
  c.nvidia_shadow_info = &nvidia_shadow_info;
  c.committed_guard = &shader::emit::committed_guard;
  return c;
}

}  // namespace larp::gpu::shader_replace
