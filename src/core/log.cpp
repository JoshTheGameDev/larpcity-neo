#include "larp/core/log.h"

#include "larp/core/log_ring.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>

namespace larp {

namespace {

constexpr u16 kNoRefill = 0xFFFF;

struct Record {
  LogSite* site;
  u64 time_ns;
  u32 thread;
  u32 suppressed;  // calls the site dropped before this one
  u8 nargs;
  u16 message_bytes;  // zero uses the site's static message
  LogArg args[kMaxArgs];
  char text[kMaxQueuedText];  // one message or kMaxText bytes per argument
};

// Bounded MPSC queue after Dmitry Vyukov's bounded MPMC design: each cell
// carries a sequence number; producers claim with a CAS on the tail.
struct Cell {
  std::atomic<u64> seq;
  Record rec;
};

struct State {
  LogOptions opt;
  std::unique_ptr<Cell[]> cells;
  u64 mask = 0;
  alignas(64) std::atomic<u64> tail{0};
  alignas(64) u64 head = 0;  // writer only
  alignas(64) std::atomic<u32> pending{0};  // wake word for the writer
  std::atomic<u64> written{0}, dropped{0}, suppressed{0};
  std::atomic<u64> consumed{0};
  std::atomic<bool> stop{false};
  std::thread writer;
  FILE* file = nullptr;
};

std::atomic<State*> g_state{nullptr};

// The last lines written, for crash reports (log_ring.h): every line goes
// in where it is written out, with no lock and no allocation.
constinit LogRing g_ring;

const char* level_name(Level l) noexcept {
  switch (l) {
    case Level::Error:
      return "ERROR";
    case Level::Warn:
      return "WARN";
    case Level::Info:
      return "INFO";
    case Level::Debug:
      return "DEBUG";
    case Level::Trace:
      return "TRACE";
  }
  return "?";
}

// The wall clock's time of a monotonic `time_ns`, as the Rust's log prints
// it (tracing-subscriber's default: RFC 3339 in UTC, microseconds, `Z`).
// The two clocks are read together once; lines keep the order of their
// monotonic times.
std::string stamp(u64 time_ns) {
  static const i64 kOffsetNs = [] {
    const i64 wall = std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    return wall - static_cast<i64>(thread::now_ns());
  }();
  const i64 ns = static_cast<i64>(time_ns) + kOffsetNs;
  const i64 us = ns / 1000;
  i64 secs = us / 1'000'000;
  i64 micros = us % 1'000'000;
  if (micros < 0) {
    micros += 1'000'000;
    --secs;
  }
  i64 days = secs / 86400;
  i64 of_day = secs % 86400;
  if (of_day < 0) {
    of_day += 86400;
    --days;
  }
  // Days since 1970-01-01 to a civil date (Howard Hinnant's algorithm).
  const i64 z = days + 719468;
  const i64 era = (z >= 0 ? z : z - 146096) / 146097;
  const i64 doe = z - era * 146097;
  const i64 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const i64 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const i64 mp = (5 * doy + 2) / 153;
  const i64 day = doy - (153 * mp + 2) / 5 + 1;
  const i64 month = mp < 10 ? mp + 3 : mp - 9;
  const i64 year = yoe + era * 400 + (month <= 2 ? 1 : 0);
  return std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:06}Z", year, month, day, of_day / 3600,
                     of_day / 60 % 60, of_day % 60, micros);
}

// The start of a text line, as the Rust's: the time, the level right-aligned
// in five columns, the module and a colon (`...Z  INFO larp_gpu::host: `).
// No thread id: the Rust prints none.
std::string line_head(u64 time_ns, Level level, std::string_view module) {
  return std::format("{} {:>5} {}: ", stamp(time_ns), level_name(level), module);
}

void append_escaped_json(std::string& out, std::string_view s) {
  for (char c : s) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      default:
        if (static_cast<unsigned char>(c) < 0x20)
          out += std::format("\\u{:04x}", static_cast<unsigned>(c));
        else
          out += c;
    }
  }
}

