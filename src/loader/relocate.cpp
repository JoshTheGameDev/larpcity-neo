#include "larp/loader/relocate.h"

#include <Zydis/Zydis.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <tuple>

namespace larp::relocate {
namespace {

template <class T>
[[nodiscard]] T rd(uptr at) noexcept {
  T v;
  std::memcpy(&v, reinterpret_cast<const void*>(at), sizeof v);
  return v;
}

struct Layout {
  u32 len = 0;
  std::vector<std::pair<u32, u32>> code;       // executable sections
  std::vector<std::pair<u32, u32>> functions;  // function table, sorted
  std::vector<u32> pointers;                   // DIR64 relocation targets
};

// Where a PE32+ optional header keeps NumberOfRvaAndSizes, and where its data
// directories start. layout() reads up to directory 5, the base relocations.
constexpr usize kRvaCount = 108;
constexpr usize kDirectories = 112;
constexpr usize kDirectoriesRead = 6;

// `base` is a mapped image: its headers are there, SizeOfImage is the mapped
// length, and every read after it, and every extent the headers claim
// (section, exception table, relocation directory, pointer slot), is checked
// against that length. A crafted directory cannot make this read or allocate
// past the image; anything out of bounds refuses the layout (a headers error).
bool layout(uptr base, Layout& l) noexcept {
  if (rd<u16>(base) != 0x5A4D) return false;
  const usize pe = rd<u32>(base + 0x3C);
  const usize optional = pe + 24;
  // e_lfanew is title-controlled and read before the mapped length is known.
  // The first page is always committed in a mapped image and SizeOfImage sits
  // at optional + 56, so the bootstrap reads stay inside it.
  if (optional + 60 > 0x1000) return false;
  if (rd<u32>(base + pe) != 0x4550 || rd<u16>(base + optional) != 0x20B) return false;
  const usize len = rd<u32>(base + optional + 56);
  if (len == 0) return false;
  l.len = static_cast<u32>(len);
  auto u16_at = [&](usize at, u16& v) {
    if (at > len || len - at < 2) return false;
    v = rd<u16>(base + at);
    return true;
  };
  auto u32_at = [&](usize at, u32& v) {
    if (at > len || len - at < 4) return false;
    v = rd<u32>(base + at);
    return true;
  };
  u16 sections, optional_size;
  u32 count;
  if (!u16_at(pe + 6, sections) || !u16_at(pe + 20, optional_size) || !u32_at(optional + kRvaCount, count)) return false;
  // Directories 3 (exceptions) and 5 (base relocations) are read below. The
  // optional header must hold and count them, or those reads land in the
  // section table. An image without them is refused, not read as having none:
  // a move is only checked against the functions and pointers they list.
  if (optional_size < kDirectories + 8 * kDirectoriesRead || count < kDirectoriesRead) return false;
  const usize first = optional + optional_size;
  auto directory = [&](usize i, std::pair<u32, u32>& d) {
    return u32_at(optional + kDirectories + 8 * i, d.first) && u32_at(optional + kDirectories + 8 * i + 4, d.second);
  };
  for (usize s = 0; s < sections; ++s) {
    const usize at = first + 40 * s;
    u32 begin, size, flags;
    if (!u32_at(at + 12, begin) || !u32_at(at + 8, size) || !u32_at(at + 36, flags)) return false;
    if ((flags & 0x20000000u) == 0) continue;
    const u64 end = u64{begin} + size;
    if (end > len) return false;
    l.code.emplace_back(begin, static_cast<u32>(end));
  }
  std::pair<u32, u32> exceptions;
  if (!directory(3, exceptions)) return false;
  const auto [table, tsize] = exceptions;
  if (u64{table} + tsize > len) return false;
  for (usize i = 0; i < tsize / 12; ++i) {
    u32 b, e;
    if (!u32_at(table + 12 * i, b) || !u32_at(table + 12 * i + 4, e)) return false;
    if (b < e && e <= len) l.functions.emplace_back(b, e);
  }
  std::sort(l.functions.begin(), l.functions.end());
  std::pair<u32, u32> base_relocs;
  if (!directory(5, base_relocs)) return false;
  const auto [relocs, rsize] = base_relocs;
  if (u64{relocs} + rsize > len) return false;
  usize at = relocs;
  const usize end = at + rsize;
  while (at + 8 <= end) {
    u32 page, block32;
    if (!u32_at(at, page) || !u32_at(at + 4, block32)) return false;
    const usize block = block32;
    if ((block & 1) != 0) return false;
    if (block < 8 || at + block > end) break;  // a block may not run past the directory
    for (usize e = at + 8; e < at + block; e += 2) {
      u16 entry;
      if (!u16_at(e, entry)) return false;
      if ((entry >> 12) == 10) {  // IMAGE_REL_BASED_DIR64
        const u64 slot = u64{page} + (entry & 0xFFFu);
        // Refused, not dropped: a pointer left unrelocated would go unseen.
        if (slot + 8 > len) return false;
        l.pointers.push_back(static_cast<u32>(slot));
      }
    }
    at += block;
  }
  return true;
}

struct Range {
  u32 begin, len;
  usize index;
  auto operator<=>(const Range&) const = default;
};

// The range (sorted by offset) that holds `rva`.
[[nodiscard]] std::optional<usize> holder(std::span<const Range> ranges, u32 rva) noexcept {
  const auto it = std::partition_point(ranges.begin(), ranges.end(), [&](const Range& r) { return r.begin <= rva; });
  if (it == ranges.begin()) return std::nullopt;
  const Range& r = *(it - 1);
  if (rva - r.begin < r.len) return r.index;
  return std::nullopt;
}

struct Dec {
  ZydisDecoder d;
  Dec() noexcept {
    ZydisDecoderInit(&d, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
    ZydisDecoderEnableMode(&d, ZYDIS_DECODER_MODE_MPX, ZYAN_FALSE);  // as iced
  }
};
const ZydisDecoder& decoder() noexcept {
  static const Dec dec;
  return dec.d;
}

struct Insn {
  ZydisDecodedInstruction i;
  ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
  u64 ip;
  [[nodiscard]] const ZydisDecodedOperand* memory() const noexcept {
    for (u8 k = 0; k < i.operand_count_visible; ++k)
      if (ops[k].type == ZYDIS_OPERAND_TYPE_MEMORY && ops[k].mem.type != ZYDIS_MEMOP_TYPE_MIB) return &ops[k];
    return nullptr;
  }
};

// Decodes [begin, end) of the image, calling `each` with every instruction;
// int3 padding is skipped, and after bytes that are no instruction decoding
// goes on one byte further.
template <class F>
void decode(uptr base, u32 begin, u32 end, F&& each) {
  const u8* bytes = reinterpret_cast<const u8*>(base + begin);
  const usize len = end - begin;
  usize at = 0;
  Insn x;
  while (at < len) {
    if (bytes[at] == 0xCC) {
      ++at;
      continue;
    }
    usize pos = at, good = 0;
    while (pos < len) {
      if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder(), bytes + pos, len - pos, &x.i, x.ops))) break;
      x.ip = base + begin + pos;
      each(x);
      pos += x.i.length;
      good = pos - at;
    }
    at += std::max<usize>(good, 1);
  }
}

}  // namespace

