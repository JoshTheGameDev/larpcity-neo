// larp core: HierBitset, a bitset with summary levels (design §7.1: the
// title-memory interest and dirty sets).
//
// Level 0 holds the bits; each bit of level k+1 says "word w of level k is
// non-zero". With 64-ary fan-out, three levels cover 2^18 bits per top word
// and scanning for set bits costs O(set bits + levels), not O(size):
// a 64 GiB address space in 4 KiB pages (16M bits) is scanned in a handful
// of word reads when little is set.
#pragma once

#include <bit>
#include <vector>

#include "larp/core/base.h"

namespace larp {

class HierBitset {
 public:
  HierBitset() = default;
  explicit HierBitset(usize bits) { resize(bits); }

  void resize(usize bits) {
    bits_ = bits;
    levels_.clear();
    usize n = bits;
    do {
      const usize words = n / 64 + (n % 64 != 0);
      levels_.emplace_back(words, 0);
      n = words;
    } while (n > 1);
  }

  [[nodiscard]] usize size() const noexcept { return bits_; }

  [[nodiscard]] bool test(usize i) const noexcept {
    LARP_ASSERT(i < bits_);
    return (levels_[0][i >> 6] >> (i & 63)) & 1;
  }

  // Returns true if the bit was clear.
  bool set(usize i) noexcept {
    LARP_ASSERT(i < bits_);
    for (usize l = 0; l < levels_.size(); ++l) {
      u64& w = levels_[l][i >> 6];
      const u64 bit = u64{1} << (i & 63);
      const bool was_empty = w == 0;
      const bool had = (w & bit) != 0;
      w |= bit;
      if (l == 0 && had) return false;
      if (!was_empty) break;  // summary above already says non-zero
      i >>= 6;
    }
    return true;
  }

  // Returns true if the bit was set.
  bool clear(usize i) noexcept {
    LARP_ASSERT(i < bits_);
    for (usize l = 0; l < levels_.size(); ++l) {
      u64& w = levels_[l][i >> 6];
      const u64 bit = u64{1} << (i & 63);
      if (l == 0 && !(w & bit)) return false;
      w &= ~bit;
      if (w != 0) break;  // word still non-zero: summaries unchanged
      i >>= 6;
    }
    return true;
  }

  // Sets bits [first, first + count).
  void set_range(usize first, usize count) noexcept {
    if (first >= bits_ || count > bits_ - first) return;
    for (usize i = first; i < first + count; ++i) set(i);
  }

  void clear_all() noexcept {
    for (auto& l : levels_) std::fill(l.begin(), l.end(), 0);
  }

  [[nodiscard]] bool any() const noexcept {
    return !levels_.empty() && !levels_.back().empty() && levels_.back()[0] != 0;
  }

  // First set bit at or after `from`, or size() if none.
  [[nodiscard]] usize next(usize from) const noexcept {
    if (from >= bits_) return bits_;
    return find_from(0, from);
  }

  // Calls f(index) for every set bit in ascending order. f may not modify
  // the set (use drain for that).
  template <class F>
  void for_each(F&& f) const {
    for (usize i = next(0); i < bits_; i = next(i + 1)) f(i);
  }

  // Calls f(index) for every set bit and clears them all.
  template <class F>
  void drain(F&& f) {
    for_each(f);
    clear_all();
  }

  [[nodiscard]] usize count() const noexcept {
    if (levels_.empty()) return 0;
    usize n = 0;
    for (u64 w : levels_[0]) n += static_cast<usize>(std::popcount(w));
    return n;
  }

 private:
  // First set bit of level `l` at or after `pos`; for l == 0 that is the answer.
  usize find_from(usize l, usize pos) const noexcept {
    const auto& lv = levels_[l];
    const usize limit = l == 0 ? bits_ : lv.size() * 64;
    while (pos < limit) {
      const usize w = pos >> 6;
      const u64 word = lv[w] & (~u64{0} << (pos & 63));
      if (word) {
        const usize at = (w << 6) + static_cast<usize>(std::countr_zero(word));
        return at < limit ? at : (l == 0 ? bits_ : SIZE_MAX);
      }
      // Nothing left in this word: ask the level above for the next non-zero word.
      if (l + 1 >= levels_.size()) return l == 0 ? bits_ : SIZE_MAX;
      const usize up = find_from(l + 1, w + 1);
      if (up == SIZE_MAX || up >= lv.size()) return l == 0 ? bits_ : SIZE_MAX;
      pos = up << 6;
    }
    return l == 0 ? bits_ : SIZE_MAX;
  }

  usize bits_ = 0;
  std::vector<std::vector<u64>> levels_;
};

}  // namespace larp
