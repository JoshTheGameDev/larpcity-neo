#pragma once

#include <algorithm>
#include <array>
#include <cstdlib>
#include <optional>
#include <span>
#include <vector>
#include <string_view>

namespace larp::gpu::scatter {

namespace detail {
inline std::size_t parse_min_copies(std::optional<std::string_view> value) noexcept {
  constexpr std::size_t kDefault = 16;
  constexpr std::size_t kMin = 8;
  constexpr std::size_t kMax = 256;
  if (!value) return kDefault;
  std::string_view v = *value;
  auto blank = [](char c) noexcept { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
  while (!v.empty() && blank(v.front())) v.remove_prefix(1);
  while (!v.empty() && blank(v.back())) v.remove_suffix(1);
  if (v.empty()) return kDefault;
  std::size_t parsed = 0;
  for (char c : v) {
    if (c < '0' || c > '9') return kDefault;
    const std::size_t digit = static_cast<std::size_t>(c - '0');
    if (parsed > kMax) {
      parsed = kMax;
    } else {
      parsed = parsed * 10 + digit;
    }
  }
  return std::clamp(parsed, kMin, kMax);
}
}  // namespace detail

inline std::size_t min_copies() {
#ifdef _WIN32
  static const std::size_t count = [] {
    const char* value = std::getenv("LARP_HEAP_SCATTER_MIN");
    return detail::parse_min_copies(value ? std::optional<std::string_view>(value) : std::nullopt);
  }();
  return count;
#else
  return 16;
#endif
}

inline bool enabled() {
#ifdef _WIN32
  static const bool on = [] {
    const char* value = std::getenv("LARP_HEAP_SCATTER");
    return value && std::string_view(value) == "1";
  }();
  return on;
#else
  return false;
#endif
}

// ByteAddressBuffer offsets are unsigned dwords expressed in bytes.
// Bound long loops and leave larger copies to the native copy engine.
constexpr bool fits(unsigned long long offset, unsigned long long at, unsigned long long bytes) {
  return bytes && bytes <= (1u << 20) && ((offset | at | bytes) & 3) == 0 &&
         offset <= (1ull << 32) - bytes && at <= (1ull << 32) - bytes;
}

// For a single destination and independent upload sources. Keep every connected
// component of overlapping writes together, including transitive overlaps.
// Bound the scan for exceptional ranges and leave dense cases on the old path.
template<class Copy>
bool split(std::span<const Copy> input, std::vector<Copy>& gpu, std::vector<Copy>& native) {
  std::array<std::size_t, 8> index{};
  std::size_t count = 0;
  for (std::size_t i = 0; i < input.size(); ++i) {
    const auto& c = input[i];
    if (!fits(c.offset, c.at, c.len)) {
      if (count == index.size() || c.at > ~0ull - c.len) return false;
      index[count++] = i;
    }
  }
  if (!count) return false;
  for (std::size_t k = 0; k < count; ++k) {
    const auto& a = input[index[k]];
    for (std::size_t i = 0; i < input.size(); ++i) {
      const auto& b = input[i];
      if (a.at >= b.at + b.len || b.at >= a.at + a.len) continue;
      const auto end = index.begin() + static_cast<std::ptrdiff_t>(count);
      if (std::find(index.begin(), end, i) != end) continue;
      if (count == index.size()) return false;
      index[count++] = i;
    }
  }
  if (input.size() - count < min_copies()) return false;
  std::sort(index.begin(), index.begin() + static_cast<std::ptrdiff_t>(count));
  gpu.reserve(input.size() - count);
  native.reserve(count);
  std::size_t k = 0;
  for (std::size_t i = 0; i < input.size(); ++i) {
    if (k < count && index[k] == i) {
      native.push_back(input[i]);
      ++k;
    } else {
      gpu.push_back(input[i]);
    }
  }
  return true;
}

// One destination fed by immutable, independently owned staging ranges.
// Only the last writer of each byte matters, since the first reader is
// behind the batch's fence. Never widen a write across a gap.
template<class Copy>
bool partition_uploads(std::span<const Copy> input, std::vector<Copy>& output) {
  using Offset = unsigned long long;
  if (!output.empty() || input.size() < min_copies() || input.size() > 65535 || !input.front().to) return false;
  struct Entry { Offset begin; unsigned index; };
  std::vector<Entry> order;
  order.reserve(input.size());
  for (unsigned i = 0; i < input.size(); ++i) {
    const auto& c = input[i];
    if (c.to != input.front().to || !c.from || c.to == c.from || !fits(c.offset, c.at, c.len)) return false;
    order.push_back({c.at, i});
  }
  std::sort(order.begin(), order.end(), [](Entry a, Entry b) { return a.begin < b.begin; });
  // Index by original input so each staging source stays together.
  struct Part { Offset start; Offset end; unsigned next; };
  std::vector<unsigned> head(input.size(), 0);
  std::vector<Part> parts;
  parts.reserve(input.size());
  const auto end_of = [&](unsigned i) {
    const auto& c = input[order[i].index];
    return c.at + c.len;
  };
  for (unsigned i = 0; i < order.size();) {
    Offset end = end_of(i);
    unsigned j = i + 1;
    while (j < order.size() && order[j].begin < end) {
      // Bound the quadratic work inside one connected component.
      if (j - i >= 16) return false;
      end = (std::max<Offset>)(end, end_of(j++));
    }
    Offset pos = order[i].begin;
    // A connected component has no gaps. Its newest covering input
    // wins until that input ends or another input starts.
    while (pos < end) {
      unsigned last = 0;
      Offset next = end;
      for (unsigned k = i; k < j; ++k) {
        if (order[k].begin > pos) {
          next = order[k].begin;
          break;
        }
        if (end_of(k) > pos) last = (std::max)(last, order[k].index);
      }
      const auto& c = input[last];
      next = (std::min<Offset>)(next, c.at + c.len);
      unsigned& h = head[last];
      if (h && parts[h - 1].end == pos) parts[h - 1].end = next;
      else {
        parts.push_back({pos, next, h});
        h = static_cast<unsigned>(parts.size());
      }
      pos = next;
    }
    i = j;
  }
  if (parts.size() < min_copies() || parts.size() > 65535) return false;
  output.reserve(parts.size());
  for (unsigned i = 0; i < input.size(); ++i) {
    for (unsigned h = head[i]; h; ) {
      const Part& p = parts[h - 1];
      auto c = input[i];
      c.offset += p.start - c.at;
      c.at = p.start;
      c.len = p.end - p.start;
      output.push_back(c);
      h = p.next;
    }
  }
  return true;
}

// split() has already separated the exceptions from every shader write.
// Native writes sharing the dispatch list must also be mutually disjoint.
template<class Copy>
bool independent_tail(std::span<const Copy> tail) {
  if (tail.size() > 8) return false;
  for (std::size_t i = 0; i < tail.size(); ++i) {
    const auto& a = tail[i];
    if (!a.len || a.at > ~0ull - a.len || a.offset > ~0ull - a.len || !a.from) return false;
    for (std::size_t j = 0; j < i; ++j) {
      const auto& b = tail[j];
      if (a.at < b.at + b.len && b.at < a.at + a.len) return false;
    }
  }
  return true;
}
}  // namespace larp::gpu::scatter
