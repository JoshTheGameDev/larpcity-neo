// Neo patch common/0006 in the warm manifest's identity (pipeline_manifest_win.cpp): the Rust's own tests of
// pipeline/manifest/neo_runtime.rs. The refdiff mode gpu-manifest-neo runs affects_blobs against the Rust's lines.
#include "check.h"
#include "larp/gpu/pipeline_parts.h"

namespace mf = larp::gpu::pipeline::manifest;

TEST(gpu_manifest_pacing_diagnostics_keep_the_same_warmup) {
  const std::vector<std::pair<std::string, std::string>> base = {{"LARP_SHADER_OPT", "1"}};
  auto measured = base;
  measured.emplace_back("LARP_FRAME_INTERVALS", "1");
  measured.emplace_back("larp_perf_log", "1");
  CHECK(mf::detail::blob_env(measured) == base);
  CHECK(!mf::detail::affects_blobs("larp_frame_intervals"));
  CHECK(!mf::detail::affects_blobs("LARP_PERF_LOG"));
  CHECK(mf::detail::affects_blobs("LARP_FRAME_INTERVALS_EXTRA"));
  CHECK(mf::detail::affects_blobs("LARP_PERF_LOG_EXTRA"));
}

TEST(gpu_manifest_neo_menu_and_launcher_variables_leave_the_identity_alone) {
  for (const char* key : {"LARP_DISPLAY_MODE", "LARP_FRAME_RATE", "LARP_DATA_DIR", "LARP_DS_TRIGGERS", "LARP_PANEL_CORNER",
                          "LARP_NEO_PIPELINES_AHEAD", "LARP_ASYNC_PIPELINES", "larp_perf_overlay"})
    CHECK(!mf::detail::affects_blobs(key));
}

TEST(gpu_manifest_neo_variables_that_may_change_a_description_still_count) {
  for (const char* key : {"LARP_GRAPHICS_MODE", "LARP_HDR", "LARP_SHADER_OPT", "LARP_NO_LIVE_QUADS",
                          "VKD3D_CONFIG", "LARP_DSX"})
    CHECK(mf::detail::affects_blobs(key));
}

TEST(gpu_manifest_reuses_driver_work_across_placement_and_scheduling_changes) {
  const std::vector<std::pair<std::string, std::string>> baseline{{"LARP_DXIL_LAYOUT", "sdk"}};
  auto changed = baseline;
  changed.emplace_back("LARP_PROFILE_WARMUP", "1");
  changed.emplace_back("LARP_PIPELINE_NEIGHBORS", "family");
  changed.emplace_back("LARP_PIPELINE_SEED", "history");
  changed.emplace_back("LARP_TEXTURE_PACK", "1");
  changed.emplace_back("larp_compact_texheaps", "shared");
  changed.emplace_back("LARP_COLD_SCRATCH", "1");
  changed.emplace_back("LARP_BUFFER_HEAP_MB", "32");
  CHECK(mf::detail::blob_env(changed) == baseline);
  changed.front().second = "other";
  CHECK(mf::detail::blob_env(changed) != baseline);
  CHECK(mf::detail::affects_blobs("LARP_PROFILE_WARMUP_EXTRA"));
  CHECK(mf::detail::affects_blobs("LARP_COMPACT_TEXHEAPS_EXTRA"));
  CHECK(mf::detail::affects_blobs("LARP_BUFFER_HEAP_MB_EXTRA"));
}

TEST(gpu_manifest_reuses_blobs_across_control_modes_and_memory_trace) {
  using Vars = std::vector<std::pair<std::string, std::string>>;
  const Vars base{{"LARP_DXIL_LAYOUT", "sdk"}, {"LARP_SHADER_OPT", "saturate"}};
  auto controller = base;
  controller.emplace_back("LARP_CONTROLS", "pad");
  controller.emplace_back("LARP_KEYBOARD_DRIVING", "0");
  auto keyboard = base;
  keyboard.emplace_back("LARP_CONTROLS", "mnk");
  keyboard.emplace_back("LARP_CONTROLS_INI", "controls.ini");
  keyboard.emplace_back("LARP_MOUSE_CAMERA", "direct");
  keyboard.emplace_back("LARP_KEYBOARD_DRIVING", "1");
  keyboard.emplace_back("LARP_VEHICLE_AUTO_CENTER", "0");
  keyboard.emplace_back("larp_device_memory_trace", "1");
  keyboard.emplace_back("LARP_CARD_TIMES", "passes");
  keyboard.emplace_back("LARP_NEO_RT_COUNTS_ON_CARD", "1");
  // These are already keyed by resolved behavior in translation_settings.
  keyboard.emplace_back("LARP_HEAP_FIRST_LANE", "1");
  keyboard.emplace_back("larp_heap_nonuniform", "default");
  keyboard.emplace_back("LARP_JOIN_EDGES", "1");
  CHECK(mf::detail::blob_env(controller) == base);
  CHECK(mf::detail::blob_env(keyboard) == base);
  for (const char* key : {"LARP_FLIGHT_MOUSE", "LARP_MOUSE_SENS", "LARP_MOUSE_INVERT_Y", "LARP_LMB_MELEE",
                          "LARP_MAP_MOUSE", "LARP_STICK_DRAG_RANGE", "LARP_WALK_KEY", "LARP_WALK_SCALE",
                          "LARP_ADS_SENS", "LARP_WHEEL_SCROLL_INVERT"})
    CHECK(!mf::detail::affects_blobs(key));
  for (const char* key : {"LARP_DEVICE_MEMORY_TRACE_EXTRA", "LARP_MOUSE_SENS_EXTRA", "LARP_CONTROLS_INI_OTHER",
                          "LARP_MESH_LINK_DIR", "LARP_SHADER_OPT", "LARP_DXIL_LAYOUT", "LARP_HEAP_FIRST_LANE_EXTRA",
                          "LARP_HEAP_NONUNIFORM_EXTRA", "LARP_JOIN_EDGES_EXTRA", "VKD3D_CONFIG"})
    CHECK(mf::detail::affects_blobs(key));
  keyboard.front().second = "other";
  CHECK(mf::detail::blob_env(keyboard) != base);
}
