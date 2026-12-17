// Host buffers cut from heaps of ours, for the buffers a frame makes and lets
// go (port of larp-gpu heaps.rs).
//
// A committed buffer is an allocation of the graphics kernel's on Microsoft's
// runtime: made and freed every frame by the hundred, they keep the card at
// paging work. A placed buffer is a piece of a heap that stays: making one
// maps nothing, and letting it go gives its piece back for the next.
//
// A piece is whole multiples of 64 KiB, the alignment D3D12 places a buffer
// on; it is given back when the host destroys the buffer, by a private-data
// object of the buffer's that the host releases then. What a piece holds when
// it is taken again is what the buffer before it held: only buffers whose
// taker writes every byte it reads later are cut here.
//
// A piece may also be taken with no buffer in it (Tiles): the memory that
// tiles of a reserved buffer are mapped to.
//
// Heaps go back. A piece is taken from the fullest heap that has room for it,
// so that pieces gather in few heaps and the others empty. A heap with every
// piece free can be reused. LARP_BUFFER_HEAP_MB=32 or 64 splits the
// default 128 MiB spare per kind into smaller blocks. Only one remains
// after two idle samples. A heap's number stays its own while it lives (pieces name
// it); a released one's number is taken by the next heap made.
//
// The lock protects the table of heaps and their free pieces. The driver call
// that makes a heap is made with no lock held; the heap is installed under
// the lock afterwards, its number looked for again there. A heap is released
// after the lock is let go.
//
// What it tells unported parts (hostmem's sums, made's line) goes through
// HeapsHooks; host objects are named where object::ObjectHooks's names_on
// says so (host::name). A heap made is given its residency priority
// (gpu/residency.h): Critical for card buffers, Low for the kinds in system
// memory.
#pragma once

#include <array>
#include <optional>
#include <source_location>
#include <string_view>

#include "larp/core/base.h"

struct ID3D12Device;
struct ID3D12Heap;
struct ID3D12Resource;

namespace larp::gpu::heaps {

// A heap's size, and the largest buffer cut from one (larger ones are
// committed, as before).
inline constexpr u64 kHeap = u64{128} << 20;
inline constexpr u64 kMost = u64{32} << 20;
// What a buffer is placed on (D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT).
inline constexpr u64 kStep = u64{64} << 10;

// Where a buffer's memory is and how it is reached.
enum class Kind : usize {
  Card = 0,      // the card's memory; shaders may write it
  Upload = 1,    // upload memory, mapped for writing
  ReadBack = 2,  // read-back memory
  Shared = 3,    // system memory the CPU maps (write-back) and shaders read and write
};

// hostmem::Place: where memory lies.
enum class Place : usize { Card = 0, Pc = 1 };
// hostmem::Pool (what memory is for), by its number; hostmem is not ported.
using Pool = usize;

struct HeapsHooks {
  // larp_gpu::made::at("heap of placed buffers", bytes), for `caller`.
  void (*made_at)(const char* what, u64 bytes, const std::source_location& caller) = nullptr;
  void (*heap_of_pieces)(Place place, u64 bytes) = nullptr;       // larp_gpu::hostmem::heap_of_pieces
  void (*heap_of_pieces_gone)(Place place, u64 bytes) = nullptr;  // larp_gpu::hostmem::heap_of_pieces_gone
  void (*piece)(Pool pool, Place place, u64 bytes) = nullptr;       // larp_gpu::hostmem::piece
  void (*piece_back)(Pool pool, Place place, u64 bytes) = nullptr;  // larp_gpu::hostmem::piece_back
};
void set_heaps_hooks(const HeapsHooks& hooks) noexcept;
[[nodiscard]] HeapsHooks heaps_hooks() noexcept;

// A buffer of `size` bytes of `kind` for `pool`, placed in a heap of ours,
// starting in `state` (D3D12_RESOURCE_STATES) with `flags`
// (D3D12_RESOURCE_FLAGS). Return null if creation or attachment of the piece
// fails, so the caller can try a committed buffer. Its bytes are not zeroed.
// The caller owns the reference returned.
[[nodiscard]] ID3D12Resource* buffer(ID3D12Device* device, Kind kind, Pool pool, u64 size, u32 state, u32 flags,
                                     const std::source_location& caller = std::source_location::current());

// A card UAV that will be completely overwritten. Reuse spare space first.
// Optional growth must fit the card budget and cannot disable other clients.
[[nodiscard]] ID3D12Resource* upload_copy(ID3D12Device* device, Pool pool, u64 size,
                                         const std::source_location& caller = std::source_location::current());

// A piece of a heap of ours with no buffer placed in it: memory that tiles of
// a reserved resource are mapped to. Counted in its pool while it is held,
// and given back when it goes: its holder lets it go only once no tile is
// mapped to it and no submission that may use it is running.
class Tiles {
 public:
  Tiles(Tiles&& other) noexcept;
  Tiles& operator=(Tiles&& other) noexcept;
  Tiles(const Tiles&) = delete;
  Tiles& operator=(const Tiles&) = delete;
  ~Tiles();

  // The heap it lies in.
  [[nodiscard]] ID3D12Heap* heap() const noexcept { return heap_; }
  // Its offset in the heap, in bytes (on 64 KiB, a tile's size).
  [[nodiscard]] u64 at() const noexcept { return at_; }

 private:
  friend std::optional<Tiles> tiles(ID3D12Device*, Kind, Pool, u64);
  Tiles(ID3D12Heap* heap, usize number, u64 at, u64 len, Kind kind, Pool pool) noexcept
      : heap_(heap), number_(number), at_(at), len_(len), kind_(kind), pool_(pool) {}
  void give_back() noexcept;

  ID3D12Heap* heap_;  // a reference of its own
  usize number_;
  u64 at_, len_;
  Kind kind_;
  Pool pool_;
};

// A piece of `len` bytes (whole 64 KiB tiles, at most the largest piece a
// buffer is cut from) of a heap of `kind` for `pool`, with no buffer in it;
// none where it is larger or no heap has room and none can be made.
[[nodiscard]] std::optional<Tiles> tiles(ID3D12Device* device, Kind kind, Pool pool, u64 len);

// Call at adapter selection, before the first allocation. All pools keep
// this block size until process exit, including when the adapter changes.
[[nodiscard]] u64 configure_block_size(u32 vendor, u64 dedicated) noexcept;

// Sample idle blocks and release cold spares outside the pool lock.
// Returns the bytes retired by this sweep, excluding the retained block.
u64 trim_spares();

// For made's line: buffers placed and given back since the start, pieces
// lost, heaps held, heaps released since the start.
[[nodiscard]] std::array<u64, 5> counts();

namespace detail {
// Smaller blocks limit committed slack on low-memory NVIDIA adapters.
// Unknown adapter sizes and explicit overrides retain the previous policy.
[[nodiscard]] constexpr u64 choose_block_size(std::string_view value, u32 vendor, u64 dedicated) noexcept {
  if (value == "32") return kMost;
  if (value == "64") return 2 * kMost;
  if (value.empty() && vendor == 0x10de && dedicated && dedicated <= (u64{8} << 30)) return kMost;
  return kHeap;
}

// Tests: in place of the device's CreateHeap (null: the device's again).
// What it returns is released like a heap; null: refused.
using MakeHeap = ID3D12Heap* (*)(ID3D12Device* device, Kind kind);
void set_make_heap(MakeHeap make) noexcept;
// Tests: releases every heap (none may have a piece taken), forgets the
// refusals and zeroes the counts.
void reset();
}  // namespace detail

}  // namespace larp::gpu::heaps
