// Diagnostic for LARP_COPY_SAME: hashes copy-queue upload bytes where they
// reach staging, and counts the staged pieces that are repeated payload at
// identical range (the same bytes as the last piece to the same destination
// resource, offset and size). The count is a cheap diagnostic, not removable
// traffic: it includes a repeat whose overlap was overwritten in between.
// Only a fixed 1-in-N sample of destinations is watched (LARP_COPY_SAME_EVERY,
// default 8; 1 watches every copy), so unwatched pieces take the normal path.
// Pure: no D3D12 types, so the hash and the bounded map are tested directly.
#pragma once

#include <array>
#include <span>

#include "larp/core/base.h"

namespace larp::gpu::copy_same {

// One of the four CopyClass kinds.
inline constexpr usize kClasses = 4;
// Map entries not seen for this many frames are dropped.
inline constexpr u64 kStaleFrames = 120;

// Hash in cached memory before writing to the write-combined upload buffer.
// The span is valid until the next scratch call on this thread.
[[nodiscard]] std::span<u8> scratch(usize len);

// The content hash: larp::fast64, with 0 reserved for no bytes and a 0 hash
// result mapped to 1.
[[nodiscard]] u64 hash_bytes(std::span<const u8> bytes) noexcept;

// The watched share: 1 in every() destinations (LARP_COPY_SAME_EVERY, read
// once; default 8, invalid or 0 -> 8).
[[nodiscard]] u64 every() noexcept;

// Whether destination `dst` at `at` is watched: a fixed subset of destinations,
// so every write to a watched destination is seen.
[[nodiscard]] bool watched(usize dst, u64 at) noexcept;

// Per kind since the last advance: all pieces (copies, bytes) and the watched
// sample (watched_copies, watched_bytes, same_copies, same_bytes).
struct Counts {
  std::array<u64, kClasses> copies{};
  std::array<u64, kClasses> bytes{};
  std::array<u64, kClasses> watched_copies{};
  std::array<u64, kClasses> watched_bytes{};
  std::array<u64, kClasses> same_copies{};
  std::array<u64, kClasses> same_bytes{};
};

// Counts one staged piece of `len` bytes, of kind `cls`, watched or not.
// Safe from any thread; no lock.
void count(usize cls, u64 len) noexcept;
// Records one watched staged piece of `len` bytes (content hash `hash`) to
// destination resource `dst` at `at`, of kind `cls`. Safe from any thread.
void record(usize dst, u64 at, u64 len, usize cls, u64 hash);
// Ends a period of `frames` frames: returns its counts and drops map entries
// not seen for kStaleFrames frames.
[[nodiscard]] Counts advance(u64 frames);
// Clears the map, counts and frame counter, and forgets any test override of
// every() (tests).
void reset_for_tests();
// Forces every() to `n` (0: the environment's value) (tests).
void set_every_for_tests(u64 n) noexcept;

}  // namespace larp::gpu::copy_same
