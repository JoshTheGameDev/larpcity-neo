// Raw DEFLATE (RFC 1951) decoding with zlib's acceptance rules, so results
// match the Rust side (zlib-rs, a port of zlib) on every input, valid or not:
//  - HLIT > 286 or HDIST > 30 is an error;
//  - an over-subscribed code is an error; an incomplete one is an error
//    except a literal/length or distance code whose longest length is 1;
//    an empty code is accepted and fails only if a symbol is decoded;
//  - literal/length 286/287 and distance 30/31 (fixed codes) are errors;
//  - a distance reaching before the start of the output is an error;
//  - bytes after the final block are ignored.
#pragma once

#include <optional>
#include <span>
#include <vector>

#include "larp/core/base.h"

namespace larp::deflate {

// Decodes a raw DEFLATE stream that must end (final block complete) having
// produced exactly `expected` bytes. Never allocates more than `expected`.
[[nodiscard]] std::optional<std::vector<u8>> inflate_exact(std::span<const u8> packed,
                                                           usize expected);

// Inflates a zlib (RFC 1950) stream into `out` as zlib does with a 15-bit
// window: the header and the Adler-32 checked, bytes after the trailer
// ignored. The bytes written, which may be fewer than `out` holds; nullopt
// for a bad or truncated stream or one that does not fit.
[[nodiscard]] std::optional<usize> zlib_inflate(std::span<const u8> stream, std::span<u8> out);

// Like zlib_inflate, but requires the stream to end at its Adler-32 trailer
// and to produce exactly `expected` bytes. `out` may have one spare byte so
// callers can detect output beyond the title's destination size.
[[nodiscard]] std::optional<usize> zlib_inflate_exact(std::span<const u8> stream, std::span<u8> out, usize expected);

}  // namespace larp::deflate