void format_value(std::string& out, const LogArg& a, bool json) {
  switch (a.tag) {
    case ArgTag::I64:
      out += std::to_string(static_cast<i64>(a.bits));
      break;
    case ArgTag::U64:
      out += std::to_string(a.bits);
      break;
    case ArgTag::F64: {
      double d;
      std::memcpy(&d, &a.bits, sizeof d);
      out += std::format("{}", d);
      break;
    }
    case ArgTag::Bool:
      out += a.bits ? "true" : "false";
      break;
    case ArgTag::Hex:
      out += json ? std::format("\"0x{:x}\"", a.bits) : std::format("0x{:x}", a.bits);
      break;
    case ArgTag::Text:
      if (json) {
        out += '"';
        append_escaped_json(out, a.text);
        out += '"';
      } else {
        const bool quote = a.text.find(' ') != std::string_view::npos || a.text.empty();
        if (quote) out += '"';
        out += a.text;
        if (quote) out += '"';
      }
      break;
    case ArgTag::None:
      out += json ? "null" : "-";
      break;
  }
}

std::string format_record(const Record& r, bool json) {
  const LogSite& s = *r.site;
  const std::string_view message = r.message_bytes ? std::string_view(r.text, r.message_bytes) : s.message;
  const double secs = static_cast<double>(r.time_ns) / 1e9;
  std::string out;
  out.reserve(160);
  if (json) {
    out += std::format(R"({{"t":{:.6f},"level":"{}","module":"{}","thread":{},"msg":")", secs, level_name(s.level),
                       s.module, r.thread);
    append_escaped_json(out, message);
    out += '"';
    for (u8 i = 0; i < r.nargs; ++i) {
      out += ",\"";
      out += r.args[i].name;
      out += "\":";
      format_value(out, r.args[i], true);
    }
    if (r.suppressed) out += std::format(",\"suppressed\":{}", r.suppressed);
    out += "}\n";
  } else {
    out += line_head(r.time_ns, s.level, s.module);
    out += message;
    for (u8 i = 0; i < r.nargs; ++i) {
      out += ' ';
      out += r.args[i].name;
      out += '=';
      format_value(out, r.args[i], false);
    }
    if (r.suppressed) out += std::format(" (suppressed {} since last)", r.suppressed);
    out += '\n';
  }
  return out;
}

// Consumes what is ready; returns how many records it wrote.
usize drain(State& st) {
  usize n = 0;
  for (;;) {
    Cell& c = st.cells[st.head & st.mask];
    const u64 seq = c.seq.load(std::memory_order_acquire);
    if (seq != st.head + 1) break;  // not yet published
    const std::string line = format_record(c.rec, st.opt.json);
    c.seq.store(st.head + st.mask + 1, std::memory_order_release);  // cell free for the next lap
    ++st.head;
    if (st.file) std::fwrite(line.data(), 1, line.size(), st.file);
    if (st.opt.echo_stderr) std::fwrite(line.data(), 1, line.size(), stderr);
    g_ring.note(line);
    st.written.fetch_add(1, std::memory_order_relaxed);
    ++n;
  }
  if (n) {
    if (st.file) std::fflush(st.file);
    st.consumed.store(st.head, std::memory_order_release);
    thread::wake_all(st.pending);
  }
  return n;
}

void writer_main(State* st) {
  thread::set_name("larp log");
  while (!st->stop.load(std::memory_order_acquire)) {
    if (drain(*st) == 0) {
      const u32 seen = st->pending.load(std::memory_order_acquire);
      if (drain(*st) == 0) thread::wait_on(st->pending, seen, 50);
    }
  }
  drain(*st);
}

}  // namespace

void log_init(const LogOptions& options) noexcept {
  if (g_state.load()) return;
  auto* st = new State;
  st->opt = options;
  usize cap = 64;
  while (cap < options.queue_records) cap <<= 1;
  st->cells = std::make_unique<Cell[]>(cap);
  for (usize i = 0; i < cap; ++i) st->cells[i].seq.store(i, std::memory_order_relaxed);
  st->mask = cap - 1;
  if (!options.file.empty()) st->file = _wfopen(options.file.c_str(), L"ab");
  st->writer = std::thread(writer_main, st);
  g_state.store(st, std::memory_order_release);
}

