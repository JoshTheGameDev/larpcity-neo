// Host textures for the textures the title places, cut from heaps that stay
// (port of larp-gpu texheap.rs and its d3d12ma/shim.cpp).
//
// A committed texture is an allocation of the graphics kernel's on
// Microsoft's runtime, and the title places textures by the thousand a
// second while it streams. A texture placed in a heap that is there already
// asks the kernel for nothing.
//
// The heaps and their pieces are D3D12 Memory Allocator's
// (third_party/d3d12ma): heaps of kBlock bytes in three pools of the layer's
// (textures that are no targets, targets, and textures placed on 4 KiB), and
// a piece taken back when the host destroys the texture placed in it (the
// piece is the texture's private data). The pools have a fixed heap size,
// which keeps the allocator's own budget rule out: whether a pool may make a
// heap is the caller's word.
//
// Whether a heap may be made for a texture is the budget's word
// (cardmem::may_grow): while the card's use with one more heap is at or
// under the target, it may; from there a texture takes free space of the
// heaps there are, which gpu/mips.h holds free by dropping kept textures. A
// texture that finds no room there has a heap made all the same, counted. A
// texture larger than a heap has a heap of its own, counted.
//
// A texture that takes 128 KiB or less at the default 64 KiB is placed on
// 4 KiB instead where the host allows it and it then takes less; such
// textures have heaps of their own, so that their coming and going leaves
// the larger textures' heaps whole spaces. Counted with the budget's line.
//
// The host device and made's line go through TexheapHooks.
#pragma once

#include <array>
#include <optional>
#include <source_location>
#include <string_view>

#include "larp/core/base.h"

struct D3D12_RESOURCE_DESC;
struct ID3D12Device;
struct ID3D12Resource;

namespace larp::gpu::texheap {

// Main pools use 64 MiB normally or 48 MiB in the compact layouts.
inline constexpr u64 kBlock = u64{64} << 20;
inline constexpr u64 kCompactBlock = u64{48} << 20;

// LARP_TEXTURE_PACK=1 separates ordinary textures through 4 MiB from
// larger ones. These and the 4 KiB placement pool use smaller heaps.
inline constexpr u64 kPackedBlock = u64{8} << 20;
bool packed() noexcept;

// A host texture of `desc` (the host's layout) in `state`
// (D3D12_RESOURCE_STATES), placed in a piece of a heap of the allocator's.
// Null, said once, if the allocator or the host refuses it. The caller owns
// the reference returned.
[[nodiscard]] ID3D12Resource* texture(const D3D12_RESOURCE_DESC* desc, u32 state,
                                      const std::source_location& caller = std::source_location::current());

// The bytes of the heaps on the card and, of them, those in pieces taken
// (the allocator's own counts); none before the first texture.
[[nodiscard]] std::optional<std::array<u64, 2>> bytes();
// The pools' heaps, their count and bytes, and the bytes of all the
// allocator's heaps (the rest are heaps of one texture); none before the
// first texture. A pass over the heaps: for a line, not a frame.
[[nodiscard]] std::optional<std::array<u64, 3>> blocks();

namespace detail {
enum class Layout { Default, Compact, Shared };
// Actual layout after adapter selection and any automatic fallback.
[[nodiscard]] std::optional<Layout> active_layout() noexcept;

// Limit automatic sharing to the smaller NVIDIA adapters that support it.
// An unrecognized or explicit off setting keeps the original 64 MiB pools.
[[nodiscard]] constexpr Layout choose_layout(std::string_view setting, u32 vendor, u64 dedicated, bool tier2) noexcept {
  if (setting == "1") return Layout::Compact;
  if (setting == "shared") return tier2 ? Layout::Shared : Layout::Compact;
  if (setting.empty() && vendor == 0x10de && dedicated > 0 && dedicated <= (u64{8} << 30) && tier2)
    return Layout::Shared;
  return Layout::Default;
}

// The caller owns the allocation until the texture holds it. Destroy an unattached
// placed resource before giving its storage back to the allocator.
template <class Texture, class Allocation>
void finish_placement(Texture*& texture, Allocation* allocation, bool attached) noexcept {
  if (!attached && texture != nullptr) {
    texture->Release();
    texture = nullptr;
  }
  allocation->Release();
}
}  // namespace detail

struct TexheapHooks {
  // host::host()'s device (null: no host, no texture).
  ID3D12Device* (*host_device)() = nullptr;
  // made::at("texture placed in a heap", bytes), for `caller`.
  void (*made_at)(const char* what, u64 bytes, const std::source_location& caller) = nullptr;
};
void set_texheap_hooks(const TexheapHooks& hooks) noexcept;
[[nodiscard]] const TexheapHooks& texheap_hooks() noexcept;

// Fills texheap's entries of the resource and mips hook tables.
void install();

}  // namespace larp::gpu::texheap
