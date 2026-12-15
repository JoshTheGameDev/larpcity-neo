// The copy queue's runs (port of larp-gpu host.rs at 06c7b857, lines 592-868).
#include "larp/gpu/host_copies.h"

#include <unordered_map>

namespace larp::gpu::host {

bool Spans::covers(u64 from, u64 to) const {
  auto it = m_.upper_bound(from);
  if (it == m_.begin()) return false;
  --it;
  return it->second >= to;
}

bool Spans::meets(u64 from, u64 to) const {
  auto it = m_.lower_bound(to);
  if (it == m_.begin()) return false;
  --it;
  return it->second > from;
}

void Spans::add(u64 from, u64 to, std::vector<u64>& scratch) {
  if (auto it = m_.upper_bound(from); it != m_.begin()) {
    --it;
    if (it->second >= from) {
      from = it->first;
      to = std::max(to, it->second);
    }
  }
  scratch.clear();
  for (auto it = m_.lower_bound(from); it != m_.end() && it->first <= to; ++it) scratch.push_back(it->first);
  for (const u64 a : scratch) {
    if (auto it = m_.find(a); it != m_.end()) {
      to = std::max(to, it->second);
      m_.erase(it);
    }
  }
  m_.insert_or_assign(from, to);
}

namespace detail {

// Adapted from CNF-Larp (72dadfb). Proves that each destination is written in
// ascending, disjoint spans. Different buffers may be interleaved.
bool ordered_copies(std::span<const std::tuple<usize, u64, u64, u32>> items) {
  std::pair<usize, u64> ends[8]{};
  usize used = 0;
  for (const auto& [id, at, end, idx] : items) {
    (void)idx;
    if (end <= at || end == ~u64{0}) return false;
    std::pair<usize, u64>* found = nullptr;
    for (usize k = 0; k < used; ++k) {
      if (ends[k].first == id) {
        found = &ends[k];
        break;
      }
    }
    if (found) {
      if (at < found->second) return false;
      found->second = end;
    } else {
      if (used == std::size(ends)) return false;
      ends[used] = {id, end};
      ++used;
    }
  }
  return true;
}

std::vector<CopyAt>& copy_at_scratch() noexcept {
  thread_local std::vector<CopyAt> copies;
  if (copies.capacity() > 65536) {
    copies = {};
    copies.shrink_to_fit();
  }
  copies.clear();
  return copies;
}

}  // namespace detail

namespace copy_stream::detail {
std::vector<std::pair<std::tuple<usize, usize, u64>, usize>>& emit_key_scratch() noexcept {
  thread_local std::vector<std::pair<std::tuple<usize, usize, u64>, usize>> keyed;
  if (keyed.capacity() > 65536) {
    keyed = {};
    keyed.shrink_to_fit();
  }
  keyed.clear();
  return keyed;
}
}  // namespace copy_stream::detail

namespace {

// host.rs KEEP_BYTES: the scratch a thread keeps between submissions.
constexpr usize kKeepBytes = usize{256} << 10;

struct GenSpans {
  u32 gen_id = 0;
  Spans spans;
};

using Item = std::tuple<usize, u64, u64, u32>;

struct Scratch {
  std::vector<Item> items;
  std::vector<u8> state;
  Spans cluster_spans;
  std::unordered_map<usize, GenSpans> run_map;
  std::vector<u64> scratch;
  u32 gen_ctr = 0;
};

thread_local Scratch t_scratch;

u64 saturating_add(u64 a, u64 b) { return a > ~u64{0} - b ? ~u64{0} : a + b; }

}  // namespace

std::vector<std::vector<usize>> copy_runs_core(std::span<const CopyAt> copies) {
  const usize n = copies.size();
  if (n == 0) return {};
  if (n == 1) return {{0}};
  Scratch& s = t_scratch;
  auto& items = s.items;
  auto& state = s.state;
  items.clear();
  items.reserve(n);
  bool any_zero = false;
  for (usize i = 0; i < n; ++i) {
    const CopyAt& c = copies[i];
    if (c.len == 0) any_zero = true;
    items.emplace_back(c.to, c.at, saturating_add(c.at, c.len), static_cast<u32>(i));
  }
  if (n >= 16 && detail::ordered_copies(items)) {
    std::vector<usize> all(n);
    for (usize i = 0; i < n; ++i) all[i] = i;
    return {std::move(all)};
  }
  // Sorted by (buffer, start offset) so overlapping intervals on the same
  // buffer are contiguous connected components (ties do not change the runs).
  std::ranges::sort(items, [](const Item& a, const Item& b) {
    return std::pair{std::get<0>(a), std::get<1>(a)} < std::pair{std::get<0>(b), std::get<1>(b)};
  });

  // 0 = dropped (covered by later copies), 1 = kept & disjoint, 2 = kept & clustered.
  state.assign(n, 1);
  bool any_clustered = false;
  usize kept_count = n;

  usize start = 0;
  while (start < n) {
    const usize to = std::get<0>(items[start]);
    u64 max_end = std::get<2>(items[start]);
    usize end = start + 1;
    while (end < n && std::get<0>(items[end]) == to) {
      const u64 cur_at = std::get<1>(items[end]);
      if (cur_at < max_end || (any_zero && cur_at <= max_end)) {
        if (std::get<2>(items[end]) > max_end) max_end = std::get<2>(items[end]);
        ++end;
      } else {
        break;
      }
    }
    const usize clen = end - start;
    if (clen == 1) {
      // Singleton: cannot be covered by or conflict with any other copy.
    } else if (clen == 2 && !any_zero) {
      Item a = items[start];
      Item b = items[start + 1];
      if (std::get<3>(a) > std::get<3>(b)) std::swap(a, b);
      // `a` is earlier than `b`.
      if (std::get<1>(b) <= std::get<1>(a) && std::get<2>(b) >= std::get<2>(a)) {
        state[std::get<3>(a)] = 0;
        --kept_count;
      } else {
        state[std::get<3>(a)] = 2;
        state[std::get<3>(b)] = 2;
        any_clustered = true;
      }
    } else if (!any_zero && std::get<1>(items[start]) == std::get<1>(items[end - 1]) && max_end != ~u64{0} &&
               std::all_of(items.begin() + static_cast<std::ptrdiff_t>(start),
                           items.begin() + static_cast<std::ptrdiff_t>(end),
                           [&](const Item& item) { return std::get<2>(item) == max_end; })) {
      // Sorted starts agree at both ends, and every write ends at max_end:
      // only the last input write survives.
      usize last = 0;
      for (usize k = start; k < end; ++k) {
        const usize idx = std::get<3>(items[k]);
        state[idx] = 0;
        last = std::max(last, idx);
      }
      state[last] = 1;
      kept_count -= clen - 1;
    } else {
      const auto first = items.begin() + static_cast<std::ptrdiff_t>(start);
      const auto past = items.begin() + static_cast<std::ptrdiff_t>(end);
      std::sort(first, past, [](const Item& a, const Item& b) { return std::get<3>(b) < std::get<3>(a); });
      s.cluster_spans.clear();
      usize survivors = 0;
      usize last_survivor = 0;
      for (auto it = first; it != past; ++it) {
        const auto& [t, at, end_at, idx] = *it;
        (void)t;
        if (!s.cluster_spans.covers(at, end_at)) {
          s.cluster_spans.add(at, end_at, s.scratch);
          ++survivors;
          last_survivor = idx;
        } else {
          state[idx] = 0;
          --kept_count;
        }
      }
      if (survivors >= 2) {
        for (auto it = first; it != past; ++it) {
          const usize idx = std::get<3>(*it);
          if (state[idx] != 0) state[idx] = 2;
        }
        any_clustered = true;
      } else if (survivors == 1) {
        // Only one copy survived in this component: disjoint in pass 2.
        state[last_survivor] = 1;
      }
    }
    start = end;
  }

  if (kept_count == 0) return {};
  if (!any_clustered) {
    std::vector<usize> only;
    only.reserve(kept_count);
    for (usize i = 0; i < n; ++i)
      if (state[i] != 0) only.push_back(i);
    return {std::move(only)};
  }

  // General pass 2: only clustered copies (`state == 2`) touch `run_map`.
  // Generation tagging avoids freeing the spans on every run split.
  auto& run_map = s.run_map;
  auto bump = [&] {
    ++s.gen_ctr;
    if (s.gen_ctr == 0) {
      run_map.clear();
      s.gen_ctr = 1;
    }
  };
  bump();
  u32 cur_gen = s.gen_ctr;
  std::vector<std::vector<usize>> runs;
  for (usize i = 0; i < n; ++i) {
    const u8 st = state[i];
    if (st == 0) continue;
    if (st == 1) {
      if (runs.empty()) runs.emplace_back();
      runs.back().push_back(i);
      continue;
    }
    const CopyAt& c = copies[i];
    const u64 end_at = c.at + c.len;
    bool conflict = runs.empty();
    if (!conflict) {
      const auto found = run_map.find(c.to);
      conflict = found != run_map.end() && found->second.gen_id == cur_gen && found->second.spans.meets(c.at, end_at);
    }
    if (conflict) {
      runs.emplace_back();
      bump();
      cur_gen = s.gen_ctr;
    }
    GenSpans& entry = run_map[c.to];
    if (entry.gen_id != cur_gen) {
      entry.spans.clear();
      entry.gen_id = cur_gen;
    }
    entry.spans.add(c.at, end_at, s.scratch);
    runs.back().push_back(i);
  }
  if (run_map.bucket_count() * sizeof(std::pair<usize, GenSpans>) > kKeepBytes) {
    run_map.clear();
    run_map.rehash(0);
  }
  return runs;
}

}  // namespace larp::gpu::host
