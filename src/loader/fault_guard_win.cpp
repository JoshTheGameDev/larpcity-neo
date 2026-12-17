// guarded()'s vectored handler for GCC (MinGW-w64); see larp/loader/fault_guard.h.
// MSVC builds use __try and do not compile this file's body.

#include "larp/loader/fault_guard.h"

#if !defined(_MSC_VER)

#include <windows.h>

#include <atomic>

#include "larp/core/base.h"

namespace larp::loader::fault_guard_detail {

namespace {

// Only errors end a guard: informational and warning codes such as
// DBG_PRINTEXCEPTION_C (OutputDebugString) go on to their own handlers.
constexpr DWORD kSeverityError = 0xC000'0000;

LONG CALLBACK on_fault(EXCEPTION_POINTERS* info) {
  Guard* const guard = current();
  if (guard == nullptr) return EXCEPTION_CONTINUE_SEARCH;
  const DWORD code = info->ExceptionRecord->ExceptionCode;
  if ((code & kSeverityError) != kSeverityError) return EXCEPTION_CONTINUE_SEARCH;
  // Back into guarded(), which clears the slot.
  __builtin_longjmp(guard->jump, 1);
}

void* register_with_windows(unsigned long first, void* handler) {
  return AddVectoredExceptionHandler(first, reinterpret_cast<PVECTORED_EXCEPTION_HANDLER>(handler));
}

// Not registered; one thread registering (the others wait); registered.
enum : u32 { kIdle, kRegistering, kRegistered };
std::atomic<u32> g_state{kIdle};
std::atomic<Register> g_register{nullptr};
// The handle of the registered handler (for reset_for_tests).
void* g_handle = nullptr;

// At the program's start, so the first guard does not register it while
// another thread's exception is being dispatched. A failure here is tried
// again by the first guard.
const bool g_at_start = install();

}  // namespace

Guard*& current() noexcept {
  static thread_local Guard* t_current = nullptr;
  return t_current;
}

bool install() noexcept {
  for (;;) {
    u32 state = g_state.load(std::memory_order_acquire);
    if (state == kRegistered) return true;
    if (state == kRegistering) {
      g_state.wait(kRegistering, std::memory_order_acquire);
      continue;
    }
    if (!g_state.compare_exchange_weak(state, kRegistering, std::memory_order_acq_rel)) continue;
    const Register custom = g_register.load(std::memory_order_acquire);
    // First in the chain, ahead of the crash handler and tls_watch's.
    void* const handle = (custom != nullptr ? custom : &register_with_windows)(1, reinterpret_cast<void*>(&on_fault));
    g_handle = handle;
    g_state.store(handle != nullptr ? kRegistered : kIdle, std::memory_order_release);
    g_state.notify_all();
    return handle != nullptr;
  }
}

void set_register_for_tests(Register register_handler) noexcept {
  g_register.store(register_handler, std::memory_order_release);
}

void reset_for_tests() noexcept {
  if (g_state.load(std::memory_order_acquire) != kRegistered) return;
  if (g_handle != nullptr) RemoveVectoredExceptionHandler(g_handle);
  g_handle = nullptr;
  g_state.store(kIdle, std::memory_order_release);
}

}  // namespace larp::loader::fault_guard_detail

#endif
