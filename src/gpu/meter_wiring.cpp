// host.rs's copy_line (1047-1080; gpu-host-g10). See meter_wiring.h.
#include "larp/gpu/meter_wiring.h"

#include <cmath>
#include <format>

#include "larp/core/log.h"
#include "larp/gpu/cardzones.h"
#include "larp/gpu/copy_same.h"
#include "larp/gpu/host_lists.h"
#include "larp/gpu/perf_flags.h"
#include "larp/gpu/scatter.h"

namespace larp::gpu::host {

namespace {

CopyLineCalls g_calls = real_copy_line_calls();

// Rust's {:.N} of an f64: NaN as "NaN", the infinities as "inf"/"-inf".
std::string fixed(f64 x, int digits) {
  if (std::isnan(x)) return "NaN";
  if (std::isinf(x)) return x > 0 ? "inf" : "-inf";
  return std::format("{:.{}f}", x, digits);
}

}  // namespace

void set_copy_line_calls(const CopyLineCalls& calls) noexcept { g_calls = calls; }
const CopyLineCalls& copy_line_calls() noexcept { return g_calls; }

CopyLineCalls real_copy_line_calls() noexcept {
  CopyLineCalls c;
  c.times = [] { return cardzones::times(); };
  c.say = [](bool info, const std::string& text) {
    log_text(info ? Level::Info : Level::Debug, "larp_gpu::host", text);
  };
  return c;
}

void copy_line(f64 frames) {
  ListPools& p = list_pools();
  std::array<u64, 2 * kCopyClasses + 2> c{};
  for (usize i = 0; i < c.size(); ++i) c[i] = p.copy_counts[i].exchange(0, std::memory_order_relaxed);
  const std::array<u64, 2> waits{p.copy_waits[0].exchange(0, std::memory_order_relaxed),
                                 p.copy_waits[1].exchange(0, std::memory_order_relaxed)};
  const bool same_on = perf_flags::copy_same();
  copy_same::Counts same{};
  if (same_on) {
    const u64 frame_count = frames >= 1.0 ? static_cast<u64>(frames + 0.5) : u64{1};
    same = copy_same::advance(frame_count);
  }
  bool all_zero = waits[0] == 0 && waits[1] == 0;
  for (const u64 v : c) all_zero = all_zero && v == 0;
  if (same_on) {
    for (usize i = 0; i < copy_same::kClasses; ++i) {
      all_zero = all_zero && same.copies[i] == 0 && same.bytes[i] == 0 && same.watched_copies[i] == 0 &&
                 same.watched_bytes[i] == 0 && same.same_copies[i] == 0 && same.same_bytes[i] == 0;
    }
  }
  if (all_zero) return;
  const auto n = [&](u64 v) { return static_cast<f64>(v) / frames; };
  const auto mb = [&](u64 v) { return static_cast<f64>(v) / 1e6 / frames; };
  const auto cls = [&](CopyClass k) {
    const usize i = 2 * static_cast<usize>(k);
    return std::pair<f64, f64>{n(c[i]), mb(c[i + 1])};
  };
  const auto h = cls(CopyClass::Heap);
  const auto o = cls(CopyClass::Object);
  const auto t = cls(CopyClass::Taken);
  const auto w = cls(CopyClass::Pieces);
  std::string text = std::format(
      "the copy queue per frame: copies sent (MB) of the fed graphics heap {} ({}), of buffer objects {} ({}), of "
      "taken buffers {} ({}), of pieces {} ({}); {} lists, {} fence signals; host submissions put behind it {}, of "
      "them {} it had not reached",
      fixed(h.first, 1), fixed(h.second, 2), fixed(o.first, 1), fixed(o.second, 2), fixed(t.first, 1),
      fixed(t.second, 2), fixed(w.first, 1), fixed(w.second, 2), fixed(n(c[kCopyListCount]), 1),
      fixed(n(c[kCopySignalCount]), 1), fixed(n(waits[0]), 1), fixed(n(waits[1]), 1));
  if (scatter::enabled()) {
    const auto records = p.scatter_records.exchange(0, std::memory_order_relaxed);
    const auto lists = p.scatter_lists.exchange(0, std::memory_order_relaxed);
    text += std::format("; compute scatter {} heap ranges in {} lists per frame", fixed(n(records), 1), fixed(n(lists), 1));
  }
  if (g_calls.say == nullptr) return;
  const bool info = g_calls.times != nullptr && g_calls.times();
  g_calls.say(info, text);
  if (!same_on) return;
  const auto per = [&](f64 v) { return v / frames; };
  const auto per_mb = [&](f64 v) { return v / 1e6 / frames; };
  const auto estimates = [&](usize i) {
    const f64 wc = static_cast<f64>(same.watched_copies[i]);
    const f64 wb = static_cast<f64>(same.watched_bytes[i]);
    const f64 sc = wc > 0.0 ? static_cast<f64>(same.same_copies[i]) * static_cast<f64>(same.copies[i]) / wc : 0.0;
    const f64 sb = wb > 0.0 ? static_cast<f64>(same.same_bytes[i]) * static_cast<f64>(same.bytes[i]) / wb : 0.0;
    return std::pair<f64, f64>{sc, sb};
  };
  u64 copies = 0, bytes = 0, watched_copies = 0, watched_same = 0;
  f64 same_copies = 0.0, same_bytes = 0.0;
  for (usize i = 0; i < copy_same::kClasses; ++i) {
    copies += same.copies[i];
    bytes += same.bytes[i];
    watched_copies += same.watched_copies[i];
    watched_same += same.same_copies[i];
    const auto [sc, sb] = estimates(i);
    same_copies += sc;
    same_bytes += sb;
  }
  const auto kind = [&](CopyClass k) {
    const usize i = static_cast<usize>(k);
    const auto [sc, sb] = estimates(i);
    return std::format("{} ({} MB, {} repeated at identical range {} MB)", fixed(n(same.copies[i]), 1),
                       fixed(mb(same.bytes[i]), 2), fixed(per(sc), 1), fixed(per_mb(sb), 2));
  };
  const std::string same_text = std::format(
      "the copy queue per frame (LARP_COPY_SAME): {} pieces ({} MB), of them about {} ({} MB) repeated payload at "
      "identical range (watched 1 in {} destinations: {} of {} pieces); by kind: fed heap {}, buffer objects {}, "
      "taken buffers {}, pieces {}",
      fixed(n(copies), 1), fixed(mb(bytes), 2), fixed(per(same_copies), 1), fixed(per_mb(same_bytes), 2),
      copy_same::every(), fixed(n(watched_same), 1), fixed(n(watched_copies), 1), kind(CopyClass::Heap),
      kind(CopyClass::Object), kind(CopyClass::Taken), kind(CopyClass::Pieces));
  g_calls.say(info, same_text);
}

}  // namespace larp::gpu::host
