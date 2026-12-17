#include "larp/gpu/cardmem.h"

#include <atomic>
#include <chrono>
#include <format>
#include <mutex>

#include "env_win.h"
#include "larp/core/log.h"
#include "larp/gpu/frame.h"
#include "larp/gpu/mips.h"
#include "larp/gpu/neo_advisor.h"
#include "larp/gpu/neo_card.h"
#include "larp/gpu/system_pressure.h"
#include "larp/gpu/texheap.h"

namespace larp::gpu::cardmem {
namespace {

constexpr std::string_view kModule = "larp_gpu::cardmem";

CardmemHooks g_hooks;

// The budget the launch asked for, in bytes; 0: the system's.
std::atomic<u64> g_asked{0};

// How long figures are held when no frame begins (a load).
constexpr std::chrono::milliseconds kHeld{50};

// The last look at the system: the frame and the time of it, what it gave,
// and the bytes of the streamed textures' heaps then.
struct Look {
  u64 frame = 0;
  std::optional<std::chrono::steady_clock::time_point> at;
  std::optional<Figures> figures;
  std::array<u64, 2> streamed{};  // heap and allocated bytes at the same look
  u64 placed_since = 0;
};
std::mutex g_look_lock;
Look g_look;
detail::SystemPressure g_pressure;  // protected by g_look_lock, separate from copied Look

std::atomic<u64> g_count[kCounts];

// The texture detail the player asked for, and whether the title's band
// choice is the layer's.
std::atomic<u64> g_texture_drop{0};
std::atomic<bool> g_texture_drop_placed{false};
// The most levels ask_texture_drop takes: the bands are four, and the
// coarsest stays.
constexpr u32 kMostTextureDrop = 2;

// The alias pool's sharing by the first figures there are, then for the run:
// 0 not chosen, 1 no, 2 yes.
std::atomic<u8> g_by_budget{0};

// The figures of this frame and the streamed textures' heaps' bytes at the
// look that gave them; the system is asked at the first call of a frame (and
// after kHeld where none begins).
// The caller holds g_look_lock, including while charging an approved placement.
const Look& look_locked() {
  const u64 frame = frame::current();
  Look& l = g_look;
  if (l.at && l.frame == frame && std::chrono::steady_clock::now() - *l.at < kHeld) return l;
  const u64 asked = g_asked.load(std::memory_order_relaxed);
  l.figures.reset();
  if (std::array<u64, 4> v{}; g_hooks.host_video_memory != nullptr && g_hooks.host_video_memory(&v))
    l.figures = detail::figures_of(v[0], v[1], asked);
  if (l.figures) {
    // LarpCity Neo: the reservation (LARP_NEO_CARD_RESERVE, common/0002) and the advisor's line (common/0003).
    neo::card::looked(l.figures->system, l.figures->target());
    neo::advisor::looked(l.figures->system, l.figures->used);
  }
  l.streamed = texheap::bytes().value_or(std::array<u64, 2>{});
  l.placed_since = 0;
  l.frame = frame;
  l.at = std::chrono::steady_clock::now();
  g_pressure.observe(l.figures);
  add(kLooks, 1);
  if (l.figures && l.figures->used > l.figures->target()) add(kLooksOver, 1);
  return l;
}

bool initialized() { return g_hooks.host_initialized && g_hooks.host_initialized(); }

Look look() {
  // Before the look is kept, a later caller with a host gets its own.
  if (!initialized()) return {};
  const std::lock_guard lock(g_look_lock);
  return look_locked();
}

Figures with_streamed(const Figures& f, u64 before, u64 live_used = 0) {
  const auto heaps = texheap::bytes();
  return detail::with_heap_growth(f, before, heaps ? (*heaps)[0] : before, live_used);
}

// Copies and optional whole geometry share one allowance. A new sample must
// neither lose an approval nor charge it against a different budget.
bool charge_locked(Figures f, u64 bytes, u64 live_used = 0) {
  // Skip the allocator query when the sample alone rules this out.
  if (!detail::may_place_by(f, g_look.placed_since, bytes)) return false;
  f = with_streamed(f, g_look.streamed[0], live_used);
  if (!detail::may_place_by(f, g_look.placed_since, bytes)) return false;
  g_look.placed_since += bytes;
  return true;
}

constexpr u64 mb(u64 b) noexcept { return b >> 20; }

}  // namespace

void set_cardmem_hooks(const CardmemHooks& hooks) noexcept { g_hooks = hooks; }
const CardmemHooks& cardmem_hooks() noexcept { return g_hooks; }

void ask(std::optional<u64> budget) {
  g_asked.store(budget.value_or(0), std::memory_order_relaxed);
  if (budget)
    log_text(Level::Info, kModule,
             std::format("card memory: budget {} MB (--card-budget); the lower of it and the system's holds",
                         *budget >> 20));
}

std::optional<Figures> figures() { return look().figures; }

std::optional<std::array<u64, 2>> sampled_streamed_bytes() {
  // Never wait for a placement or refresh the allocator's DXGI budget for a log line.
  const std::unique_lock lock(g_look_lock, std::try_to_lock);
  if (!lock || !g_look.at || std::chrono::steady_clock::now() - *g_look.at >= std::chrono::seconds(1))
    return std::nullopt;
  return g_look.streamed;
}

void ask_texture_drop(u32 levels) {
  levels = levels < kMostTextureDrop ? levels : kMostTextureDrop;
  if (g_texture_drop.exchange(levels, std::memory_order_relaxed) != levels)
    log_text(Level::Info, kModule,
             std::format("card memory: streamed textures {} levels below the title's choice", levels));
}

u32 texture_drop() noexcept { return static_cast<u32>(g_texture_drop.load(std::memory_order_relaxed)); }

void texture_drop_placed() noexcept { g_texture_drop_placed.store(true, std::memory_order_relaxed); }

std::string texture_drop_status() {
  if (g_texture_drop_placed.load(std::memory_order_relaxed)) return {};
  constexpr std::string_view kKey = "status.texture_drop_inactive";
  return std::string(g_hooks.i18n_text != nullptr ? g_hooks.i18n_text(kKey) : kKey);
}

bool may_grow(u64 bytes) {
  const Look l = look();
  if (!l.figures) return true;
  return detail::may_grow_by(with_streamed(*l.figures, l.streamed[0]), l.placed_since, bytes);
}

bool may_place(u64 bytes) {
  if (!initialized()) return true;
  const std::lock_guard lock(g_look_lock);
  const auto& f = look_locked().figures;
  return !f || charge_locked(*f, bytes);
}

bool reserve_geometry(u64 dedicated, u64 bytes) {
  if (!detail::geometry_whole_fits(dedicated) || !bytes || !initialized()) return false;

  // A frame's look can be held for 50 ms while loading. Check the actual
  // local budget again for this large allocation. Keep the tighter limit
  // and account for approved copies the driver might not yet report.
  const std::lock_guard lock(g_look_lock);
  std::array<u64, 4> live{};
  const auto& f = look_locked().figures;
  if (!f || !g_hooks.host_video_memory || !g_hooks.host_video_memory(&live)) return false;
  Figures check = *f;
  if (live[0] < check.budget) check.budget = live[0];
  if (dedicated < check.budget) check.budget = dedicated;
  // Prefer double counting a recent placement to spending its bytes twice.
  return charge_locked(check, bytes, live[1]);
}

bool share_pool() {
  static const std::optional<bool> asked = [] {
    const std::optional<std::string> v = env::var(L"LARP_ALIAS_SHARE");
    if (v && *v == "1") return std::optional<bool>(true);
    if (v && *v == "0") return std::optional<bool>(false);
    return std::optional<bool>();
  }();
  if (asked) return *asked;
  // By the first figures there are, and then for the run: the budget moves
  // while the title runs, and a pool laid out is not taken apart.
  if (const u8 chosen = g_by_budget.load(std::memory_order_acquire); chosen != 0) return chosen == 2;
  const std::optional<Figures> f = figures();
  if (!f) return false;
  u8 none = 0;
  const u8 mine = f->budget < detail::kShareUnder ? 2 : 1;
  if (g_by_budget.compare_exchange_strong(none, mine, std::memory_order_acq_rel)) return mine == 2;
  return none == 2;
}

void add(usize what, u64 n) noexcept { g_count[what].fetch_add(n, std::memory_order_relaxed); }

namespace detail {

std::string line_text(const std::optional<Figures>& figures, const hostmem::Account& a, u64 kept,
                      const std::optional<std::array<u64, 3>>& blocks, const std::array<u64, kCounts>& c) {
  using hostmem::Place;
  if (!figures) return "; the card's budget: the system reports no figures, so nothing is bounded";
  const Figures& f = *figures;
  std::array<u64, kClasses> by{};
  for (const auto& [pool, bytes] : a.largest(Place::Card)) by[static_cast<usize>(class_of(pool))] += bytes;
  // The kept textures are the streamed pool's cache; the heaps' free space
  // is nobody's.
  const usize demand = static_cast<usize>(Class::TitleDemand);
  kept = kept < by[demand] ? kept : by[demand];
  by[demand] -= kept;
  by[static_cast<usize>(Class::Cache)] += kept + a.free[static_cast<usize>(Place::Card)];
  u64 named = 0;
  for (const u64 b : by) named += b;
  by[static_cast<usize>(Class::Required)] += f.used > named ? f.used - named : 0;
  std::string classes;
  for (usize i = 0; i < kClasses; ++i) {
    if (i != 0) classes += ", ";
    classes += std::format("{} {}", kClassNames[i], mb(by[i]));
  }
  std::string heaps;
  if (blocks) {
    const auto& [count, pooled, all] = *blocks;
    if (pooled != count * texheap::kBlock) {
      heaps = std::format("; the streamed textures' heaps: {} totaling {} MB, {} MB in heaps of one texture", count,
                          mb(pooled), mb(all > pooled ? all - pooled : 0));
    } else {
      heaps = std::format("; the streamed textures' heaps: {} of {} MB, {} MB in heaps of one texture", count,
                          mb(texheap::kBlock), mb(all > pooled ? all - pooled : 0));
    }
  }
  const u64 target = f.target();
  return std::format(
      "; the card's budget: target {} of a budget of {}{}, the use {} it by {}; by class: {} (what no pool names is "
      "with the required){}; since the last line: {} of {} looks over the target, {} kept textures dropped for it "
      "({} MB), {} textures placed in a heap made past it, {} given a heap of their own; of {} streamed textures "
      "placed {} on 4 KiB, {} MB less than at 64 KiB",
      mb(target), mb(f.budget), f.budget < f.system ? " (--card-budget)" : "", f.used > target ? "over" : "under",
      mb(f.used > target ? f.used - target : target - f.used), classes, heaps, c[kLooksOver], c[kLooks],
      c[kKeptDropped], mb(c[kKeptDroppedBytes]), c[kPastTarget], c[kOwnHeap], c[kPlaced], c[kPlacedSmall],
      mb(c[kPlacedSmallSaved]));
}

std::optional<SystemPressure> sampled_pressure() {
  const std::unique_lock lock(g_look_lock, std::try_to_lock);
  if (!lock) return std::nullopt;
  return g_pressure;
}

void reset() {
  {
    const std::lock_guard lock(g_look_lock);
    g_look = Look{};
    g_pressure = {};
  }
  g_by_budget.store(0, std::memory_order_release);
}

}  // namespace detail

std::string line(const hostmem::Account& a, u64 kept) {
  std::array<u64, kCounts> c{};
  for (usize i = 0; i < kCounts; ++i) c[i] = g_count[i].exchange(0, std::memory_order_relaxed);
  return detail::line_text(figures(), a, kept, texheap::blocks(), c);
}

void install() {
  mips::MipsHooks m = mips::mips_hooks();
  m.cardmem_figures = [](mips::CardFigures* out) {
    const std::optional<Figures> f = figures();
    if (!f) return false;
    *out = mips::CardFigures{f->used, f->target(), f->reserve()};
    return true;
  };
  m.cardmem_kept_dropped = [](u64 bytes) {
    add(kKeptDropped, 1);
    add(kKeptDroppedBytes, bytes);
  };
  mips::set_mips_hooks(m);
}

}  // namespace larp::gpu::cardmem
