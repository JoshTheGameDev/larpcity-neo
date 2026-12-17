# The MinGW-w64 GCC cross-build (cmake/Toolchain-mingw-gcc.cmake): what MSVC gets from MASM, `#pragma comment(lib)`
# and `/DELAYLOAD`, the GNU way. Included at the end of CMakeLists.txt; nothing here applies to other builds.
if(NOT MINGW)
  return()
endif()

# The three MASM files as GNU as (Intel syntax), instruction for instruction; the .asm stay for MSVC.
enable_language(ASM)
set_source_files_properties(src/loader/replay_thunk.asm src/gpu/safecopy_read.asm apps/larp/subrender_thunks.asm
  PROPERTIES HEADER_FILE_ONLY ON)  # MASM: for MSVC only
target_sources(larp_loader PRIVATE src/loader/replay_thunk_gnu.s)
target_sources(larp_gpu PRIVATE src/gpu/safecopy_read_gnu.s)
foreach(t larp larp_unit)
  if(TARGET ${t})
    target_sources(${t} PRIVATE apps/larp/subrender_thunks_gnu.s)
  endif()
endforeach()

# Intrinsics MinGW declares without defining them.
target_sources(larp_core PRIVATE src/core/mingw_intrinsics_win.cpp)

# wmain (larp.exe) and wWinMain (LarpNeo.exe): MinGW's Unicode start-up code.
foreach(t larp larp_launcher)
  if(TARGET ${t})
    target_link_options(${t} PRIVATE -municode)
  endif()
endforeach()

# The libraries the sources name with `#pragma comment(lib, ...)`, which GCC ignores.
target_link_libraries(larp_core INTERFACE synchronization ntdll dxgi user32 advapi32 powrprof)

# winmm.dll loaded at its first call (MSVC: /DELAYLOAD:winmm.dll in cmake/Mods.cmake), so that mods.cpp can load a
# proxy winmm.dll beside larp.exe first. dlltool's delay-import library; __delayLoadHelper2 is MinGW's libmingwex.
find_program(LARP_DLLTOOL NAMES ${LARP_MINGW_PREFIX}-dlltool dlltool REQUIRED)
set(LARP_WINMM_DELAY ${PROJECT_BINARY_DIR}/mingw/libwinmm_delay.a)
add_custom_command(OUTPUT ${LARP_WINMM_DELAY}
  COMMAND ${CMAKE_COMMAND} -E make_directory ${PROJECT_BINARY_DIR}/mingw
  COMMAND ${LARP_DLLTOOL} --input-def ${PROJECT_SOURCE_DIR}/apps/larp/winmm_delay.def
          --output-delaylib ${LARP_WINMM_DELAY} --dllname winmm.dll
  DEPENDS ${PROJECT_SOURCE_DIR}/apps/larp/winmm_delay.def
  COMMENT "dlltool: winmm.dll delay-import library" VERBATIM)
add_custom_target(larp_winmm_delay_lib DEPENDS ${LARP_WINMM_DELAY})
if(TARGET larp AND WIN32)
  add_dependencies(larp larp_winmm_delay_lib)
  target_link_libraries(larp PRIVATE ${LARP_WINMM_DELAY})
endif()

# The debug information beside the program, as MSVC's .pdb is: `objcopy` moves it to <exe>.debug, strips the
# program (its symbols too, which name the build's folders) and links the two by .gnu_debuglink (gdb, winedbg).
find_program(LARP_OBJCOPY NAMES ${LARP_MINGW_PREFIX}-objcopy objcopy REQUIRED)
foreach(t larp larp_launcher)
  if(TARGET ${t})
    add_custom_command(TARGET ${t} POST_BUILD
      COMMAND ${LARP_OBJCOPY} --only-keep-debug $<TARGET_FILE:${t}> $<TARGET_FILE:${t}>.debug
      COMMAND ${LARP_OBJCOPY} --strip-all --add-gnu-debuglink=$<TARGET_FILE:${t}>.debug $<TARGET_FILE:${t}>
      COMMENT "objcopy: ${t}'s debug information to $<TARGET_FILE_NAME:${t}>.debug" VERBATIM)
  endif()
endforeach()