void log_flush() noexcept {
  State* st = g_state.load(std::memory_order_acquire);
  if (!st) return;
  const u64 target = st->tail.load(std::memory_order_acquire);
  for (int spins = 0; st->consumed.load(std::memory_order_acquire) < target && spins < 2000; ++spins) {
    st->pending.fetch_add(1, std::memory_order_release);
    thread::wake_one(st->pending);
    thread::wait_on(st->pending, st->pending.load(), 1);
  }
}

void log_shutdown() noexcept {
  State* st = g_state.exchange(nullptr, std::memory_order_acq_rel);
  if (!st) return;
  st->stop.store(true, std::memory_order_release);
  st->pending.fetch_add(1);
  thread::wake_all(st->pending);
  st->writer.join();
  if (st->file) std::fclose(st->file);
  delete st;
}

Level log_cap() noexcept {
  State* st = g_state.load(std::memory_order_acquire);
  return st ? st->opt.cap : Level::Info;
}

void log_text(Level level, std::string_view module, std::string_view text) noexcept {
  State* st = g_state.load(std::memory_order_acquire);
  if (level > (st ? st->opt.cap : Level::Info)) return;
  const u64 time_ns = thread::now_ns();
  const double secs = static_cast<double>(time_ns) / 1e9;
  const u32 id = thread::current_id();
  std::string line;
  if (st && st->opt.json) {
    line = std::format(R"({{"t":{:.6f},"level":"{}","module":")", secs, level_name(level));
    append_escaped_json(line, module);
    line += std::format(R"(","thread":{},"msg":")", id);
    append_escaped_json(line, text);
    line += "\"}\n";
  } else {
    line = line_head(time_ns, level, module);
    line += text;
    line += '\n';
  }
  if (!st) {
    std::fwrite(line.data(), 1, line.size(), stderr);
    g_ring.note(line);
    return;
  }
  // One fwrite per line: the C runtime locks the stream for each call, so a
  // line never mixes with one the writer thread writes.
  if (st->file) {
    std::fwrite(line.data(), 1, line.size(), st->file);
    std::fflush(st->file);
  }
  if (st->opt.echo_stderr) std::fwrite(line.data(), 1, line.size(), stderr);
  g_ring.note(line);
  st->written.fetch_add(1, std::memory_order_relaxed);
}

