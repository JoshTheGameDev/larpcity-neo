# Tracy profiling build

Tracy is a git submodule at `third_party/tracy` (v0.11.1, BSD-3-Clause), fetched
only for this build: `git submodule update --init third_party/tracy`. Zones live behind `include/larp/core/prof.h`;
without `LARP_TRACY` they compile to nothing.

## Build larp.exe with the client

MinGW-w64 cross build on Linux:

```sh
cmake -S . -B build-tracy -G Ninja \
  -DCMAKE_MAKE_PROGRAM=/usr/bin/ninja \
  -DCMAKE_TOOLCHAIN_FILE=cmake/Toolchain-mingw-gcc.cmake \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DLARP_TRACY=ON
nice -n 15 ninja -C build-tracy -j4 larp
```

MSVC: configure as usual and add `-DLARP_TRACY=ON`. The option is off by
default and changes nothing when off.

When on, a small `larp_tracy` static library compiles
`third_party/tracy/public/TracyClient.cpp` with `TRACY_ENABLE`,
`TRACY_ON_DEMAND`, `TRACY_NO_CALLSTACK` and `TRACY_NO_SYSTEM_TRACING`; its
`third_party/tracy/public` include path and `LARP_TRACY` definition propagate
through `larp_core` to every target using `prof.h`. On Windows it links
`ws2_32` and `dbghelp`.

## Capture from Linux with the game under Wine/Proton

Build Tracy's capture and CSV export tools natively (Linux; separate build
folders, outside the game build):

```sh
cmake -S third_party/tracy/capture  -B /tmp/tracy-tools/capture  -DCMAKE_BUILD_TYPE=Release
cmake -S third_party/tracy/csvexport -B /tmp/tracy-tools/csvexport -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/tracy-tools/capture  -j4
cmake --build /tmp/tracy-tools/csvexport -j4
```

`tracy-capture` connects to the client's localhost port 8086. Because the
client is built `TRACY_ON_DEMAND`, it does not collect or send profiling data
until a capture connects, though it still sends UDP discovery broadcasts on
port 8086 while running. Start the capture while the game is flying (or just
before):

```sh
/tmp/tracy-tools/capture/tracy-capture -o run.tracy -a 127.0.0.1 -s 60
```

`-s 60` records for 60 seconds; add `-f` to overwrite an existing file. Then
turn the trace into per-zone totals as text:

```sh
/tmp/tracy-tools/csvexport/tracy-csvexport run.tracy > zones.csv
```

The CSV has one row per zone name (source file/line, `total_ns`,
`total_perc`, counts, min/avg/max). Add `-e` for self time, `-f <substring>`
to filter zone names, or `-u` to unwrap per-event rows.
