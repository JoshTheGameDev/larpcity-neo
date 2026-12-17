// A DLL for validator_test.cpp: with LARP_FAKE_DXC_EXPORT it exports
// DxcCreateInstance and fails validation creation; otherwise it exports
// nothing the validator looks for.
#include <windows.h>

extern "C" {
#ifdef LARP_FAKE_DXC_EXPORT
__declspec(dllexport) HRESULT __stdcall DxcCreateInstance(const void*, const void*, void**) { return E_FAIL; }
#else
__declspec(dllexport) int __stdcall larp_fake_dll() { return 0; }
#endif
}