bool log_pass(LogSite& s) noexcept {
  State* st = g_state.load(std::memory_order_acquire);
  const Level cap = st ? st->opt.cap : Level::Info;
  if (s.level > cap) return false;
  if (s.per_second == 0) return true;
  i32 t = s.tokens.load(std::memory_order_relaxed);
  if (t == -1) {  // first use: full bucket
    i32 expect = -1;
    s.tokens.compare_exchange_strong(expect, s.burst, std::memory_order_relaxed);
    s.refill_ns.store(thread::now_ns(), std::memory_order_relaxed);
    t = s.tokens.load(std::memory_order_relaxed);
  }
  for (;;) {
    if (t > 0) {
      // Take a token only from a positive count: decrementing below zero
      // would show -1, the "not yet initialised" sentinel, to another
      // producer and let it refill an exhausted bucket.
      if (s.tokens.compare_exchange_weak(t, t - 1, std::memory_order_relaxed)) return true;
      continue;  // t holds the current count after a failed exchange
    }
    if (s.per_second == kNoRefill) {
      s.suppressed.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    // Refill whole tokens for the time elapsed; one thread wins the CAS.
    const u64 now = thread::now_ns();
    const u64 last = s.refill_ns.load(std::memory_order_relaxed);
    const u64 per = 1'000'000'000ULL / s.per_second;
    const u64 gained = (now - last) / per;
    if (gained == 0) {
      s.suppressed.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    u64 expect = last;
    if (s.refill_ns.compare_exchange_strong(expect, last + gained * per, std::memory_order_relaxed)) {
      const i32 add = static_cast<i32>(gained > s.burst ? s.burst : gained);
      s.tokens.fetch_add(add, std::memory_order_relaxed);
    }
    t = s.tokens.load(std::memory_order_relaxed);
  }
}

namespace {

// The same reservation and publication for both record forms. A message
// and structured arguments never share a slot's text storage.
void queue_record(State* st, LogSite& s, u32 sup, std::span<const LogArg> args, std::string_view message) noexcept {
  if (sup) st->suppressed.fetch_add(sup, std::memory_order_relaxed);
  u64 pos = st->tail.load(std::memory_order_relaxed);
  Cell* c;
  for (;;) {
    c = &st->cells[pos & st->mask];
    const u64 seq = c->seq.load(std::memory_order_acquire);
    const i64 dif = static_cast<i64>(seq) - static_cast<i64>(pos);
    if (dif == 0) {
      if (st->tail.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) break;
    } else if (dif < 0) {
      st->dropped.fetch_add(1, std::memory_order_relaxed);  // full: drop, never block
      return;
    } else {
      pos = st->tail.load(std::memory_order_relaxed);
    }
  }
  Record& r = c->rec;
  r.site = &s;
  r.time_ns = thread::now_ns();
  r.thread = thread::current_id();
  r.suppressed = sup;
  r.nargs = 0;
  r.message_bytes = static_cast<u16>(message.size());
  if (!message.empty()) std::memcpy(r.text, message.data(), message.size());
  for (const LogArg& a : args) {
    if (r.nargs == kMaxArgs) break;
    LogArg& d = r.args[r.nargs];
    d = a;
    if (a.tag == ArgTag::Text) {
      const usize n = a.text.size() < kMaxText ? a.text.size() : kMaxText;
      char* const dest = r.text + r.nargs * kMaxText;
      std::memcpy(dest, a.text.data(), n);
      d.text = std::string_view(dest, n);
    }
    ++r.nargs;
  }
  c->seq.store(pos + 1, std::memory_order_release);
  st->pending.fetch_add(1, std::memory_order_release);
  thread::wake_one(st->pending);
}

}  // namespace

void log_emit(LogSite& s, std::span<const LogArg> args) noexcept {
  const u32 sup = s.suppressed.exchange(0, std::memory_order_relaxed);
  State* st = g_state.load(std::memory_order_acquire);
  if (!st) {
    // Before init (or after shutdown): straight to stderr, synchronously.
    Record r{&s, thread::now_ns(), thread::current_id(), sup, 0, 0, {}, {}};
    for (const LogArg& a : args.first(args.size() < kMaxArgs ? args.size() : kMaxArgs)) r.args[r.nargs++] = a;
    const std::string line = format_record(r, false);
    std::fwrite(line.data(), 1, line.size(), stderr);
    g_ring.note(line);
    return;
  }
  queue_record(st, s, sup, args, {});
}

void log_queued_text(LogSite& site, std::string_view text) noexcept {
  State* st = g_state.load(std::memory_order_acquire);
  if (!st || site.level > st->opt.cap) return;
  constexpr std::string_view too_long = "[queued log message too long]";
  static_assert(too_long.size() <= kMaxQueuedText && kMaxQueuedText <= 0xffff);
  if (text.size() > kMaxQueuedText) text = too_long;
  queue_record(st, site, 0, {}, text);
}

LogStats log_stats() noexcept {
  State* st = g_state.load(std::memory_order_acquire);
  if (!st) return {};
  return {st->written.load(), st->dropped.load(), st->suppressed.load()};
}

usize log_tail(std::span<char> out) noexcept {
  if (out.empty()) return 0;
  // Whole lines from the ring, the newest last; what does not fit is cut
  // from the front.
  usize total = 0;
  g_ring.read([&](u64, std::string_view line) { total += line.size() + 1; });
  usize skip = total > out.size() ? total - out.size() : 0;
  usize copied = 0;
  g_ring.read([&](u64, std::string_view line) {
    for (usize i = 0; i <= line.size(); ++i) {
      if (skip != 0) {
        --skip;
        continue;
      }
      if (copied < out.size()) out[copied++] = i < line.size() ? line[i] : '\n';
    }
  });
  return copied;
}

LogRing& log_ring() noexcept { return g_ring; }

}  // namespace larp
