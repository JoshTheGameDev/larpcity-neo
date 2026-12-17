// `xmem.dll`: console memory, served from host memory (port of larp-hle
// modules/xmem.rs). The GPU side works from CPU addresses (unified memory),
// so memory types and bandwidth classes change nothing here; what constrains
// addresses (alignment, 2 MiB pages, address-bit limits) is honoured.
//
// What the Rust tells larp-gpu (regions, wcdemand, the title memory's views
// and their changes) goes through `GpuHooks` (gpu_hooks.h); without a GPU
// layer nothing is told. The diagnostics counters of the mapping calls
// (`mapping_note`, `title_memory_view_short/_call/_cut`, the timed
// `mapping_call`s) are not ported: release no-ops in the Rust.
#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "larp/core/base.h"
#include "larp/hle/registry.h"

namespace larp::hle::xmem {

void* XMemVirtualAlloc(void* base, usize size, u32 kind, u64 flags, u32 protect);

// `MEMORY_BASIC_INFORMATION` (the console's first 0x30 bytes are the same),
// then the XMem flags and tag.
struct BasicInformation {
  u8 host[0x30];
  u64 flags;
  u32 tag_code;
  u8 tag[4];
};
static_assert(sizeof(BasicInformation) == 0x40);

i32 XMemVirtualQuery(void* process, const void* address, BasicInformation* out);

// The title's general allocator, for middleware too: its hook
// (`__XMemAllocationHooks__`, exported by its exe) if it has one, else
// XMemAllocDefault.
void* XMemAlloc(usize size, u64 attributes);
void XMemFree(void* address, u64 attributes);
// The system allocator behind XMemAlloc, and its free (same attributes).
void* XMemAllocDefault(usize size, u64 attributes);
void XMemFreeDefault(void* address, u64 attributes);
// A retail console has no tools memory.
i32 XMemIsToolsMemAvailable();

// The heap behind XMemAllocDefault's blocks. The release takes them from
// its global allocator (`std::alloc::alloc`: mimalloc, whose per-thread
// heaps keep the title's threads from queueing on the system heap's lock);
// this runtime alone has the C runtime's (`_aligned_malloc`), so the
// program installs the Rust bridge's allocator here where it links one
// (apps/larp/imports.cpp), and LARP_XMEM_SYSTEM_HEAP=1 keeps the C
// runtime's for a comparison. `align` is a power of two, `size` is not 0;
// `free` gets what `alloc` got.
struct DefaultHeap {
  void* (*alloc)(usize size, usize align) = nullptr;
  void (*free)(void* block, usize size, usize align) = nullptr;
};
// Installs `heap` for the blocks allocated from now on; once a process (a
// second heap is refused: false). Every block remembers where it came from,
// so one allocated before is still freed by the C runtime.
bool set_default_heap(const DefaultHeap& heap) noexcept;
// New blocks from the C runtime again, or from the installed heap again
// (the opt-out, and tests). Blocks are freed where they came from.
void use_installed_default_heap(bool use) noexcept;
// Whether new blocks come from an installed heap.
[[nodiscard]] bool default_heap_installed() noexcept;
// LARP_XMEM_SYSTEM_HEAP's value: whether it asks for the C runtime's heap
// (1, on, true, yes; anything else, unset and empty: no).
[[nodiscard]] bool system_heap_asked(std::optional<std::string_view> value) noexcept;

// The title's alias pool is the allocation of `count` physical pages: a
// reserved section whose views stay uncommitted; an access there all the
// same commits its page, with a warning. Call before the title runs.
void alias_pool_pages(usize count);

// `count` is in and out (pages wanted, pages given); all or nothing here.
i32 XMemAllocatePhysicalPages(u64 flags, usize* count, usize* pages);
// Pages still mapped stay readable through their views until unmapped.
i32 XMemFreePhysicalPages(usize n, const usize* pages);
// Maps `n` pages at `address`, in place of what is mapped there; null
// `pages` unmaps. Returns `address`, or null if a page or the host fails.
void* XMemMapPhysicalPages(void* address, usize n, const usize* pages);
// One page at each address; null `pages`, or a page number 0, unmaps.
i32 XMemMapPhysicalPagesScatter(void* const* addresses, usize n, const usize* pages);

// The oldest layout we know; newer titles pass other flag values and read
// the same leading fields.
struct WorkingSet {
  usize title_limit;
  usize title_used;
  usize tools_limit;
  usize tools_used;
  u32 stack_used;
  u32 physical_pages;
  usize gpu_optimal_limit;
  usize gpu_optimal_used;
  usize tools_gpu_optimal_limit;
  usize tools_gpu_optimal_used;
  u32 kernel_pool_used;
  u32 kernel_pool_limit;
};
static_assert(sizeof(WorkingSet) == 0x50);

i32 XMemGetWorkingSetStatistics(u32 which, WorkingSet* out);
// Hands title memory (standard, in 2 MiB pages) to the system.
i32 XMemTransferMemory(u32 kind, usize size);

// What the GPU layer asks with (the Rust's `regions::mapped_pages_from`
// callback, as `GpuHooks::MappedPages`): each 64 KiB page of `[from, to)` a
// view shows now is pushed as (address, section, place). False, with
// nothing pushed, while a mapping call holds the table.
bool mapped_pages_c(uptr from, uptr to, void* ctx, void (*push)(void* ctx, uptr at, uptr section, uptr place));

[[nodiscard]] HleModule module();

// `LARP_TITLE_MEMORY=title`: tell the title its own memory as what it uses
// (its reservations' committed pages, its default-allocator blocks and its
// physical pages). Otherwise (`process`, the default) all the process has
// committed. Read once.
[[nodiscard]] bool report_title_memory();
// The title's releases of memory (`VirtualFree` of kernel32, kernelbase and
// the memory API set), to forget its reservations as they go. Listed only
// when the title is told its own memory (modules::all).
[[nodiscard]] HleModule release_module();
// Reserves a 512 MiB (else 384, else 256) virtual-only cushion below 4 GiB
// before the host device is created, so the host driver cannot use up the
// low 4 GiB before the title's 32-bit XMemVirtualAlloc runs. Released when
// such an allocation needs the space.
void reserve_low4g_cushion();

namespace detail {

// A reservation of the title's: its size, and a number of its own, so the
// one at a base can be told from one made there later.
struct Reservation {
  usize size = 0;
  u64 id = 0;
  bool operator==(const Reservation&) const = default;
};
// What the host says of the region at an address (of MEMORY_BASIC_INFORMATION).
struct Region {
  usize base = 0;
  usize allocation_base = 0;
  usize size = 0;
  u32 state = 0;
  u32 type = 0;
};
// Reservations are recorded and their releases watched only when the title
// is told its own memory; tests turn it on.
void set_tracking_for_tests(bool on) noexcept;
// The next `count` host map, commit or unmap calls fail (tests).
void fail_host_maps_for_tests(usize count) noexcept;
void fail_host_commits_for_tests(usize count) noexcept;
void fail_host_unmaps_for_tests(usize count) noexcept;
void fail_host_unmaps_after_for_tests(usize calls, usize count) noexcept;
void record_reservation(usize base, usize size);
[[nodiscard]] std::optional<Reservation> reservation_at(usize base);
void forget_reservation_for_tests(usize base);
// Whether an XMemVirtualAlloc of `kind` (as made on the host) makes a
// reservation to record: a new one, not a placeholder.
[[nodiscard]] bool records(u32 kind) noexcept;
// Releases the reservation at `base` with `free`, and if it succeeded
// forgets the entry read before the release (one recorded since stays).
bool release_reservation(usize base, const std::function<bool()>& free);
// The committed private bytes of `reservations` (base to size); one found
// released is dropped and counts nothing. No value when a query failed
// partway (nothing answered, or a region of no size).
[[nodiscard]] std::optional<usize> committed_private_with(std::map<usize, usize>& reservations,
                                                          const std::function<std::optional<Region>(usize)>& query);
[[nodiscard]] std::optional<usize> committed_private(std::map<usize, usize>& reservations);
// Forgets the reservations of `recorded` (a copy) that the walk dropped
// from `walked`, each only if it is still the one copied.
void forget_walked_out(const std::vector<std::pair<usize, Reservation>>& recorded, const std::map<usize, usize>& walked);
// What a value of LARP_TITLE_MEMORY asks: true for `title`, false for
// `process` or none, nothing for anything else.
[[nodiscard]] std::optional<bool> title_mode(std::optional<std::string_view> value);
// What the title is told it uses: its own memory when it is told that and
// there is a figure, otherwise what the process has committed.
[[nodiscard]] usize told(std::optional<usize> own, usize process, bool title) noexcept;
[[nodiscard]] usize heap_bytes() noexcept;
[[nodiscard]] usize physical_bytes() noexcept;
// The title's `VirtualFree` (release_module).
i32 title_virtual_free(void* address, usize size, u32 kind);

// The addresses XMem `flags` allow, first and last.
[[nodiscard]] std::pair<usize, usize> address_range(u64 flags) noexcept;
// Size and alignment of the block behind an XMemAllocDefault of `size`
// (the alignment holds our header); false on overflow.
[[nodiscard]] bool layout(usize size, u64 attributes, usize* block, usize* align) noexcept;

// Placeholders known to cover exactly `[start, start + len)`, by start.
struct Placeholders {
  std::map<usize, usize> known;
  [[nodiscard]] bool exact(usize base, usize len) const;
  // Whether a placeholder is known to start, or to end, at `at`.
  [[nodiscard]] bool starts(usize at) const;
  [[nodiscard]] bool ends(usize at) const;
  void forget(usize base, usize len);
  void one(usize base, usize len);
  void split(usize base, usize len);
};

// Each 64 KiB page of `[from, to)` a view shows now: its address, and the
// physical page it shows as (section, place). False, with nothing listed,
// while a mapping call holds the table.
[[nodiscard]] bool mapped_pages(usize from, usize to, std::vector<std::pair<usize, std::pair<usize, usize>>>& out);

// The join of the placeholders under `[base, base + len)` with the beliefs
// `known`: as the mapping does it (`spare`: ends known to be placeholder
// ends are not split out first), or with both ends split out every time.
bool join_for_tests(Placeholders& known, usize base, usize len, bool spare);

}  // namespace detail

}  // namespace larp::hle::xmem
