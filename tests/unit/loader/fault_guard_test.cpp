// guarded()'s handler registration under GCC (MinGW-w64): a failed
// registration, its retry, and concurrent first callers. MSVC builds use
// __try and have no registration.
#include "larp/loader/fault_guard.h"

#if !defined(_MSC_VER)

#include <windows.h>

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "check.h"

using namespace larp;
namespace fg = larp::loader::fault_guard_detail;

namespace {

std::atomic<int> g_attempts{0};

void* refuse(unsigned long, void*) {
  g_attempts.fetch_add(1);
  return nullptr;
}

void* slowly(unsigned long first, void* handler) {
  g_attempts.fetch_add(1);
  // Long enough that the other threads come while this one registers.
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  return AddVectoredExceptionHandler(first, reinterpret_cast<PVECTORED_EXCEPTION_HANDLER>(handler));
}

// A fault inside the guard: a read of the null page.
void read_null() {
  volatile const int* null = nullptr;
  (void)*null;
}

// Back to the handler the program registered at its start.
struct Restore {
  ~Restore() {
    fg::reset_for_tests();
    fg::set_register_for_tests(nullptr);
    (void)fg::install();
  }
};

}  // namespace

TEST(fault_guard_a_failed_registration_runs_nothing_and_is_tried_again) {
  Restore restore;
  fg::reset_for_tests();
  g_attempts = 0;
  fg::set_register_for_tests(&refuse);
  bool ran = false;
  CHECK(!loader::guarded([&] { ran = true; }));
  CHECK(!ran);
  CHECK(!fg::install());
  CHECK(g_attempts.load() == 2);
  // The next call registers.
  fg::set_register_for_tests(nullptr);
  CHECK(loader::guarded([&] { ran = true; }));
  CHECK(ran);
  CHECK(!loader::guarded([] { read_null(); }));
}

TEST(fault_guard_concurrent_first_callers_wait_for_one_registration) {
  Restore restore;
  fg::reset_for_tests();
  g_attempts = 0;
  fg::set_register_for_tests(&slowly);
  std::atomic<int> installed{0};
  std::atomic<int> caught{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < 8; ++i) {
    threads.emplace_back([&] {
      if (fg::install()) installed.fetch_add(1);
      // Each thread's guard needs the handler already in place.
      if (!loader::guarded([] { read_null(); })) caught.fetch_add(1);
    });
  }
  for (auto& t : threads) t.join();
  CHECK(installed.load() == 8);
  CHECK(caught.load() == 8);
  CHECK(g_attempts.load() == 1);
}

#endif
