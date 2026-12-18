// Neo patch common/0006 in the warm manifest's identity (pipeline_manifest_win.cpp): the Rust's own tests of
// pipeline/manifest/neo_runtime.rs. The refdiff mode gpu-manifest-neo runs affects_blobs against the Rust's lines.
#include <windows.h>

#include <filesystem>
#include <span>
#include <vector>

#include "check.h"
#include "larp/gpu/pipeline_parts.h"

namespace mf = larp::gpu::pipeline::manifest;

TEST(gpu_manifest_module_identity_uses_contents_not_write_time) {
  const std::filesystem::path path = check::temp_dir() / L"module-identity-d3d12.dll";
  std::vector<larp::u8> contents(4096);
  for (larp::usize i = 0; i < contents.size(); ++i)
    contents[i] = static_cast<larp::u8>((i * 31 + 7) & 0xff);

  const auto write = [&](std::span<const larp::u8> bytes) {
    const HANDLE file =
        CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(file != INVALID_HANDLE_VALUE);
    DWORD wrote = 0;
    const BOOL ok = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &wrote, nullptr);
    CloseHandle(file);
    CHECK(ok != 0 && wrote == static_cast<DWORD>(bytes.size()));
  };
  const auto set_time = [&](const FILETIME& time) {
    const HANDLE file = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(file != INVALID_HANDLE_VALUE);
    const BOOL ok = SetFileTime(file, nullptr, nullptr, &time);
    CloseHandle(file);
    CHECK(ok != 0);
  };
  const auto file_time = [](WORD year, WORD month, WORD day) {
    SYSTEMTIME st{};
    st.wYear = year;
    st.wMonth = month;
    st.wDay = day;
    st.wHour = 3;
    FILETIME ft{};
    CHECK(SystemTimeToFileTime(&st, &ft) != 0);
    return ft;
  };

  write(contents);
  set_time(file_time(2020, 1, 2));
  const std::vector<larp::u8> first = mf::detail::module_file(path);
  set_time(file_time(2021, 6, 7));
  const std::vector<larp::u8> retimed = mf::detail::module_file(path);
  CHECK(first == retimed);

  std::vector<larp::u8> changed = contents;
  changed[contents.size() / 2] ^= 1;
  write(changed);
  set_time(file_time(2021, 6, 7));
  const std::vector<larp::u8> edited = mf::detail::module_file(path);
  CHECK(edited != first);
}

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
  changed.emplace_back("LARP_PIPELINE_HOT", "0");
  changed.emplace_back("LARP_TEXTURE_PACK", "1");
  changed.emplace_back("larp_compact_texheaps", "shared");
  changed.emplace_back("LARP_COLD_SCRATCH", "1");
  changed.emplace_back("LARP_BUFFER_HEAP_MB", "32");
  changed.emplace_back("LARP_COPY_SAME", "1");
  changed.emplace_back("LARP_COPY_SAME_EVERY", "8");
  CHECK(mf::detail::blob_env(changed) == baseline);
  changed.front().second = "other";
  CHECK(mf::detail::blob_env(changed) != baseline);
  CHECK(mf::detail::affects_blobs("LARP_PROFILE_WARMUP_EXTRA"));
  CHECK(mf::detail::affects_blobs("LARP_PIPELINE_HOT_EXTRA"));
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

TEST(gpu_manifest_reuses_blobs_across_record_priority_and_copy_switches) {
  using Vars = std::vector<std::pair<std::string, std::string>>;
  const Vars base{{"LARP_DXIL_LAYOUT", "sdk"}, {"LARP_SHADER_OPT", "saturate"}};
  const std::pair<const char*, const char*> switches[] = {
      {"LARP_OPT_RECORD_PRIORITY", "ab"}, {"LARP_OPT_COPY_BATCH", "1"}, {"LARP_OPT_COPY_FEEDER", "1"}};
  auto all = base;
  for (const auto& [key, on] : switches) {
    for (const char* value : {"0", on}) {
      auto with = base;
      with.emplace_back(key, value);
      CHECK(mf::detail::blob_env(with) == base);
    }
    all.emplace_back(key, on);
  }
  CHECK(mf::detail::blob_env(all) == base);
  CHECK(!mf::detail::affects_blobs("larp_opt_copy_batch"));
  all.front().second = "other";
  CHECK(mf::detail::blob_env(all) != base);
}

TEST(gpu_manifest_near_names_of_the_copy_switches_still_count) {
  using Vars = std::vector<std::pair<std::string, std::string>>;
  const Vars base{{"LARP_DXIL_LAYOUT", "sdk"}};
  for (const char* key : {"LARP_HEAP_COALESCE", "LARP_OPT_RECORD_PRIORITY_EXTRA", "LARP_OPT_COPY_BATCH_EXTRA",
                          "LARP_OPT_COPY_FEEDER_EXTRA", "LARP_OPT_NOT_A_SWITCH"}) {
    CHECK(mf::detail::affects_blobs(key));
    auto with = base;
    with.emplace_back(key, "1");
    CHECK(mf::detail::blob_env(with) != base);
  }
}

TEST(gpu_manifest_reuses_blobs_across_fork_copy_and_diagnostic_switches) {
  using Vars = std::vector<std::pair<std::string, std::string>>;
  const Vars base{{"LARP_DXIL_LAYOUT", "sdk"}, {"LARP_SHADER_OPT", "saturate"}};
  auto all = base;
  for (const char* key : {"LARP_ASYNC_COPY_BATCH", "LARP_ASYNC_TEX_COPY_BATCH", "LARP_GPU_COPY_DESCRIPTORS",
                          "LARP_RR_DIAG", "LARP_UI_TEX_DIAG", "LARP_EMIT_RULES_LOG", "LARP_RR_SHADOW_PATCH_EARLY",
                          "LARP_SKIP_COMPUTE", "LARP_OPT_COALESCE_GAP_ON_FEED"}) {
    CHECK(!mf::detail::affects_blobs(key));
    auto with = base;
    with.emplace_back(key, "1");
    CHECK(mf::detail::blob_env(with) == base);
    all.emplace_back(key, "1");
  }
  CHECK(mf::detail::blob_env(all) == base);
  CHECK(!mf::detail::affects_blobs("larp_emit_rules_log"));
  CHECK(!mf::detail::affects_blobs("larp_skip_compute"));
  // Switches that can change a translation, a view or which shaders run stay in the identity, as do near names.
  for (const char* key : {"LARP_EMIT_FORM_LOG", "LARP_AGILITY_EXPERIMENTAL", "LARP_NATIVE_DEPTH_UAV",
                          "LARP_SHADER_REPLACE_EXCLUDE", "LARP_RR_DIAG_EXTRA", "LARP_ASYNC_COPY_BATCH_EXTRA",
                          "LARP_SKIP_COMPUTE_EXTRA"}) {
    CHECK(mf::detail::affects_blobs(key));
    auto with = base;
    with.emplace_back(key, "1");
    CHECK(mf::detail::blob_env(with) != base);
  }
}
