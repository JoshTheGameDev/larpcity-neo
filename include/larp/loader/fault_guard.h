#pragma once

// guarded(f): runs f; a fault in it (an access violation, a bad read of
// memory that may be gone) ends it there, as `__try { f(); }
// __except (EXCEPTION_EXECUTE_HANDLER) {}` does. True if f ran to its end.
//
// MSVC: that __try itself. GCC (MinGW-w64), which has no __try: a vectored
// handler (fault_guard_win.cpp) sees the fault first and jumps back to the
// guard's __builtin_setjmp. In both, no destructor of f's frames runs (as
// MSVC's /EHsc); f must not leave locks or other state half-done behind.
// Under GCC, should the handler fail to register, f does not run and
// guarded() is false, as for a fault.

#if defined(_MSC_VER)
#include <windows.h>
#endif

namespace larp::loader {

#if defined(_MSC_VER)

template <class F>
bool guarded(F&& f) noexcept {
  __try {
    f();
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
  return true;
}

#else

namespace fault_guard_detail {
struct Guard {
  void* jump[5];  // __builtin_setjmp's buffer
  Guard* outer;
};
// The innermost guard of this thread, or null.
Guard*& current() noexcept;
// Registers the vectored handler once (also tried at the program's start);
// true once it is registered. A caller that comes while another thread
// registers it waits for that registration; when a registration fails, it
// is false for that caller and a later call tries again.
[[nodiscard]] bool install() noexcept;

// Tests: what registers the handler (AddVectoredExceptionHandler when null);
// it returns the handle AddVectoredExceptionHandler gave, or null for a
// failure. `reset_for_tests` removes a registered handler, so the next
// install() registers again.
using Register = void* (*)(unsigned long first, void* handler);
void set_register_for_tests(Register register_handler) noexcept;
void reset_for_tests() noexcept;
}  // namespace fault_guard_detail

template <class F>
[[gnu::noinline]] bool guarded(F&& f) noexcept {
  using namespace fault_guard_detail;
  // Without the handler a fault in f could not be caught: f does not run.
  if (!install()) return false;
  Guard guard{};
  Guard*& slot = current();
  guard.outer = slot;
  if (__builtin_setjmp(guard.jump) == 0) {
    slot = &guard;
    f();
    current() = guard.outer;
    return true;
  }
  current() = guard.outer;
  return false;
}

#endif

}  // namespace larp::loader
