// xmem.cpp's host calls on Windows (xmem_host.h), as they were before it
// became platform-neutral.
#include <windows.h>
#include <psapi.h>

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdio>
#include <string>

#include "larp/core/log.h"
#include "larp/hle/host.h"
#include "xmem_host.h"

namespace larp::hle::xmem::host {

static_assert(sizeof(MEMORY_BASIC_INFORMATION) == sizeof(BasicInfo));
static_assert(offsetof(MEMORY_BASIC_INFORMATION, State) == offsetof(BasicInfo, state));

namespace {

std::string hex(u64 v) {
  char b[24];
  std::snprintf(b, sizeof b, "%#llx", static_cast<unsigned long long>(v));
  return b;
}

// Pages of the alias pool committed for an access of title memory there.
std::atomic<u64> g_alias_pool_touched{0};

LONG CALLBACK alias_pool_touched(EXCEPTION_POINTERS* info) {
  const EXCEPTION_RECORD& r = *info->ExceptionRecord;
  if (r.ExceptionCode != static_cast<DWORD>(EXCEPTION_ACCESS_VIOLATION) || r.NumberParameters < 2 ||
      r.ExceptionInformation[0] > 1)
    return EXCEPTION_CONTINUE_SEARCH;
  const uptr at = r.ExceptionInformation[1];
  // Whether the page is the pool's is read from the host's own record of
  // it, with no lock (see the Rust for why a reserved page of a mapped view,
  // outside a change of mapping, is a page of the pool). The state test also
  // keeps a committed page, whatever protection another part of the layer
  // set on it, from being committed again read-write.
  const uptr page = at & ~uptr{0xFFF};
  MEMORY_BASIC_INFORMATION mbi{};
  const bool known = VirtualQuery(reinterpret_cast<const void*>(page), &mbi, sizeof mbi) != 0;
  if (!known || mbi.Type != MEM_MAPPED || mbi.State != MEM_RESERVE) return EXCEPTION_CONTINUE_SEARCH;
  if (VirtualAlloc(reinterpret_cast<void*>(page), 0x1000, MEM_COMMIT, PAGE_READWRITE) == nullptr)
    return EXCEPTION_CONTINUE_SEARCH;
  const u64 n = g_alias_pool_touched.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n <= 8 || std::has_single_bit(n)) {
    LARP_LOG_RATE(Warn, 64, 0, "larp_hle::modules::xmem",
                  "alias pool: the title accessed its memory, the page committed", log_arg("n", n),
                  log_arg("at", hex(at)), log_arg("code", hex(reinterpret_cast<uptr>(r.ExceptionAddress))),
                  log_arg("write", r.ExceptionInformation[0] == 1));
  }
  return EXCEPTION_CONTINUE_EXECUTION;
}

}  // namespace

void* get_current_process() noexcept { return ::GetCurrentProcess(); }

u32 get_last_error() noexcept { return ::GetLastError(); }

void* virtual_alloc(void* base, usize size, u32 kind, u32 protect) noexcept {
  return ::VirtualAlloc(base, size, kind, protect);
}

i32 virtual_free(void* address, usize size, u32 kind) noexcept { return ::VirtualFree(address, size, kind); }

// The placeholder calls live in kernelbase.dll only (no import library of the
// classic set has them): taken from the host at first use.
void* virtual_alloc2(void* base, usize size, u32 kind, u32 protect, usize lowest, usize highest, usize alignment,
                     u32 count) noexcept {
  MEM_ADDRESS_REQUIREMENTS requirements{};
  requirements.LowestStartingAddress = reinterpret_cast<void*>(lowest);
  requirements.HighestEndingAddress = reinterpret_cast<void*>(highest);
  requirements.Alignment = alignment;
  MEM_EXTENDED_PARAMETER parameter{};
  parameter.Type = MemExtendedParameterAddressRequirements;
  parameter.Pointer = &requirements;
  return LARP_HLE_HOST("kernelbase.dll", "VirtualAlloc2",
                       void*(HANDLE, void*, usize, u32, u32, MEM_EXTENDED_PARAMETER*, u32))(
      ::GetCurrentProcess(), base, size, kind, protect, count != 0 ? &parameter : nullptr, count);
}

void* map_view3(void* section, void* base, u64 offset, usize size, u32 kind, u32 protect) noexcept {
  return LARP_HLE_HOST("kernelbase.dll", "MapViewOfFile3",
                       void*(HANDLE, HANDLE, void*, u64, usize, u32, u32, MEM_EXTENDED_PARAMETER*, u32))(
      section, ::GetCurrentProcess(), base, offset, size, kind, protect, nullptr, 0);
}

i32 unmap_view2(void* base, u32 flags) noexcept {
  return LARP_HLE_HOST("kernelbase.dll", "UnmapViewOfFile2", i32(HANDLE, void*, u32))(::GetCurrentProcess(), base,
                                                                                      flags);
}

std::optional<detail::Region> virtual_query(const void* address) noexcept {
  MEMORY_BASIC_INFORMATION info{};
  if (::VirtualQuery(address, &info, sizeof info) == 0) return std::nullopt;
  return detail::Region{reinterpret_cast<usize>(info.BaseAddress), reinterpret_cast<usize>(info.AllocationBase),
                        info.RegionSize, info.State, info.Type};
}

std::optional<detail::Region> virtual_query_ex(void* process, const void* address) noexcept {
  MEMORY_BASIC_INFORMATION info{};
  if (::VirtualQueryEx(process, address, &info, sizeof info) == 0) return std::nullopt;
  return detail::Region{reinterpret_cast<usize>(info.BaseAddress), reinterpret_cast<usize>(info.AllocationBase),
                        info.RegionSize, info.State, info.Type};
}

usize virtual_query_ex_into(void* process, const void* address, void* info, usize size) noexcept {
  return ::VirtualQueryEx(process, address, reinterpret_cast<PMEMORY_BASIC_INFORMATION>(info), size);
}

void* create_file_mapping(usize size, u32 kind) noexcept {
  return ::CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | kind, static_cast<u32>(u64{size} >> 32),
                              static_cast<u32>(size), nullptr);
}

i32 close_handle(void* handle) noexcept { return ::CloseHandle(handle); }

void* get_proc_address(void* module, const char* name) noexcept {
  return reinterpret_cast<void*>(::GetProcAddress(static_cast<HMODULE>(module), name));
}

void* aligned_malloc(usize size, usize align) noexcept { return ::_aligned_malloc(size, align); }

void aligned_free(void* block) noexcept { ::_aligned_free(block); }

bool get_performance_info(PerformanceInfo* out) noexcept {
  PERFORMANCE_INFORMATION info{};
  info.cb = sizeof info;
  const bool queried = ::K32GetPerformanceInfo(&info, info.cb) != 0;
  if (queried) *out = {info.PageSize, info.CommitTotal, info.CommitLimit};
  return queried;
}

usize process_pagefile_usage() noexcept {
  PROCESS_MEMORY_COUNTERS counters{};
  counters.cb = sizeof counters;
  ::K32GetProcessMemoryInfo(::GetCurrentProcess(), &counters, counters.cb);
  return counters.PagefileUsage;
}

void install_alias_pool_handler() noexcept { ::AddVectoredExceptionHandler(1, &alias_pool_touched); }

}  // namespace larp::hle::xmem::host
