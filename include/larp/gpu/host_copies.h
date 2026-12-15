// The copy queue's runs (port of larp-gpu host.rs at 06c7b857: `Spans`,
// `ordered_copies`, `copy_runs_core`; and host/copy_stream.rs: `linear`,
// `prepare`, `Runs`, `emit`, `send`).
//
// The copies a submission sends up on the copy queue, in the order they were
// taken, become runs: a copy all of whose bytes later copies write is left
// out (those hold later bytes); a copy that writes a byte an earlier copy of
// the run writes begins the next run, which the queue runs after it. Copies
// already in emission order and disjoint are the one run as they are
// (`prepare`'s direct run); a run's adjacent copies of one source to one
// destination in one class are folded into one copy when batching.
//
// The first step of host.rs (gpu-host-1): nothing of the running program
// calls it until `Host::copy_send_refs` is ported (gpu-host-15b).
#pragma once

#include <algorithm>
#include <map>
#include <optional>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include "larp/core/base.h"

namespace larp::gpu::host {

// Disjoint ranges `[from, to)` of one buffer by their start, those that touch joined.
class Spans {
 public:
  // Whether one range holds all of `[from, to)`.
  [[nodiscard]] bool covers(u64 from, u64 to) const;
  // Whether a range shares a byte with `[from, to)`.
  [[nodiscard]] bool meets(u64 from, u64 to) const;
  void add(u64 from, u64 to, std::vector<u64>& scratch);
  void clear() noexcept { m_.clear(); }
  [[nodiscard]] const std::map<u64, u64>& ranges() const noexcept { return m_; }

 private:
  std::map<u64, u64> m_;
};

// A copy as the runs see it: the destination buffer's identity, the offset
// written and the bytes.
struct CopyAt {
  usize to = 0;
  u64 at = 0;
  u64 len = 0;
};

namespace detail {
// (destination, start, end, index): whether each destination is written in
// ascending, disjoint spans (at most 8 destinations, interleaved or not).
[[nodiscard]] bool ordered_copies(std::span<const std::tuple<usize, u64, u64, u32>> items);
[[nodiscard]] std::vector<CopyAt>& copy_at_scratch() noexcept;
}  // namespace detail

// The copies' runs: indices into `copies`, in order.
[[nodiscard]] std::vector<std::vector<usize>> copy_runs_core(std::span<const CopyAt> copies);

template <class Get>
[[nodiscard]] std::vector<std::vector<usize>> copy_runs_core(usize n, const Get& get) {
  std::vector<CopyAt>& copies = detail::copy_at_scratch();
  copies.reserve(n);
  for (usize i = 0; i < n; ++i) {
    const auto [to, at, len] = get(i);
    copies.push_back(CopyAt{static_cast<usize>(to), static_cast<u64>(at), static_cast<u64>(len)});
  }
  return copy_runs_core(std::span<const CopyAt>(copies));
}

namespace copy_stream {

// Destination and source identity, byte offsets (destination, source), length and accounting class.
struct Info {
  usize dst = 0;
  usize src = 0;
  u64 at = 0;
  u64 off = 0;
  u64 len = 0;
  usize cls = 0;
};

namespace detail {
// If already in emission order and disjoint, the input itself is the sole run.
// The destination offset must still increase across source changes.
template <class InfoFn>
[[nodiscard]] bool linear(usize n, const InfoFn& info) {
  std::optional<std::tuple<usize, usize, u64>> prev;
  for (usize i = 0; i < n; ++i) {
    const Info c = info(i);
    if (c.at > ~u64{0} - c.len) return false;
    const u64 end = c.at + c.len;
    if (c.len == 0) return false;
    if (prev) {
      const auto [d, s, e] = *prev;
      if (c.dst < d || (c.dst == d && (c.src < s || c.at < e))) return false;
    }
    prev = std::tuple{c.dst, c.src, end};
  }
  return n != 0;
}

// Folds adjacent source and destination spans only within the same barrier
// interval and accounting class. Never reads the next descriptor twice.
template <class It, class InfoFn, class CopyFn>
void send(It first_it, It last_it, const InfoFn& info, bool batch, CopyFn&& copy) {
  if (!batch) {
    for (It it = first_it; it != last_it; ++it) {
      const usize i = *it;
      copy(i, info(i).len);
    }
    return;
  }
  It it = first_it;
  if (it == last_it) return;
  usize first = *it;
  Info current = info(first);
  for (++it; it != last_it; ++it) {
    const usize i = *it;
    const Info next = info(i);
    const Info c = current;
    const bool same = c.dst == next.dst && c.src == next.src && c.cls == next.cls;
    const bool at_meets = c.at <= ~u64{0} - c.len && c.at + c.len == next.at;
    const bool off_meets = c.off <= ~u64{0} - c.len && c.off + c.len == next.off;
    if (same && at_meets && off_meets && c.len <= ~u64{0} - next.len) {
      current.len = c.len + next.len;
    } else {
      copy(first, c.len);
      first = i;
      current = next;
    }
  }
  copy(first, current.len);
}

// An index range 0..n as iterators.
struct Count {
  usize i;
  usize operator*() const noexcept { return i; }
  Count& operator++() noexcept {
    ++i;
    return *this;
  }
  bool operator==(const Count& o) const noexcept = default;
};

[[nodiscard]] std::vector<std::pair<std::tuple<usize, usize, u64>, usize>>& emit_key_scratch() noexcept;
}  // namespace detail

// The runs: the input itself (`direct`, its count) or the planner's runs.
struct Runs {
  std::optional<usize> direct;
  std::vector<std::vector<usize>> indexed;

  [[nodiscard]] usize len() const noexcept { return direct ? 1 : indexed.size(); }

  // Run `k`'s copies through `copy(index, bytes)`, folded when `batch`.
  // Batching sorts a run of more than 2 by (destination, source, offset);
  // where two copies tie on all three the Rust's unstable sort leaves the
  // order unspecified: here the earlier index goes first.
  template <class InfoFn, class CopyFn>
  void emit(usize k, const InfoFn& info, bool batch, CopyFn&& copy) {
    if (direct) {
      detail::send(detail::Count{0}, detail::Count{*direct}, info, batch, copy);
      return;
    }
    std::vector<usize>& run = indexed[k];
    if (batch && run.size() > 2) {
      auto& keyed = detail::emit_key_scratch();
      keyed.reserve(run.size());
      for (const usize i : run) {
        const Info c = info(i);
        keyed.emplace_back(std::tuple{c.dst, c.src, c.at}, i);
      }
      std::ranges::sort(keyed);
      for (usize j = 0; j < run.size(); ++j) run[j] = keyed[j].second;
    }
    detail::send(run.begin(), run.end(), info, batch, copy);
  }
};

template <class InfoFn, class Fallback>
[[nodiscard]] Runs prepare(usize n, const InfoFn& info, Fallback&& fallback) {
  Runs runs;
  if (detail::linear(n, info))
    runs.direct = n;
  else
    runs.indexed = fallback();
  return runs;
}

}  // namespace copy_stream

}  // namespace larp::gpu::host
