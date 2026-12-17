#include "larp/core/crc32.h"

#include "larp/core/cpu.h"

#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#define LARP_CRC32_CLMUL 1
#if defined(_MSC_VER)
#define LARP_CLMUL_TARGET
#else
#define LARP_CLMUL_TARGET __attribute__((target("pclmul,sse4.1")))
#endif
#endif

namespace larp::crc32_detail {

#if defined(LARP_CRC32_CLMUL)
namespace {

// The inverted state after `len` bytes (64 at least, a multiple of 16): four 128-bit lanes folded 64 bytes
// at a time, then into one, then reduced to 32 bits. The method and its constants are Intel's ("Fast CRC
// Computation for Generic Polynomials Using PCLMULQDQ Instruction", 2009), for the reflected polynomial
// 0xEDB88320, as zlib's and Chromium's builds use them.
LARP_CLMUL_TARGET u32 folded(u32 c, const u8* p, usize len) noexcept {
  const auto load = [](const u8* at) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(at)); };
  const __m128i k1k2 = _mm_set_epi64x(0x01c6e41596, 0x0154442bd4);
  const __m128i k3k4 = _mm_set_epi64x(0x00ccaa009e, 0x01751997d0);
  const __m128i k5 = _mm_set_epi64x(0, 0x0163cd6124);
  const __m128i poly = _mm_set_epi64x(0x01f7011641, 0x01db710641);
  const auto fold = [](__m128i x, __m128i k, __m128i next) LARP_CLMUL_TARGET {
    return _mm_xor_si128(_mm_xor_si128(_mm_clmulepi64_si128(x, k, 0x00), _mm_clmulepi64_si128(x, k, 0x11)), next);
  };
  __m128i x1 = _mm_xor_si128(load(p), _mm_cvtsi32_si128(static_cast<int>(c)));
  __m128i x2 = load(p + 16), x3 = load(p + 32), x4 = load(p + 48);
  p += 64;
  len -= 64;
  for (; len >= 64; p += 64, len -= 64) {
    x1 = fold(x1, k1k2, load(p));
    x2 = fold(x2, k1k2, load(p + 16));
    x3 = fold(x3, k1k2, load(p + 32));
    x4 = fold(x4, k1k2, load(p + 48));
  }
  x1 = fold(x1, k3k4, x2);
  x1 = fold(x1, k3k4, x3);
  x1 = fold(x1, k3k4, x4);
  for (; len >= 16; p += 16, len -= 16) x1 = fold(x1, k3k4, load(p));
  // 128 bits to 64, then Barrett's reduction to 32.
  const __m128i low32 = _mm_setr_epi32(~0, 0, ~0, 0);
  __m128i x = _mm_xor_si128(_mm_srli_si128(x1, 8), _mm_clmulepi64_si128(x1, k3k4, 0x10));
  x = _mm_xor_si128(_mm_clmulepi64_si128(_mm_and_si128(x, low32), k5, 0x00), _mm_srli_si128(x, 4));
  __m128i t = _mm_clmulepi64_si128(_mm_and_si128(x, low32), poly, 0x10);
  t = _mm_clmulepi64_si128(_mm_and_si128(t, low32), poly, 0x00);
  return static_cast<u32>(_mm_extract_epi32(_mm_xor_si128(x, t), 1));
}

}  // namespace
#endif

u32 wide(u32 crc, std::span<const u8> bytes) noexcept {
  u32 c = ~crc;
#if defined(LARP_CRC32_CLMUL)
  static const bool clmul = cpu::features().pclmul && cpu::features().sse41;
  if (clmul && bytes.size() >= 64) {
    const usize whole = bytes.size() & ~usize{15};
    c = folded(c, bytes.data(), whole);
    bytes = bytes.subspan(whole);
  }
#endif
  return ~by_table(c, bytes);
}

}  // namespace larp::crc32_detail
