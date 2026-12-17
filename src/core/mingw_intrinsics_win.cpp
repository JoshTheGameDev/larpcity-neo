// MSVC intrinsics MinGW-w64's <intrin.h> declares but no library of it defines (MinGW builds only,
// cmake/MinGW.cmake). Same semantics as MSVC's: full barriers, the old value returned.
#include <intrin.h>

extern "C" char _InterlockedOr8(char volatile* destination, char value) {
  return __atomic_fetch_or(destination, value, __ATOMIC_SEQ_CST);
}
