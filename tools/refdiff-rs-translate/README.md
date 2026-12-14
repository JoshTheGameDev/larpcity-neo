# refdiff-rs-translate: the C++ translator against the released Rust, case by case

This tool runs Neo's patched Rust translator (the released `larp-shader`) over the `refdiff translate` cases and
prints the same lines as `refdiff translate` (tools/refdiff_lower.cpp): each translation's fields, with its DXIL
as length and FNV-1a hash. `run.cmake` builds it and compares its output line by line, line ends ignored, with
the committed goldens and, if asked, with a C++ `refdiff`.

The goldens of `refdiff_translate*` were recorded from the Rust, but that Rust side is not in this tree. With
this tool anyone with the Rust source can check the C++ translator against it, for the release or for the AMD
line, and record a golden from it.

It is a tool to run by hand. The CMake build and `ctest` don't use it, and the native build still needs no
cargo.

## What it needs

- cargo through rustup with the toolchain `cmake/RustGpu.cmake` pins (`1.98.1`), git, CMake 3.28 or newer;
- the Rust source: `git submodule update --init third_party/larp` (the released source at 06c7b857), or,
  for the AMD line, a checkout of the released AMD source (`v1.2.4-amd`, 15c6efcd);
- a clean `LARP_*` environment. The script warns about any it sees, because the goldens use the defaults.
  The two host selectors (`LARP_REFDIFF_HOST_NVIDIA`, `LARP_REFDIFF_HOST_AMD`) are the exception: each run
  sets or unsets them itself, whatever the environment has.
- `WORK` is the tool's own folder (the copy, its archive, the manifests, the build and the outputs). The source
  must not be inside it.
- cargo runs offline, as for the Rust GPU layer. If it reports a missing crate, run the fetch command it
  prints once and retry.

## Commands

Run these from the repository root in an x64 Native Tools prompt:

```bat
git submodule update --init third_party/larp
cmake -DWORK=build/refdiff-rs -P tools/refdiff-rs-translate/run.cmake
```

That compares the Rust with the committed goldens. To compare it with the C++ as well, build `refdiff` first:

```bat
cmake -S . -B build/nvidia -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLARP_CPP_GPU=ON -DLARP_RUST_GPU=OFF -DNEO_RELEASE=OFF
cmake --build build/nvidia --target refdiff
cmake -DWORK=build/refdiff-rs -DREFDIFF=build/nvidia/refdiff.exe -P tools/refdiff-rs-translate/run.cmake
```

The AMD line:

```bat
git clone --branch v1.2.4-amd https://github.com/larpcity/larp.git ../larp-amd
cmake -S . -B build/amd -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLARP_CPP_GPU=ON -DLARP_RUST_GPU=OFF -DLARP_RUST_SRC=amd -DNEO_RELEASE=OFF
cmake --build build/amd --target refdiff
cmake -DWORK=build/refdiff-rs -DSOURCE=amd -DLARP_SRC=../larp-amd -DREFDIFF=build/amd/refdiff.exe -P tools/refdiff-rs-translate/run.cmake
```

On Linux, use a native `refdiff` or pass a Windows build through Wine, for example
`-DREFDIFF="wine64;build/refdiff.exe"`. Setting `-DWORK` to a build root shares the patched copy
(`<WORK>/ffi-src-<source>`) with the Rust GPU layer.

## What it does

1. Copies the source and applies `patches/rust/series.<source>` with Neo's own function
   (`cmake/RustPatches.cmake`), so the copy, its key and the refusal of a patch that doesn't apply are the
   same. It refuses a `WORK` where that copy would be, or would hold, the source or this tree, and a non-empty
   folder at the copy's place that isn't such a copy.
2. Builds the harness against that copy's `larp-shader`. It writes a manifest in
   `<WORK>/refdiff-rs-manifest-<source>` with this folder's `Cargo.toml` paths replaced and the source's
   `Cargo.lock` beside it.
3. Runs the cases of the translate tests:

   | output | cases | host |
   |---|---|---|
   | `translate` | `tests/unit/translate_cases_500.txt` | none; for `SOURCE=amd`, the Rust's AMD host |
   | `translate_nvidia` | the same | `LARP_REFDIFF_HOST_NVIDIA=1` (release only) |
   | `translate_rcp` | `tests/unit/translate_rcp_cases_400.txt` | as `translate` |

4. Compares each output with the committed golden of that test. For `SOURCE=amd` that's `<name>.amd.txt` where
   there is one; a missing release golden is a failure. With `-DREFDIFF`, it also compares each output with
   `refdiff translate` of the same cases in the same environment. It prints `same`, or how many lines differ and
   the first cases that do. It exits non-zero if anything differs. When nothing could be compared (`SOURCE=amd`
   with no AMD golden and no `-DREFDIFF`), it only writes the outputs and says so. The outputs stay in
   `<WORK>/refdiff-rs-<source>/` for `fc` or `diff`.

Both translators use LARP_REFDIFF_HOST_AMD=1 for the AMD comparison. Use a C++ refdiff
built from this revision or newer. For both AMD and NVIDIA, the C++ comparison sets `LARP_DXIL_LAYOUT=original`
to match the released reference. This only affects the comparison process. CTest checks the current
NVIDIA layout separately in `refdiff_translate_nvidia_wave64`.

## What it does not do

- It changes no golden and no test. A difference has to be read case by case: it may be a port bug or a
  deliberate divergence.
- It covers `translate` only, not `emit lower`, `emit io` or the GPU modules.
- The release source has no AMD host setter and the AMD source has no NVIDIA one. Asking either one for the
  other's host stops the harness (exit 3) rather than printing a release translation under that name.
- The committed goldens come from the patched source (`translate_rcp_golden.txt` needs upstream/0101, and the
  NVIDIA host needs upstream/0105), so it doesn't support `-DLARP_RUST_PATCHES=OFF`.
