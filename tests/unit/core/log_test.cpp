#include <atomic>
#include <cstdio>
#if defined(_DEBUG)
#include <crtdbg.h>
#endif
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>
#include <vector>

#include "check.h"
#include "larp/core/log.h"
#include "larp/core/log_ring.h"

using namespace larp;

namespace {
std::string read_all(const Path& p) {
  std::ifstream f(p, std::ios::binary);
  std::stringstream s;
  s << f.rdbuf();
  return s.str();
}
usize count(const std::string& s, std::string_view needle) {
  usize n = 0;
  for (usize at = s.find(needle); at != std::string::npos; at = s.find(needle, at + 1)) ++n;
  return n;
}
Path fresh(const char* name) {
  const Path dir = check::work_dir();  // in the build folder (F:)
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  const Path p = dir / name;
  std::filesystem::remove(p, ec);
  return p;
}
}  // namespace

TEST(log_rate_limit_and_suppressed_count) {
  const Path p = fresh("rate.log");
  log_init({.file = p, .cap = Level::Debug, .json = false, .echo_stderr = false});
  for (int i = 0; i < 1000; ++i) LARP_LOG_RATE(Info, 3, 1, "unit", "hot site", log_arg("i", i));
  for (int i = 0; i < 5; ++i) LARP_LOG_ONCE(Warn, "unit", "once only");
  LARP_LOG(Trace, "unit", "above the cap");  // filtered
  log_flush();
  const auto stats = log_stats();
  log_shutdown();
  const std::string s = read_all(p);
  CHECK(count(s, "hot site") == 3);  // the burst, then nothing within the second
  CHECK(count(s, "once only") == 1);
  CHECK(count(s, "above the cap") == 0);
  CHECK(count(s, "i=2") == 1);
  CHECK(stats.written == 4);
}

TEST(log_rate_limit_never_overdraws_under_contention) {
  // A no-refill site with one token: no matter how producers race, only one
  // can pass in a round. Before the fix, overlapping failed decrements drove
  // the count to -1 (the uninitialised sentinel), and a later producer in
  // the same round reset the bucket to its burst and passed as well.
  LogSite site{"unit", "", Level::Info, 1, 0xFFFF};
  constexpr int kThreads = 8, kRounds = 2000;
  std::atomic<int> ready{0}, go{0}, done{0}, passed{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&] {
      for (int round = 1; round <= kRounds; ++round) {
        ready.fetch_add(1, std::memory_order_acq_rel);
        while (go.load(std::memory_order_acquire) < round) {
        }
        if (log_pass(site)) passed.fetch_add(1, std::memory_order_relaxed);
        done.fetch_add(1, std::memory_order_acq_rel);
      }
    });
  }
  int bad_rounds = 0;
  for (int round = 1; round <= kRounds; ++round) {
    site.tokens.store(1, std::memory_order_relaxed);
    site.refill_ns.store(0, std::memory_order_relaxed);
    site.suppressed.store(0, std::memory_order_relaxed);
    while (ready.load(std::memory_order_acquire) < round * kThreads) {
    }
    passed.store(0, std::memory_order_relaxed);
    go.store(round, std::memory_order_release);
    while (done.load(std::memory_order_acquire) < round * kThreads) {
    }
    if (passed.load(std::memory_order_relaxed) != 1) ++bad_rounds;
  }
  for (auto& t : threads) t.join();
  CHECK(bad_rounds == 0);
}

