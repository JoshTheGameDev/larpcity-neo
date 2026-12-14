#pragma once

#include <memory>
#include <span>

struct D3D12_BARRIER_GROUP;
struct D3D12_RESOURCE_BARRIER;
struct ID3D12CommandList;
struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct ID3D12GraphicsCommandList7;

namespace larp::gpu::async_lane {
struct Lane;
struct Recording;

// Replace the second queue only after creating all resources needed for
// ordered DIRECT fallback. The caller owns the returned queue reference.
std::shared_ptr<Lane> create(ID3D12Device* device, void*& secondary);
long execute(Lane& lane, std::span<ID3D12CommandList* const> batch);
struct Counts { unsigned long long native, fallback; };
Counts counts(const Lane& lane);

// The original list is already open. Restore both interface pointers before
// submitting, resetting, or destroying the host list. Keep the second
// recording alive until the original flight retires.
// Return only retired recordings. The device owns a bounded spare pool.
void recycle(Lane& lane, std::shared_ptr<Recording>& saved);
void begin(Lane& lane, std::shared_ptr<Recording>& saved, ID3D12GraphicsCommandList*& list,
           ID3D12GraphicsCommandList7*& list7);
void restore(Recording& saved, ID3D12GraphicsCommandList*& list, ID3D12GraphicsCommandList7*& list7);
ID3D12CommandList* alternate(const Recording& saved, ID3D12CommandList* original);

namespace detail {
[[nodiscard]] bool compute_legacy_state_ok(unsigned int state) noexcept;
[[nodiscard]] bool compute_sync_ok(unsigned int sync) noexcept;
[[nodiscard]] bool compute_access_ok(unsigned int access) noexcept;
[[nodiscard]] bool compute_texture_layout_ok(unsigned int layout) noexcept;
[[nodiscard]] bool supported(unsigned int n, const D3D12_RESOURCE_BARRIER* barriers) noexcept;
[[nodiscard]] bool supported(unsigned int n, const D3D12_BARRIER_GROUP* groups) noexcept;
}  // namespace detail
}  // namespace larp::gpu::async_lane
