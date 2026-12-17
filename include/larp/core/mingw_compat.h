// Force-included (-include) into every C++ file of a MinGW-w64 GCC build
// (CMakeLists.txt, `if(MINGW)`): the few MSVC intrinsics MinGW's <intrin.h>
// does not have. The sources themselves stay as upstream writes them.
#pragma once

#if defined(__MINGW32__) && defined(__cplusplus)

#include <intrin.h>
#include <pthread.h>

// winpthreads initializes a PTHREAD_RWLOCK_INITIALIZER lock at its first use, and two threads that take it
// first at once race: one gets EINVAL, which libstdc++'s std::shared_mutex::lock() asserts on (MSVC's
// SRWLOCK has no such first use). Without the macro, libstdc++ calls pthread_rwlock_init in the constructor.
#undef PTHREAD_RWLOCK_INITIALIZER

#ifndef _ReturnAddress
#define _ReturnAddress() __builtin_return_address(0)
#endif

// MSVC: char _InterlockedExchangeAdd8(char volatile*, char), a full barrier.
inline char _InterlockedExchangeAdd8(char volatile* addend, char value) noexcept {
  return __atomic_fetch_add(addend, value, __ATOMIC_SEQ_CST);
}

// MSVC: short InterlockedExchange16(short volatile*, short), a full barrier.
inline short InterlockedExchange16(short volatile* target, short value) noexcept {
  return __atomic_exchange_n(target, value, __ATOMIC_SEQ_CST);
}

// MSVC: unsigned __int64 _udiv128(high, low, divisor, *remainder); the quotient must fit 64 bits.
inline unsigned long long _udiv128(unsigned long long high, unsigned long long low, unsigned long long divisor,
                                   unsigned long long* remainder) noexcept {
  const unsigned __int128 n = (static_cast<unsigned __int128>(high) << 64) | low;
  *remainder = static_cast<unsigned long long>(n % divisor);
  return static_cast<unsigned long long>(n / divisor);
}

#endif