std::expected<Found, MoveError> search(uptr base, std::span<const Moved> moved) {
  Layout l;
  if (!layout(base, l)) return std::unexpected(MoveError{MoveErrc::Headers});
  std::vector<Range> ranges;
  for (usize i = 0; i < moved.size(); ++i) ranges.push_back({moved[i].rva, moved[i].len, i});
  std::sort(ranges.begin(), ranges.end());
  Found out;
  if (ranges.empty()) {
    out.code = l.code;
    return out;
  }
  const u32 lowest = ranges.front().begin, highest = ranges.back().begin + ranges.back().len;

  for (const u32 at : l.pointers) {
    const u64 to = rd<u64>(base + at);
    if (to >= base && to - base <= 0xFFFFFFFFu) {
      if (auto r = holder(ranges, static_cast<u32>(to - base)))
        return std::unexpected(MoveError{MoveErrc::Pointer, *r, at});
    }
  }

  // Candidates: fields that as a RIP-relative displacement (with 0, 1, 2 or
  // 4 immediate bytes behind) or as an offset from the image base land in a range.
  std::vector<u32> candidates;
  for (const auto& [sb, se] : l.code) {
    const u8* code = reinterpret_cast<const u8*>(base + sb);
    const usize n = se - sb;
    for (usize i = 0; i + 4 <= n; ++i) {
      u32 value;
      std::memcpy(&value, code + i, 4);
      const u32 next = sb + static_cast<u32>(i) + 4 + value;
      if (next - (lowest - 4) >= highest - lowest + 4 && value - lowest >= highest - lowest) continue;
      bool hit = holder(ranges, value).has_value();
      for (const u32 tail : {0u, 1u, 2u, 4u}) hit = hit || holder(ranges, next + tail).has_value();
      if (hit) candidates.push_back(sb + static_cast<u32>(i));
    }
  }

  // The instructions around them, function by function.
  std::vector<u32> counts(moved.size(), 0);
  u32 done_until = 0;
  for (const u32 at : candidates) {
    if (at < done_until) continue;
    const auto sec = std::find_if(l.code.begin(), l.code.end(),
                                  [&](const auto& s) { return s.first <= at && at < s.second; });
    if (sec == l.code.end()) continue;
    const auto fi = std::partition_point(l.functions.begin(), l.functions.end(),
                                         [&](const auto& f) { return f.first <= at; });
    u32 begin, end;
    if (fi != l.functions.begin() && at < (fi - 1)->second) {
      begin = (fi - 1)->first;
      end = (fi - 1)->second;
    } else {
      begin = fi == l.functions.begin() ? sec->first : std::max((fi - 1)->second, sec->first);
      end = fi == l.functions.end() ? sec->second : std::min(fi->first, sec->second);
    }
    std::optional<std::pair<u32, usize>> image_relative;
    decode(base, begin, end, [&](const Insn& x) {
      const ZydisDecodedOperand* m = x.memory();
      if (m == nullptr) return;
      const u32 rva = static_cast<u32>(x.ip - base);
      const bool disp32 = x.i.raw.disp.size == 32;
      if (m->mem.base == ZYDIS_REGISTER_RIP || m->mem.base == ZYDIS_REGISTER_EIP) {
        u64 target = x.ip + x.i.length + static_cast<u64>(m->mem.disp.value);
        if (m->mem.base == ZYDIS_REGISTER_EIP) target &= 0xFFFFFFFFu;
        const u64 to = target - base;
        if (to <= 0xFFFFFFFFu) {
          if (auto r = holder(ranges, static_cast<u32>(to)); r && disp32) {
            out.sites.push_back({rva + x.i.raw.disp.offset, *r});
            ++counts[*r];
          }
        }
      } else if (m->mem.base != ZYDIS_REGISTER_NONE || m->mem.index != ZYDIS_REGISTER_NONE) {
        if (disp32) {
          if (auto r = holder(ranges, static_cast<u32>(m->mem.disp.value)); r && !image_relative)
            image_relative = std::pair{rva, *r};
        }
      }
    });
    if (image_relative)
      return std::unexpected(MoveError{MoveErrc::ImageRelative, image_relative->second, image_relative->first});
    done_until = end;
  }

  for (usize i = 0; i < moved.size(); ++i) {
    if (counts[i] != moved[i].sites)
      return std::unexpected(MoveError{MoveErrc::Sites, i, moved[i].rva, counts[i], moved[i].sites});
  }

  // The instructions that reach a range from outside it, as the caller names them.
  std::vector<Site> outside;
  for (usize r = 0; r < moved.size(); ++r) {
    for (const u32 at : moved[r].extra) {
      Insn x;
      const bool ok = ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder(), reinterpret_cast<const void*>(base + at), 15,
                                                          &x.i, x.ops));
      const ZydisDecodedOperand* m = ok ? x.memory() : nullptr;
      if (m == nullptr || (m->mem.base != ZYDIS_REGISTER_RIP && m->mem.base != ZYDIS_REGISTER_EIP) ||
          x.i.raw.disp.size != 32)
        return std::unexpected(MoveError{MoveErrc::Extra, r, at});
      outside.push_back({at + x.i.raw.disp.offset, r});
    }
    for (const auto& [field, value] : moved[r].fields) {
      if (rd<i32>(base + field) != value) return std::unexpected(MoveError{MoveErrc::Extra, r, field});
      outside.push_back({field, r});
    }
  }
  out.sites.insert(out.sites.end(), outside.begin(), outside.end());
  out.lowest = lowest;
  out.highest = highest;
  out.code = std::move(l.code);
  return out;
}

