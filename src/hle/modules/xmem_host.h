// The host calls of xmem.cpp, one per platform (xmem_win.cpp on Windows);
// not part of the module's interface.
#pragma once

#include <optional>

#include "larp/core/base.h"
#include "larp/hle/modules/xmem.h"

namespace larp::hle::xmem::host {

// MEMORY_BASIC_INFORMATION's layout (what BasicInformation::host holds).
struct BasicInfo {
  void* base_address = nullptr;
  void* allocation_base = nullptr;
  u32 allocation_protect = 0;
  u32 reserved = 0;
  usize region_size = 0;
  u32 state = 0;
  u32 protect = 0;
  u32 type = 0;
};
static_assert(sizeof(BasicInfo) == 0x30);

// PERFORMANCE_INFORMATION's fields the commit-limit message reads.
struct PerformanceInfo {
  usize page_size = 0;
  usize commit_total = 0;
  usize commit_limit = 0;
};

[[nodiscard]] void* get_current_process() noexcept;
[[nodiscard]] u32 get_last_error() noexcept;
[[nodiscard]] void* virtual_alloc(void* base, usize size, u32 kind, u32 protect) noexcept;
i32 virtual_free(void* address, usize size, u32 kind) noexcept;
// VirtualAlloc2, with address requirements (lowest to highest, alignment) when
// count is 1, without them when it is 0.
[[nodiscard]] void* virtual_alloc2(void* base, usize size, u32 kind, u32 protect, usize lowest, usize highest,
                                   usize alignment, u32 count) noexcept;
[[nodiscard]] void* map_view3(void* section, void* base, u64 offset, usize size, u32 kind, u32 protect) noexcept;
[[nodiscard]] i32 unmap_view2(void* base, u32 flags) noexcept;
// The host's region at `address`; nothing when it did not answer.
[[nodiscard]] std::optional<detail::Region> virtual_query(const void* address) noexcept;
[[nodiscard]] std::optional<detail::Region> virtual_query_ex(void* process, const void* address) noexcept;
// VirtualQueryEx into `info` (of `size` bytes): the bytes it wrote.
[[nodiscard]] usize virtual_query_ex_into(void* process, const void* address, void* info, usize size) noexcept;
// A pagefile-backed section of `size` bytes, of `kind` (SEC_COMMIT or
// SEC_RESERVE); null when none could be made.
[[nodiscard]] void* create_file_mapping(usize size, u32 kind) noexcept;
i32 close_handle(void* handle) noexcept;
[[nodiscard]] void* get_proc_address(void* module, const char* name) noexcept;
// `size` bytes aligned to `align`; null when there is none. Freed with
// aligned_free.
[[nodiscard]] void* aligned_malloc(usize size, usize align) noexcept;
void aligned_free(void* block) noexcept;
// PERFORMANCE_INFORMATION of the host; false when it did not answer.
[[nodiscard]] bool get_performance_info(PerformanceInfo* out) noexcept;
// PagefileUsage of this process (GetProcessMemoryInfo).
[[nodiscard]] usize process_pagefile_usage() noexcept;
// Puts in place the vectored handler that commits a touched alias-pool page.
void install_alias_pool_handler() noexcept;

}  // namespace larp::hle::xmem::host
