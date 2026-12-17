// D3D12 Memory Allocator's search of one heap (BlockMetadata_TLSF::CreateAllocationRequest), the heaps of
// gpu/texheap.h, on virtual blocks: the same metadata as a heap's, with no device (port of upstream larp#3700's
// search_tests in texheap.rs and its d3d12ma/test_shim.cpp).
#include <windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <memory>
#include <span>
#include <vector>

#pragma warning(push, 0)
#include "D3D12MemAlloc.h"
#pragma warning(pop)

#include "check.h"
#include "larp/core/base.h"

using namespace larp;

namespace {

constexpr u64 kPiece = u64{64} << 10;
constexpr u64 kRefused = ~u64{0};

// A virtual block, released with what is left in it.
class Heap {
 public:
  explicit Heap(u64 size) {
    D3D12MA::VIRTUAL_BLOCK_DESC desc{};
    desc.Size = size;
    if (FAILED(D3D12MA::CreateVirtualBlock(&desc, &block_))) block_ = nullptr;
  }
  Heap(const Heap&) = delete;
  Heap& operator=(const Heap&) = delete;
  ~Heap() {
    if (block_ != nullptr) {
      block_->Clear();
      block_->Release();
    }
  }
  [[nodiscard]] bool made() const noexcept { return block_ != nullptr; }
  // Takes `bytes` on `align` with the allocator's strategy `flags`: the offset placed at, or kRefused.
  u64 take(u64 bytes, u64 align, D3D12MA::VirtualAllocation& taken, u32 flags = 0) {
    D3D12MA::VIRTUAL_ALLOCATION_DESC one{};
    one.Size = bytes;
    one.Alignment = align;
    one.Flags = static_cast<D3D12MA::VIRTUAL_ALLOCATION_FLAGS>(flags);
    u64 offset = 0;
    return SUCCEEDED(block_->Allocate(&one, &taken, &offset)) ? offset : kRefused;
  }
  void give_back(D3D12MA::VirtualAllocation taken) { block_->FreeAllocation(taken); }
  // Asks once and gives the piece back: the offset it was placed at, or kRefused.
  u64 place(u64 bytes, u64 align, u32 flags = 0) {
    D3D12MA::VirtualAllocation taken{};
    const u64 at = take(bytes, align, taken, flags);
    if (at != kRefused) give_back(taken);
    return at;
  }
  // How many of `rounds` requests for `bytes` on kPiece it refuses, each piece given back.
  u32 refused(u64 bytes, u32 rounds) {
    u32 n = 0;
    for (u32 i = 0; i < rounds; ++i) n += place(bytes, kPiece) == kRefused ? 1u : 0u;
    return n;
  }
  // What one refusal of two pieces' bytes takes: the least of seven timed runs of `rounds`.
  std::chrono::nanoseconds refusal(u32 rounds) {
    auto least = std::chrono::nanoseconds::max();
    for (int run = 0; run < 7; ++run) {
      const auto from = std::chrono::steady_clock::now();
      const u32 n = refused(2 * kPiece, rounds);
      const auto took = std::chrono::steady_clock::now() - from;
      CHECK(n == rounds);
      least = std::min(least, std::chrono::duration_cast<std::chrono::nanoseconds>(took) / rounds);
    }
    return least;
  }

 private:
  D3D12MA::VirtualBlock* block_ = nullptr;
};

// `pieces` pieces of kPiece of which every other one is given back. Half of it is free, and no free range is
// larger than one piece: a heap as a long session leaves it.
std::unique_ptr<Heap> fragmented(u32 pieces) {
  auto heap = std::make_unique<Heap>(u64{pieces} * kPiece);
  if (!heap->made()) return heap;
  std::vector<D3D12MA::VirtualAllocation> taken(pieces);
  for (u32 i = 0; i < pieces; ++i) (void)heap->take(kPiece, kPiece, taken[i]);
  for (u32 i = 0; i < pieces; i += 2) heap->give_back(taken[i]);
  return heap;
}

// A heap filled end to end with pieces of `sizes` bytes, in that order, of which those with their bit set in
// `holes` are given back: free ranges of chosen sizes at chosen offsets and no free end.
std::unique_ptr<Heap> heap_of(std::span<const u64> sizes, u32 holes) {
  u64 size = 0;
  for (const u64 s : sizes) size += s;
  auto heap = std::make_unique<Heap>(size);
  if (!heap->made()) return heap;
  std::vector<D3D12MA::VirtualAllocation> taken(sizes.size());
  for (usize i = 0; i < sizes.size(); ++i) (void)heap->take(sizes[i], 1, taken[i]);
  for (usize i = 0; i < sizes.size(); ++i)
    if (((holes >> i) & 1u) != 0) heap->give_back(taken[i]);
  return heap;
}

}  // namespace

TEST(gpu_texheap_a_fragmented_heap_places_what_fits_and_refuses_what_does_not) {
  const auto heap = fragmented(1024);
  REQUIRE(heap->made());
  CHECK(heap->refused(kPiece / 4, 64) == 0);
  CHECK(heap->refused(kPiece, 64) == 0);
  CHECK(heap->refused(kPiece + 1, 64) == 64);
  CHECK(heap->refused(2 * kPiece, 64) == 64);
  // A refusal leaves the heap as it was.
  CHECK(heap->refused(kPiece, 64) == 0);
}

// The search still goes on to the lists of larger pieces when the first one it finds does not fit: a 96 KiB hole
// at 64 KiB cannot hold 64 KiB on 256 KiB, the 128 KiB hole at 256 KiB can, and it is in a later list.
TEST(gpu_texheap_a_piece_in_a_later_list_is_found_when_the_first_fails_alignment) {
  constexpr u64 k = u64{1} << 10;
  constexpr std::array<u64, 5> sizes{64 * k, 96 * k, 96 * k, 128 * k, 128 * k};
  const auto heap = heap_of(sizes, 0b01010);
  REQUIRE(heap->made());
  constexpr u32 kMinMemory = D3D12MA::VIRTUAL_ALLOCATION_FLAG_STRATEGY_MIN_MEMORY;
  constexpr u32 kMinTime = D3D12MA::VIRTUAL_ALLOCATION_FLAG_STRATEGY_MIN_TIME;
  // The holes are where the test means them to be.
  CHECK(heap->place(96 * k, 1, kMinMemory) == 64 * k);
  CHECK(heap->place(128 * k, 1, kMinMemory) == 256 * k);
  for (const u32 flags : {u32{0}, kMinTime, kMinMemory}) CHECK(heap->place(64 * k, 256 * k, flags) == 256 * k);
  // No hole starts on 512 KiB.
  CHECK(heap->place(64 * k, 512 * k, 0) == kRefused);
}

// The search gives the same answers as the released file's, so only its cost can be told apart: it must not walk
// every free piece of a heap to refuse. The check is on the ratio of two times measured here, each the least of
// seven runs: about 1 now, about 300 with the released file (upstream measured 113 us against 0.36 us).
TEST(gpu_texheap_a_refusal_does_not_walk_the_free_pieces) {
  const auto few = fragmented(16);
  const auto many = fragmented(64 << 10);
  REQUIRE(few->made() && many->made());
  const auto one_of_few = few->refusal(20'000);
  const auto one_of_many = many->refusal(200);
  std::printf("  a refusal by a heap of 8 free pieces %lld ns, of 32,768 free pieces %lld ns\n",
              static_cast<long long>(one_of_few.count()), static_cast<long long>(one_of_many.count()));
  CHECK(one_of_many < one_of_few * 32);
}
