// Unit tests for D3D12 compute-queue barrier eligibility predicates in async_lane.
#include <d3d12.h>

#include "check.h"
#include "larp/gpu/async_lane.h"

namespace al = larp::gpu::async_lane::detail;

TEST(async_lane_compute_legacy_state_eligibility) {
  CHECK(al::compute_legacy_state_ok(D3D12_RESOURCE_STATE_COMMON));
  CHECK(al::compute_legacy_state_ok(D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
  CHECK(al::compute_legacy_state_ok(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
  CHECK(al::compute_legacy_state_ok(D3D12_RESOURCE_STATE_COPY_DEST));
  CHECK(al::compute_legacy_state_ok(D3D12_RESOURCE_STATE_COPY_SOURCE));
  CHECK(!al::compute_legacy_state_ok(D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE));
  CHECK(!al::compute_legacy_state_ok(D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_COPY_SOURCE));
  CHECK(al::compute_legacy_state_ok(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE));
  // Graphics-only states must remain rejected on a compute queue.
  CHECK(!al::compute_legacy_state_ok(D3D12_RESOURCE_STATE_RENDER_TARGET));
  CHECK(!al::compute_legacy_state_ok(D3D12_RESOURCE_STATE_DEPTH_WRITE));
  CHECK(!al::compute_legacy_state_ok(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
}

TEST(async_lane_compute_enhanced_sync_and_access_eligibility) {
  CHECK(al::compute_sync_ok(D3D12_BARRIER_SYNC_NONE));
  CHECK(al::compute_sync_ok(D3D12_BARRIER_SYNC_COMPUTE_SHADING | D3D12_BARRIER_SYNC_COPY));
  CHECK(al::compute_sync_ok(D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW));
  CHECK(al::compute_sync_ok(D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE));
  CHECK(!al::compute_sync_ok(D3D12_BARRIER_SYNC_PIXEL_SHADING));
  CHECK(!al::compute_sync_ok(D3D12_BARRIER_SYNC_RENDER_TARGET));
  CHECK(!al::compute_sync_ok(static_cast<unsigned int>(D3D12_BARRIER_SYNC_SPLIT)));
  CHECK(!al::compute_sync_ok(D3D12_BARRIER_SYNC_ALL | D3D12_BARRIER_SYNC_COPY));

  CHECK(al::compute_access_ok(D3D12_BARRIER_ACCESS_COMMON));
  CHECK(al::compute_access_ok(static_cast<unsigned int>(D3D12_BARRIER_ACCESS_NO_ACCESS)));
  CHECK(al::compute_access_ok(D3D12_BARRIER_ACCESS_UNORDERED_ACCESS | D3D12_BARRIER_ACCESS_SHADER_RESOURCE));
  CHECK(al::compute_access_ok(D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ));
  CHECK(!al::compute_access_ok(D3D12_BARRIER_ACCESS_RENDER_TARGET));
  CHECK(!al::compute_access_ok(D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE));
}

TEST(async_lane_compute_texture_layout_eligibility) {
  CHECK(al::compute_texture_layout_ok(static_cast<unsigned int>(D3D12_BARRIER_LAYOUT_UNDEFINED)));
  CHECK(al::compute_texture_layout_ok(D3D12_BARRIER_LAYOUT_COMMON));
  CHECK(al::compute_texture_layout_ok(D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS));
  CHECK(al::compute_texture_layout_ok(D3D12_BARRIER_LAYOUT_SHADER_RESOURCE));
  CHECK(al::compute_texture_layout_ok(D3D12_BARRIER_LAYOUT_COPY_SOURCE));
  CHECK(al::compute_texture_layout_ok(D3D12_BARRIER_LAYOUT_COPY_DEST));
  // Only layouts shared by both queues are eligible.
  CHECK(!al::compute_texture_layout_ok(D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS));
  CHECK(!al::compute_texture_layout_ok(D3D12_BARRIER_LAYOUT_RENDER_TARGET));
  CHECK(!al::compute_texture_layout_ok(D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE));
  CHECK(!al::compute_texture_layout_ok(D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS));
}

TEST(async_lane_legacy_split_forces_direct) {
  D3D12_RESOURCE_BARRIER barriers[2]{};
  barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
  barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
  CHECK(al::supported(2, barriers));
  barriers[1].Flags = D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY;
  CHECK(!al::supported(2, barriers));
  barriers[1].Flags = D3D12_RESOURCE_BARRIER_FLAG_END_ONLY;
  CHECK(!al::supported(2, barriers));
  barriers[1].Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
  barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
  CHECK(!al::supported(2, barriers));
}

TEST(async_lane_enhanced_groups_force_direct_together) {
  D3D12_GLOBAL_BARRIER global{};
  global.SyncBefore = D3D12_BARRIER_SYNC_ALL;
  global.AccessBefore = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
  global.SyncAfter = D3D12_BARRIER_SYNC_COMPUTE_SHADING;
  global.AccessAfter = D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
  D3D12_BUFFER_BARRIER buffer{};
  buffer.SyncBefore = D3D12_BARRIER_SYNC_NONE;
  buffer.AccessBefore = D3D12_BARRIER_ACCESS_NO_ACCESS;
  buffer.SyncAfter = D3D12_BARRIER_SYNC_COPY;
  buffer.AccessAfter = D3D12_BARRIER_ACCESS_COPY_DEST;
  D3D12_TEXTURE_BARRIER textures[2]{};
  for (auto& b : textures) {
    b.SyncBefore = D3D12_BARRIER_SYNC_COPY;
    b.AccessBefore = D3D12_BARRIER_ACCESS_COPY_DEST;
    b.LayoutBefore = D3D12_BARRIER_LAYOUT_COPY_DEST;
    b.SyncAfter = D3D12_BARRIER_SYNC_COMPUTE_SHADING;
    b.AccessAfter = D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
    b.LayoutAfter = D3D12_BARRIER_LAYOUT_SHADER_RESOURCE;
  }
  D3D12_BARRIER_GROUP groups[3]{};
  groups[0].Type = D3D12_BARRIER_TYPE_GLOBAL;
  groups[0].NumBarriers = 1;
  groups[0].pGlobalBarriers = &global;
  groups[1].Type = D3D12_BARRIER_TYPE_BUFFER;
  groups[1].NumBarriers = 1;
  groups[1].pBufferBarriers = &buffer;
  groups[2].Type = D3D12_BARRIER_TYPE_TEXTURE;
  groups[2].NumBarriers = 2;
  groups[2].pTextureBarriers = textures;
  CHECK(al::supported(3, groups));
  global.SyncAfter = D3D12_BARRIER_SYNC_SPLIT;
  CHECK(!al::supported(3, groups));
  global.SyncAfter = D3D12_BARRIER_SYNC_COMPUTE_SHADING;
  buffer.SyncBefore = D3D12_BARRIER_SYNC_SPLIT;
  CHECK(!al::supported(3, groups));
  buffer.SyncBefore = D3D12_BARRIER_SYNC_NONE;
  buffer.AccessBefore = D3D12_BARRIER_ACCESS_COPY_SOURCE;
  CHECK(!al::supported(3, groups));
  buffer.AccessBefore = D3D12_BARRIER_ACCESS_NO_ACCESS;
  textures[1].SyncAfter = D3D12_BARRIER_SYNC_SPLIT;
  CHECK(!al::supported(3, groups));
  textures[1].SyncAfter = D3D12_BARRIER_SYNC_COMPUTE_SHADING;
  textures[1].LayoutAfter = D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_SHADER_RESOURCE;
  CHECK(!al::supported(3, groups));
  textures[1].LayoutAfter = D3D12_BARRIER_LAYOUT_SHADER_RESOURCE;
  CHECK(al::supported(3, groups));
}
