# The mods loader of `larp run` (apps/larp/mods.h, host_name.h: ports of the release's mods.rs and
# host_name.rs). Included after cmake/RustGpu.cmake, which says which Rust source the program is built with.
#
# - The loader's sources, in the program whatever its GPU layer, and its plain parts in the unit tests.
# - mod_hosts.inc names the plugin hosts that load their own .asi files. Prefer the Rust source's
#   ASI_HOSTS declaration, including an explicit empty list. Native builds and earlier sources that
#   lack the declaration use ViceHook so the loader does not initialize plugins twice (#300).
# - `winmm.dll` is delay-loaded, as the release's build.rs has it: a `winmm.dll` proxy beside the program
#   is then loaded by `mods::load_all`, under LARP_HOST_NAME, and not while Windows starts the process.
#   The program imports nothing of `winmm.dll` today (LNK4199 says so and is passed over); the option
#   keeps the proxy out of the process' start should an import of it ever come in with a library.

# A missing declaration and an empty list have different meanings.
function(larp_mod_hosts line out)
  if("${line}" STREQUAL "")
    set(hosts "\"vicehook.dll\"")
  else()
    string(REGEX REPLACE "^const ASI_HOSTS: &\\[&str\\] = &\\[([^]]*)\\].*$" "\\1" names "${line}")
    string(REGEX MATCHALL "\"[a-z0-9_.-]+\"" hosts "${names}")
    string(REGEX REPLACE "\"[a-z0-9_.-]+\"|[, ]" "" rest "${names}")
    if(NOT rest STREQUAL "")
      message(FATAL_ERROR "cmake/Mods.cmake: invalid ASI_HOSTS list, expected lowercase file names")
    endif()
  endif()
  set(${out} "${hosts}" PARENT_SCOPE)
endfunction()

if(TARGET larp OR TARGET larp_unit)
  set(larp_mods_rs "")
  if(LARP_RUST_GPU AND (LARP_RUST_SRC STREQUAL "release" OR LARP_RUST_SRC STREQUAL "amd"))
    set(larp_mods_rs "${LARP_RUST_RELEASE_DIR}/apps/larp/src/mods.rs")
  elseif(LARP_RUST_GPU)
    set(larp_mods_rs "${PROJECT_SOURCE_DIR}/ref/src/apps/larp/src/mods.rs")
  endif()
  set(larp_mods_line "")
  if(larp_mods_rs AND EXISTS "${larp_mods_rs}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${larp_mods_rs}")
    file(STRINGS "${larp_mods_rs}" larp_mods_line REGEX "^const ASI_HOSTS: &\\[&str\\] = &\\[.*\\];")
  endif()
  larp_mod_hosts("${larp_mods_line}" larp_mod_hosts)
  set(larp_mod_hosts_text "")
  foreach(host IN LISTS larp_mod_hosts)
    string(APPEND larp_mod_hosts_text "${host}sv,\n")
  endforeach()
  list(LENGTH larp_mod_hosts larp_mod_hosts_count)
  if(larp_mods_line)
    message(STATUS "mods: ${larp_mod_hosts_count} plugin host(s) from mods.rs")
  else()
    message(STATUS "mods: using the built-in ViceHook host list")
  endif()
  set(larp_mods_generated "${PROJECT_BINARY_DIR}/generated/mods")
  # Written only when it changed, so a configure step alone rebuilds nothing.
  file(CONFIGURE OUTPUT "${larp_mods_generated}/mod_hosts.inc" CONTENT "${larp_mod_hosts_text}" @ONLY)
endif()

if(TARGET larp)
  target_sources(larp PRIVATE apps/larp/mods.cpp apps/larp/mods_text.cpp apps/larp/host_name.cpp
    apps/larp/mods_layer_rust.cpp apps/larp/mods_hosts.cpp)
  target_include_directories(larp PRIVATE "${larp_mods_generated}")

  if(MSVC)  # MinGW: the delay-import library of cmake/MinGW.cmake
    target_link_options(larp PRIVATE /DELAYLOAD:winmm.dll /IGNORE:4199)
    target_link_libraries(larp PRIVATE delayimp)
  endif()
endif()

if(TARGET larp_unit)
  target_sources(larp_unit PRIVATE tests/unit/apps/mods_test.cpp tests/unit/apps/host_name_test.cpp
    apps/larp/mods.cpp apps/larp/mods_text.cpp apps/larp/host_name.cpp apps/larp/mods_hosts.cpp)
  target_include_directories(larp_unit PRIVATE "${larp_mods_generated}")
  if(NOT larp_mods_line)
    set_property(SOURCE tests/unit/apps/mods_test.cpp APPEND PROPERTY COMPILE_DEFINITIONS LARP_MOD_HOSTS_FALLBACK)
  endif()
  add_test(NAME mod_hosts COMMAND "${CMAKE_COMMAND}" -P "${PROJECT_SOURCE_DIR}/tests/unit/mod_hosts_test.cmake")
  add_test(NAME mod_hosts_invalid COMMAND "${CMAKE_COMMAND}" -DTEST_INVALID_HOST=ON
    -P "${PROJECT_SOURCE_DIR}/tests/unit/mod_hosts_test.cmake")
  set_tests_properties(mod_hosts_invalid PROPERTIES PASS_REGULAR_EXPRESSION "invalid ASI_HOSTS list")
endif()
