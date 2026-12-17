// See gpu/copy_same.h.
#include "larp/gpu/copy_same.h"

#include <atomic>
#include <charconv>
#include <cstdlib>
#include <mutex>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <vector>

#include "larp/core/hash.h"

namespace larp::gpu::copy_same {

namespace {

struct Key {
  usize dst = 0;
  u64 at = 0;
  u64 len = 0;
  bool operator==(const Key&) const = default;
};

struct KeyHash {
  usize operator()(const Key& k) const noexcept {
    const u64 h = larp::mix64(static_cast<u64>(k.dst) ^ 0x9e3779b97f4a7c15ULL) ^
                  larp::mix64(k.at + 0xbf58476d1ce4e5b9ULL) ^ larp::mix64(k.len + 0x94d049bb133111ebULL);
    return static_cast<usize>(h);
  }
};

struct Entry {
  u64 hash = 0;
  u64 last = 0;
};

struct Impl {
  std::mutex mu;
  std::unordered_map<Key, Entry, KeyHash> seen;
  std::array<std::atomic<u64>, kClasses> all_copies{};
  std::array<std::atomic<u64>, kClasses> all_bytes{};
  Counts watched;
  u64 frame = 0;
};

Impl& impl() {
  static Impl* const one = new Impl;
  return *one;
}

std::atomic<u64> g_every_override{0};

bool blank(char c) noexcept { return c == ' ' || (c >= '\t' && c <= '\r'); }

u64 read_every() noexcept {
  const char* const raw = std::getenv("LARP_COPY_SAME_EVERY");
  if (raw == nullptr) return 8;
  std::string_view v(raw);
  while (!v.empty() && blank(v.front())) v.remove_prefix(1);
  while (!v.empty() && blank(v.back())) v.remove_suffix(1);
  u64 n = 0;
  const auto [end, ec] = std::from_chars(v.data(), v.data() + v.size(), n);
  if (ec != std::errc{} || end != v.data() + v.size() || n == 0) return 8;
  return n;
}

u64 env_every() noexcept {
  static const u64 n = read_every();
  return n;
}

}  // namespace

std::span<u8> scratch(usize len) {
  thread_local std::vector<u8> bytes;
  if (bytes.size() < len) bytes.resize(len);
  return std::span<u8>(bytes.data(), len);
}

u64 hash_bytes(std::span<const u8> bytes) noexcept {
  if (bytes.empty()) return 0;
  const u64 h = larp::fast64(bytes);
  return h == 0 ? 1 : h;
}

u64 every() noexcept {
  const u64 forced = g_every_override.load(std::memory_order_relaxed);
  return forced != 0 ? forced : env_every();
}

bool watched(usize dst, u64 at) noexcept {
  return larp::mix64(static_cast<u64>(dst) ^ larp::mix64(at)) % every() == 0;
}

void count(usize cls, u64 len) noexcept {
  if (cls >= kClasses) return;
  Impl& s = impl();
  s.all_copies[cls].fetch_add(1, std::memory_order_relaxed);
  s.all_bytes[cls].fetch_add(len, std::memory_order_relaxed);
}

// A repeat is repeated payload at identical range: the same destination
// resource, offset and size with the same bytes as the last copy there. It is
// a cheap diagnostic, not removable traffic: an overlapping copy in between
// can be overwritten and restored by the repeat, and the key alone cannot say.
void record(usize dst, u64 at, u64 len, usize cls, u64 hash) {
  if (cls >= kClasses) return;
  Impl& s = impl();
  std::lock_guard lock(s.mu);
  const Key key{dst, at, len};
  const auto [it, inserted] = s.seen.try_emplace(key, Entry{hash, s.frame});
  bool same = false;
  if (!inserted) {
    same = it->second.hash == hash;
    it->second.hash = hash;
    it->second.last = s.frame;
  }
  Counts& c = s.watched;
  c.watched_copies[cls] += 1;
  c.watched_bytes[cls] += len;
  if (same) {
    c.same_copies[cls] += 1;
    c.same_bytes[cls] += len;
  }
}

Counts advance(u64 frames) {
  Impl& s = impl();
  Counts out;
  for (usize i = 0; i < kClasses; ++i) {
    out.copies[i] = s.all_copies[i].exchange(0, std::memory_order_relaxed);
    out.bytes[i] = s.all_bytes[i].exchange(0, std::memory_order_relaxed);
  }
  std::lock_guard lock(s.mu);
  s.frame += frames;
  for (usize i = 0; i < kClasses; ++i) {
    out.watched_copies[i] = s.watched.watched_copies[i];
    out.watched_bytes[i] = s.watched.watched_bytes[i];
    out.same_copies[i] = s.watched.same_copies[i];
    out.same_bytes[i] = s.watched.same_bytes[i];
  }
  s.watched = Counts{};
  for (auto it = s.seen.begin(); it != s.seen.end();) {
    const bool stale = s.frame >= it->second.last && s.frame - it->second.last >= kStaleFrames;
    if (stale)
      it = s.seen.erase(it);
    else
      ++it;
  }
  return out;
}

void reset_for_tests() {
  Impl& s = impl();
  for (usize i = 0; i < kClasses; ++i) {
    s.all_copies[i].store(0, std::memory_order_relaxed);
    s.all_bytes[i].store(0, std::memory_order_relaxed);
  }
  {
    std::lock_guard lock(s.mu);
    s.seen.clear();
    s.watched = Counts{};
    s.frame = 0;
  }
  g_every_override.store(0, std::memory_order_relaxed);
}

void set_every_for_tests(u64 n) noexcept {
  g_every_override.store(n, std::memory_order_relaxed);
}

}  // namespace larp::gpu::copy_same
