# Cross-build of the Windows larp.exe on Linux with MinGW-w64 GCC (for Proton).
#   cmake --preset mingw-gcc-release
# The GNU toolchain throughout: x86_64-w64-mingw32-gcc/g++, binutils, windres.
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

set(LARP_MINGW_PREFIX x86_64-w64-mingw32 CACHE STRING "MinGW-w64 tool prefix")
set(CMAKE_C_COMPILER   ${LARP_MINGW_PREFIX}-gcc)
set(CMAKE_CXX_COMPILER ${LARP_MINGW_PREFIX}-g++)
set(CMAKE_RC_COMPILER  ${LARP_MINGW_PREFIX}-windres)
set(CMAKE_AR           ${LARP_MINGW_PREFIX}-gcc-ar)
set(CMAKE_RANLIB       ${LARP_MINGW_PREFIX}-gcc-ranlib)

# GCC's own runtime (libstdc++, libgcc, winpthreads) linked in: a Proton prefix has none of their DLLs.
set(CMAKE_EXE_LINKER_FLAGS_INIT "-static -static-libgcc -static-libstdc++")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-static -static-libgcc -static-libstdc++")

# Neo uses no C++ modules: no dependency scan.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

set(CMAKE_FIND_ROOT_PATH /usr/${LARP_MINGW_PREFIX})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

# Unit tests and tools are .exe files: run them through Wine when ctest asks.
find_program(LARP_WINE wine)
if(LARP_WINE)
  set(CMAKE_CROSSCOMPILING_EMULATOR ${LARP_WINE})
endif()