std::vector<std::optional<u32>> function_ends(uptr base, std::span<const u32> starts) {
  Layout l;
  if (!layout(base, l)) return std::vector<std::optional<u32>>(starts.size());
  std::vector<std::optional<u32>> out;
  out.reserve(starts.size());
  for (const u32 start : starts) {
    const auto fi = std::partition_point(l.functions.begin(), l.functions.end(),
                                         [&](const auto& f) { return f.first < start; });
    if (fi != l.functions.end() && fi->first == start) {
      out.push_back(fi->second);
      continue;
    }
    // A leaf has no entry: it ends with its first ret, if no function of the
    // table lies in between.
    std::optional<u32> end;
    const u32 cap = start > 0xFFFFFFFFu - 256 ? 0xFFFFFFFFu : start + 256;
    const u32 limit = std::min({fi == l.functions.end() ? 0xFFFFFFFFu : fi->first, cap, l.len});
    const bool clear = fi == l.functions.begin() || (fi - 1)->second <= start;
    if (clear && limit > start) {
      const u8* bytes = reinterpret_cast<const u8*>(base + start);
      const usize len = limit - start;
      ZydisDecodedInstruction i;
      ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
      for (usize pos = 0; pos < len;) {
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder(), bytes + pos, len - pos, &i, ops))) break;
        pos += i.length;
        if (i.mnemonic == ZYDIS_MNEMONIC_RET && i.meta.branch_type != ZYDIS_BRANCH_TYPE_FAR) {
          end = start + static_cast<u32>(pos);
          break;
        }
      }
    }
    out.push_back(end);
  }
  return out;
}

}  // namespace larp::relocate
