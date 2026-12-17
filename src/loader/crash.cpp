// crash.h's platform-neutral part: the clwb write-back decoders and the compare's flags, which the crash handler
// in crash_win.cpp uses to step over a faulting clwb.
#include "larp/loader/crash.h"

#include <bit>

namespace larp::crash::detail {

std::optional<usize> clwb_len(std::span<const u8, 15> code) noexcept {
  const usize at = (code[1] & 0xf0) == 0x40 ? 2 : 1;
  if (code[0] != 0x66 || code[at] != 0x0f || code[at + 1] != 0xae) return std::nullopt;
  const u32 modrm = code[at + 2];
  const u32 mode = modrm >> 6;
  const u32 rm = modrm & 7;
  if (mode == 3 || ((modrm >> 3) & 7) != 6) return std::nullopt;
  usize len = at + 3;
  u32 base = rm;
  if (rm == 4) {
    base = code[len] & 7u;
    len += 1;
  }
  if (mode == 0) {
    if (rm == 5 || (rm == 4 && base == 5)) len += 4;
  } else if (mode == 1) {
    len += 1;
  } else if (mode == 2) {
    len += 4;
  }
  return len;
}

std::optional<ClwbLoop> clwb_loop(std::span<const u8> code) noexcept {
  // clwb [base]: 66 [40|41] 0f ae, ModRM mod 00, reg 6, no SIB or displacement.
  if (code.size() < 2) return std::nullopt;
  u32 rex = 0;
  usize at = 1;
  if (code[1] == 0x40 || code[1] == 0x41) {
    rex = code[1];
    at = 2;
  }
  if (code[0] != 0x66) return std::nullopt;
  if (code.size() < at + 2 || code[at] != 0x0f || code[at + 1] != 0xae) return std::nullopt;
  if (code.size() < at + 3) return std::nullopt;
  const u32 modrm = code[at + 2];
  const u32 rm = modrm & 7;
  if ((modrm >> 6) != 0 || ((modrm >> 3) & 7) != 6 || rm == 4 || rm == 5) return std::nullopt;
  const u32 base = rm | ((rex & 1) << 3);
  // add base, 0x40: REX.W(+B) 83 /0 ib.
  const usize add = at + 3;
  if (code.size() < add + 4) return std::nullopt;
  if (code[add] != (0x48u | (base >> 3)) || code[add + 1] != 0x83 || code[add + 2] != (0xc0u | (base & 7)) ||
      code[add + 3] != 0x40) {
    return std::nullopt;
  }
  // cmp base, limit: REX.W 39 /r with base in r/m.
  const usize cmp = add + 4;
  if (code.size() < cmp + 3) return std::nullopt;
  const u32 cmp_rex = code[cmp];
  const u32 cmp_modrm = code[cmp + 2];
  if (cmp_rex < 0x48 || cmp_rex > 0x4f || code[cmp + 1] != 0x39) return std::nullopt;
  if ((cmp_modrm >> 6) != 3 || ((cmp_modrm & 7) | ((cmp_rex & 1) << 3)) != base) return std::nullopt;
  const u32 limit = ((cmp_modrm >> 3) & 7) | ((cmp_rex & 4) << 1);
  // jbe top.
  const usize jump = cmp + 3;
  const usize len = jump + 2;
  if (code.size() < jump + 1 || code[jump] != 0x76) return std::nullopt;
  if (code.size() < jump + 2) return std::nullopt;
  if (static_cast<i64>(static_cast<i8>(code[jump + 1])) != -static_cast<i64>(len)) return std::nullopt;
  if (limit == base) return std::nullopt;
  return ClwbLoop{static_cast<u8>(base), static_cast<u8>(limit), len};
}

u32 cmp_flags(u64 a, u64 b) noexcept {
  const u64 r = a - b;
  u32 flags = a < b ? 1u : 0u;
  if (std::popcount(static_cast<u8>(r & 0xff)) % 2 == 0) flags |= 1u << 2;
  flags |= static_cast<u32>(((a ^ b ^ r) >> 4) & 1) << 4;
  if (r == 0) flags |= 1u << 6;
  flags |= static_cast<u32>(r >> 63) << 7;
  flags |= static_cast<u32>(((a ^ b) & (a ^ r)) >> 63) << 11;
  return flags;
}

}  // namespace larp::crash::detail
