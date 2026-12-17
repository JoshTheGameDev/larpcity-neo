#pragma once

// A D3D12 method that returns a struct (GetDesc and the like) under the two
// headers a build may use. MSVC's ABI passes the struct back through a hidden
// pointer; the Windows SDK's d3d12.h leaves that to the compiler, MinGW-w64's
// (widl, WIDL_EXPLICIT_AGGREGATE_RETURNS) spells it out as a pointer
// parameter. A class that implements such a method (the tests' and tools'
// fakes) writes its own `GetDesc()` with LARP_AGGREGATE_OVERRIDE and puts
// LARP_AGGREGATE_FORWARD(<struct>) beside it: under MinGW-w64 the forward is
// the override of the pointer form, and `GetDesc()` an ordinary member.

#include <windows.h>

#if defined(WIDL_EXPLICIT_AGGREGATE_RETURNS)
#define LARP_AGGREGATE_OVERRIDE
#define LARP_AGGREGATE_FORWARD(Type) \
  Type* STDMETHODCALLTYPE GetDesc(Type* out) override { \
    *out = GetDesc();                                    \
    return out;                                          \
  }
#else
#define LARP_AGGREGATE_OVERRIDE override
#define LARP_AGGREGATE_FORWARD(Type)
#endif