TEST(log_json_escapes_and_types) {
  const Path p = fresh("json.log");
  log_init({.file = p, .cap = Level::Info, .json = true, .echo_stderr = false});
  const std::string_view quoted = "say \"hi\"\n";
  const double ratio = 0.5;
  const bool ok = true;
  const i32 neg = -42;
  void* ptr = reinterpret_cast<void*>(0x1234);
  LARP_LOG(Info, "unit", "typed", LARP_KV(quoted), LARP_KV(ratio), LARP_KV(ok), LARP_KV(neg), LARP_KV(ptr));
  log_flush();
  log_shutdown();
  const std::string s = read_all(p);
  CHECK(s.find(R"("quoted":"say \"hi\"\n")") != std::string::npos);
  CHECK(s.find(R"("ratio":0.5)") != std::string::npos);
  CHECK(s.find(R"("ok":true)") != std::string::npos);
  CHECK(s.find(R"("neg":-42)") != std::string::npos);
  CHECK(s.find(R"("ptr":"0x1234")") != std::string::npos);
  CHECK(s.find(R"("level":"INFO","module":"unit")") != std::string::npos);
}

TEST(log_queued_text_preserves_audio_reports_and_reuses_slots) {
  static LogSite site{"dsp", "", Level::Info, 0, 0};
  constexpr std::string_view report =
      "audio DSP: 60 s: 12000 blocks; on the caller's thread 0.75 ms a second (longest call 110 us); "
      "on the worker 40.00 ms a second over 12000 blocks (longest 610 us), queued 120 us before starting "
      "on average (longest 2150 us); a submit waited for the worker 0 times";
  static_assert(report.size() > kMaxText && report.size() <= kMaxQueuedText);
  const Path p = fresh("queued-audio.log");
  log_init({.file = p, .echo_stderr = false, .queue_records = 64});
  log_queued_text(site, std::string(report));
  for (int i = 1; i < 64; ++i) log_queued_text(site, "filler");
  log_flush();
  // Slot zero now carries structured arguments instead of a dynamic message.
  LARP_LOG_RATE(Info, 1, 0, "unit", "structured", log_arg("a", "first"), log_arg("b", "second"),
                log_arg("c", "third"), log_arg("d", "fourth"), log_arg("e", "fifth"), log_arg("f", "sixth"));
  log_shutdown();  // drains the last message
  const std::string s = read_all(p);
  CHECK(count(s, report) == 1);
  CHECK(count(s, "dsp: filler\n") == 63);
  CHECK(count(s, "unit: structured a=first b=second c=third d=fourth e=fifth f=sixth\n") == 1);
}

TEST(log_queued_text_respects_limits_and_skips_inactive_logger) {
  static LogSite site{"unit", "", Level::Info, 0, 0};
  static LogSite filtered{"unit", "", Level::Debug, 0, 0};
  const u64 before = log_ring().noted();
  log_queued_text(site, "before startup");
  CHECK(log_ring().noted() == before);
  const Path p = fresh("queued-limits.log");
  log_init({.file = p, .cap = Level::Info, .json = true, .echo_stderr = false});
  const std::string exact(kMaxQueuedText, 'x');
  log_queued_text(filtered, "above cap");
  log_queued_text(site, "answered \"pending\" 0 times");
  log_queued_text(site, exact);
  log_queued_text(site, exact + "!");
  log_shutdown();
  log_queued_text(site, "after shutdown");
  CHECK(log_ring().noted() == before + 3);
  const std::string s = read_all(p);
  CHECK(count(s, "\n") == 3);
  CHECK(count(s, R"("msg":"answered \"pending\" 0 times")") == 1);
  CHECK(count(s, exact) == 1);
  CHECK(count(s, "[queued log message too long]") == 1);
}

TEST(log_queued_text_counts_full_queue_drops) {
  static LogSite site{"unit", "", Level::Info, 0, 0};
  log_init({.file = {}, .echo_stderr = false, .queue_records = 64});
  for (int i = 0; i < 4096; ++i) log_queued_text(site, "queued");
  log_flush();
  const auto stats = log_stats();
  log_shutdown();
  CHECK(stats.written >= 64);
  CHECK(stats.written + stats.dropped_full == 4096);
}

TEST(log_many_producers_no_loss_or_tear) {
  const Path p = fresh("mpsc.log");
  log_init({.file = p, .cap = Level::Info, .json = false, .echo_stderr = false, .queue_records = 1 << 16});
  constexpr int kThreads = 8, kEach = 2000;
  std::vector<std::thread> ts;
  for (int t = 0; t < kThreads; ++t)
    ts.emplace_back([t] {
      for (int i = 0; i < kEach; ++i) LARP_LOG_RATE(Info, 1, 0, "unit", "mp", log_arg("t", t), log_arg("i", i));
    });
  for (auto& t : ts) t.join();
  log_flush();
  const auto stats = log_stats();
  char tail[200];
  const usize n = log_tail(tail);
  log_shutdown();
  const std::string s = read_all(p);
  CHECK(stats.dropped_full + stats.written == kThreads * kEach);
  CHECK(count(s, " mp ") == stats.written);
  CHECK(stats.dropped_full == 0);  // the queue is large enough here
  // Every line complete: as many newlines as records.
  CHECK(count(s, "\n") == stats.written);
  CHECK(n > 0 && std::string_view(tail, n).find("mp") != std::string_view::npos);
}

TEST(log_full_queue_drops_not_blocks) {
  const Path p = fresh("full.log");
  log_init({.file = p, .cap = Level::Info, .json = false, .echo_stderr = false, .queue_records = 64});
  for (int i = 0; i < 100000; ++i) LARP_LOG_RATE(Info, 1, 0, "unit", "flood", log_arg("i", i));
  log_flush();
  const auto stats = log_stats();
  log_shutdown();
  CHECK(stats.written + stats.dropped_full == 100000);
  CHECK(stats.written >= 64);
}

namespace {
std::string made(char c) { return std::string(40, c) + "-end"; }
}  // namespace

// A std::string returned by a call, passed straight in: its text must be
// copied before the temporary goes (the macro emits in one full-expression).
TEST(log_temporary_string_arguments_survive) {
  const Path p = fresh("temporary.log");
  log_init({.file = p, .cap = Level::Info, .json = false, .echo_stderr = false});
  LARP_LOG(Info, "unit", "temporaries", log_arg("a", made('a')), log_arg("b", made('b')),
           log_arg("p", Path(L"F:/some/dir").string()));
  LARP_LOG(Info, "unit", "no arguments");
  log_flush();
  log_shutdown();
  const std::string s = read_all(p);
  CHECK(s.find(made('a')) != std::string::npos);
  CHECK(s.find(made('b')) != std::string::npos);
  CHECK(s.find("F:/some/dir") != std::string::npos);
  CHECK(s.find("no arguments") != std::string::npos);
}

TEST(log_fixed_arguments_keep_the_last_field_in_the_queue) {
  const Path p = fresh("fixed-args.log");
  log_init({.file = p, .cap = Level::Info, .json = false, .echo_stderr = false, .queue_records = 64});
  LARP_LOG(Info, "unit", "complete record", log_arg("n", 1), log_arg("source", made('x')),
           log_arg("loaded", 2), log_arg("compiled", 3), log_arg("total", 5), log_arg("last", made('z')));
  log_flush();
  log_shutdown();
  const std::string s = read_all(p);
  CHECK(count(s, "complete record") == 1);
  CHECK(s.find(made('x')) != std::string::npos);
  CHECK(s.find("total=5") != std::string::npos);
  CHECK(s.find(made('z')) != std::string::npos);
}

// ---- the ring of the log's last lines (log_ring.h) ----

namespace {

// A line whose every byte follows from two numbers, so a torn or mixed slot shows.
std::string ring_line(unsigned thread, unsigned i) {
  std::string line = "t" + std::to_string(thread) + " i" + std::to_string(i) + " ";
  const usize len = 40 + (thread * 31 + i * 7) % 200;
  while (line.size() < len) line += static_cast<char>('a' + (thread + i + line.size()) % 26);
  return line;
}

// Whether `line` is a whole ring_line; gives its numbers.
bool ring_line_whole(std::string_view line, unsigned& thread, unsigned& i) {
  if (std::sscanf(std::string(line).c_str(), "t%u i%u ", &thread, &i) != 2) return false;
  return line == ring_line(thread, i);
}

std::atomic<bool> g_ring_read_paused{false};
std::atomic<bool> g_ring_read_go{false};

// A reader that has seen a whole line claims the slot while it copies the
// line out, so a writer reaching that slot meanwhile lets its line go rather
// than changing the text under the reader.
TEST(log_ring_reader_claims_a_slot_while_copying) {
  static LogRing ring;
  ring.note("first");
  g_ring_read_paused.store(false);
  g_ring_read_go.store(false);
  LogRing::read_claim_for_tests = [](u64) {
    g_ring_read_paused.store(true, std::memory_order_release);
    while (!g_ring_read_go.load(std::memory_order_acquire)) std::this_thread::yield();
  };
  std::vector<std::string> got;
  std::thread reader([&] {
    ring.read([&](u64, std::string_view line) { got.emplace_back(line); });
  });
  while (!g_ring_read_paused.load(std::memory_order_acquire)) std::this_thread::yield();
  // These take numbers 1 through kLines; the last one maps back to the slot
  // the reader holds.
  for (unsigned i = 0; i < LogRing::kLines; ++i) ring.note("filler");
  g_ring_read_go.store(true, std::memory_order_release);
  reader.join();
  LogRing::read_claim_for_tests = nullptr;
  REQUIRE(got.size() == 1);
  CHECK(got[0] == "first");
}

#if defined(_DEBUG)
std::atomic<u32> g_ring_test_thread{0};
std::atomic<u64> g_ring_test_allocations{0};
int count_allocations(int kind, void*, size_t, int, long, const unsigned char*, int) {
  if ((kind == _HOOK_ALLOC || kind == _HOOK_REALLOC) && thread::current_id() == g_ring_test_thread.load())
    g_ring_test_allocations.fetch_add(1);
  return 1;
}
#endif

}  // namespace

TEST(log_ring_keeps_the_last_lines_in_order) {
  static LogRing ring;
  CHECK(ring.read([](u64, std::string_view) {}) == 0);
  ring.note("first\n");
  ring.note("second\r\n");
  ring.note("");
  std::vector<std::string> got;
  CHECK(ring.read([&](u64 number, std::string_view line) {
          CHECK(number == got.size());
          got.emplace_back(line);
        }) == 3);
  REQUIRE(got.size() == 3);
  CHECK(got[0] == "first" && got[1] == "second" && got[2].empty());

  // Past the ring's size the oldest lines go: the last kLines stay, in order.
  for (unsigned i = 3; i < 1000; ++i) ring.note(ring_line(0, i));
  CHECK(ring.noted() == 1000);
  u64 expect = 1000 - LogRing::kLines;
  CHECK(ring.read([&](u64 number, std::string_view line) {
          CHECK(number == expect);
          CHECK(line == ring_line(0, static_cast<unsigned>(number)));
          ++expect;
        }) == LogRing::kLines);
  CHECK(expect == 1000);
  // Only the newest ten.
  expect = 990;
  CHECK(ring.read([&](u64 number, std::string_view) { CHECK(number == expect++); }, 10) == 10);

  // A line longer than a slot is cut to the slot, and its neighbours are whole.
  const std::string longer(3 * LogRing::kSlotBytes, 'x');
  ring.note("before");
  ring.note(longer);
  ring.note("after");
  got.clear();
  ring.read([&](u64, std::string_view line) { got.emplace_back(line); }, 3);
  REQUIRE(got.size() == 3);
  CHECK(got[0] == "before");
  CHECK(got[1] == std::string(LogRing::kText, 'x'));
  CHECK(got[2] == "after");
  // 256 lines in 128 KiB.
  static_assert(LogRing::kLines == 256);
  static_assert(sizeof(LogRing) <= 129 * 1024);
}

namespace larp::log_ring_detail {
struct TestAccess {
  static u64 reserve(LogRing& ring) noexcept { return ring.next_.fetch_add(1, std::memory_order_relaxed); }
  static void write(LogRing& ring, u64 number, std::string_view line) noexcept { ring.write_number(number, line); }
};
}  // namespace larp::log_ring_detail

TEST(log_ring_delayed_line_does_not_overwrite_a_newer_one) {
  static LogRing ring;
  const u64 delayed = log_ring_detail::TestAccess::reserve(ring);
  // A whole ring of newer lines goes by while the first writer is off its
  // processor; the last one takes the delayed writer's slot.
  for (usize i = 0; i < LogRing::kLines; ++i) ring.note(ring_line(1, static_cast<unsigned>(i)));
  log_ring_detail::TestAccess::write(ring, delayed, "delayed");
  std::vector<std::string> got;
  const usize given = ring.read([&](u64, std::string_view line) { got.emplace_back(line); });
  CHECK(given == LogRing::kLines);
  REQUIRE(!got.empty());
  CHECK(got.back() == ring_line(1, static_cast<unsigned>(LogRing::kLines - 1)));
}

TEST(log_ring_takes_an_empty_line) {
  static LogRing ring;
  ring.note(std::string_view{});
  ring.note("after");
  std::vector<std::string> got;
  const usize given = ring.read([&](u64, std::string_view line) { got.emplace_back(line); });
  CHECK(given == 2);
  REQUIRE(got.size() == 2);
  CHECK(got[0].empty());
  CHECK(got[1] == "after");
}

TEST(log_ring_many_writers_and_a_reader) {
  static LogRing ring;
  constexpr unsigned kThreads = 8, kEach = 20000;
  std::atomic<bool> done{false};
  std::atomic<u64> read_lines{0}, torn{0};
  // A reader nearly the whole time, as a crash report on another thread would
  // be: every line it is given is a whole one, and their numbers rise. It
  // stops before the last lines: a writer that meets it copying a slot lets
  // its line go, and read() starts at the oldest line, the slot the writers
  // take next: with a reader to the end, how many of the last kLines lines
  // are let go has no bound.
  constexpr u64 kReadUntil = u64{kThreads} * kEach - 4 * LogRing::kLines;
  std::thread reader([&] {
    while (!done.load() && ring.noted() < kReadUntil) {
      u64 last = 0;
      bool any = false;
      ring.read([&](u64 number, std::string_view line) {
        unsigned t = 0, i = 0;
        if (!ring_line_whole(line, t, i) || (any && number <= last)) torn.fetch_add(1);
        last = number;
        any = true;
        read_lines.fetch_add(1);
      });
    }
  });
  std::vector<std::thread> writers;
  for (unsigned t = 0; t < kThreads; ++t)
    writers.emplace_back([t] {
      for (unsigned i = 0; i < kEach; ++i) ring.note(ring_line(t, i));
    });
  for (auto& w : writers) w.join();
  done.store(true);
  reader.join();
  CHECK(torn.load() == 0);
  CHECK(read_lines.load() > 0);
  CHECK(ring.noted() == u64{kThreads} * kEach);
  // At rest: the last kLines lines, all whole, each thread's own in its order.
  unsigned last_of[kThreads] = {};
  bool seen[kThreads] = {};
  const usize held = ring.read([&](u64, std::string_view line) {
    unsigned t = 0, i = 0;
    REQUIRE(ring_line_whole(line, t, i));
    REQUIRE(t < kThreads);
    CHECK(!seen[t] || i > last_of[t]);
    seen[t] = true;
    last_of[t] = i;
  });
  // All of them, but for a line let go where a writer was a whole ring behind.
  CHECK(held <= LogRing::kLines && held >= LogRing::kLines - 16);
}

TEST(log_ring_takes_a_line_without_the_heap) {
  static LogRing ring;
  const std::string line = "2026-12-08T21:51:32.062833Z  INFO larp_gpu::frame: frame interval: asked by the title "
                           "interval=16.667ms and some more text to make a line of ordinary length";
  constexpr unsigned kLines = 1'000'000;
#if defined(_DEBUG)
  g_ring_test_allocations.store(0);
  g_ring_test_thread.store(thread::current_id());
  const _CRT_ALLOC_HOOK before = _CrtSetAllocHook(&count_allocations);
#endif
  const u64 t0 = thread::now_ns();
  for (unsigned i = 0; i < kLines; ++i) ring.note(line);
  const u64 t1 = thread::now_ns();
#if defined(_DEBUG)
  _CrtSetAllocHook(before);
  g_ring_test_thread.store(0);
  // Not one allocation in a million lines.
  CHECK(g_ring_test_allocations.load() == 0);
  std::printf("  log ring: %u lines of %zu bytes, %llu allocations, %.1f ns a line (this build)\n", kLines, line.size(),
              static_cast<unsigned long long>(g_ring_test_allocations.load()),
              static_cast<double>(t1 - t0) / kLines);
#else
  std::printf("  log ring: %u lines of %zu bytes, %.1f ns a line\n", kLines, line.size(),
              static_cast<double>(t1 - t0) / kLines);
#endif
  CHECK(ring.noted() == kLines);
}

TEST(log_lines_reach_the_ring) {
  const u64 before = log_ring().noted();
  // Without the log started (a line written by the caller) ...
  log_text(Level::Error, "unit::ring", "a line for the ring, marker 7c1e");
  // ... and through the queue and its writer.
  log_init({.file = {}, .cap = Level::Info, .json = false, .echo_stderr = false, .queue_records = 64});
  LARP_LOG_RATE(Warn, 1, 0, "unit::ring", "queued for the ring", log_arg("marker", std::string_view("93af")));
  log_flush();
  log_shutdown();
  CHECK(log_ring().noted() == before + 2);
  std::vector<std::string> got;
  log_ring().read([&](u64, std::string_view line) { got.emplace_back(line); }, 2);
  REQUIRE(got.size() == 2);
  CHECK(got[0].find("ERROR unit::ring: a line for the ring, marker 7c1e") != std::string::npos);
  CHECK(got[1].find(" WARN unit::ring: queued for the ring marker=93af") != std::string::npos);
  CHECK(got[0].find('\n') == std::string::npos);
}
