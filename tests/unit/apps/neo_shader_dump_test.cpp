// neo_shader_dump on a container that parses successfully but holds a native
// program whose GFX10 code decode rejects: the command fails with the
// diagnostic on stderr and writes no program output for it to stdout.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <vector>

#include <fcntl.h>
#include <io.h>
#include <windows.h>

#include "check.h"

#define main neo_shader_dump_main
#include "../../../tools/neo_shader_dump.cpp"
#undef main

namespace {

namespace fs = std::filesystem;

void put_u32(std::vector<u8>& out, u32 v) {
  for (int i = 0; i < 4; ++i) out.push_back(static_cast<u8>(v >> (8 * i)));
}
void put_u64(std::vector<u8>& out, u64 v) {
  for (int i = 0; i < 8; ++i) out.push_back(static_cast<u8>(v >> (8 * i)));
}
void set_u32(std::vector<u8>& out, usize at, u32 v) {
  for (int i = 0; i < 4; ++i) out[at + i] = static_cast<u8>(v >> (8 * i));
}
void set_u64(std::vector<u8>& out, usize at, u64 v) {
  for (int i = 0; i < 8; ++i) out[at + i] = static_cast<u8>(v >> (8 * i));
}

// A zlib stream with one stored deflate block and its Adler-32.
std::vector<u8> stored_zlib(const std::vector<u8>& raw) {
  std::vector<u8> out = {0x78, 0x01, 0x01};
  const u16 len = static_cast<u16>(raw.size());
  const u16 nlen = static_cast<u16>(~len);
  out.push_back(static_cast<u8>(len));
  out.push_back(static_cast<u8>(len >> 8));
  out.push_back(static_cast<u8>(nlen));
  out.push_back(static_cast<u8>(nlen >> 8));
  out.insert(out.end(), raw.begin(), raw.end());
  u32 a = 1;
  u32 b = 0;
  for (const u8 x : raw) {
    a = (a + x) % 65521;
    b = (b + a) % 65521;
  }
  const u32 adler = (b << 16) | a;
  for (int s = 24; s >= 0; s -= 8) out.push_back(static_cast<u8>(adler >> s));
  return out;
}

// A DXBC container with one DXIL part and an XDAT entry whose one compute
// program has the native code word 0xC0000000. Its top bits (w >> 26 == 0x30)
// hit the default of instruction()'s encoding switch, so gfx10::decode
// rejects it with "unknown encoding" (src/shader/gfx10.cpp:354).
std::vector<u8> decode_error_container() {
  constexpr u64 kAbsent = 0xDEAD'BEEF'DEAD'BEEF;
  constexpr usize kRecord = 0x68;
  constexpr usize kCode = 0xf0;
  std::vector<u8> payload(kCode + 4, 0);
  set_u64(payload, 0, 6);
  for (const usize at : {usize{0x08}, usize{0x10}, usize{0x18}, usize{0x20},
                         usize{0x28}, usize{0x30}, usize{0x48}})
    set_u64(payload, at, kAbsent);
  set_u64(payload, 0x60, kRecord);
  set_u64(payload, kRecord, kCode);
  set_u64(payload, kRecord + 8, 4);
  set_u32(payload, kRecord + 0x14, 0);
  set_u32(payload, kRecord + 0x50, 0);
  set_u32(payload, kCode, 0xC000'0000u);

  std::vector<u8> fssm;
  fssm.insert(fssm.end(), {'F', 'S', 'S', 'M'});
  put_u32(fssm, 0x101);
  put_u64(fssm, payload.size());
  fssm.insert(fssm.end(), payload.begin(), payload.end());
  const std::vector<u8> packed = stored_zlib(fssm);

  std::vector<u8> blob;
  blob.insert(blob.end(), {'X', 'B', 'C', 'H'});
  put_u32(blob, 3);
  put_u64(blob, packed.size());
  put_u64(blob, fssm.size());
  blob.insert(blob.end(), packed.begin(), packed.end());

  std::vector<u8> part(0x18, 0);
  part.insert(part.end(), {'X', 'D', 'A', 'T'});
  put_u32(part, 1);
  put_u32(part, 0);
  put_u32(part, 0x0d);
  put_u32(part, 0);
  put_u32(part, 0);
  set_u32(part, 0x28, static_cast<u32>(part.size()));
  set_u32(part, 0x2c, static_cast<u32>(blob.size()));
  part.insert(part.end(), blob.begin(), blob.end());

  std::vector<u8> container;
  container.insert(container.end(), {'D', 'X', 'B', 'C'});
  container.insert(container.end(), 16, 0);
  container.insert(container.end(), {1, 0, 0, 0});
  put_u32(container, 0);
  put_u32(container, 1);
  put_u32(container, 0x24);
  container.insert(container.end(), {'D', 'X', 'I', 'L'});
  put_u32(container, static_cast<u32>(part.size()));
  container.insert(container.end(), part.begin(), part.end());
  set_u32(container, 0x18, static_cast<u32>(container.size()));
  return container;
}

void write_bytes(const fs::path& path, std::span<const u8> bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

std::string read_text(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

struct RunResult {
  int status = -1;
  std::string out;
  std::string err;
};

RunResult run_capturing(const fs::path& input, const fs::path& folder) {
  const fs::path out_path = folder / "neo_shader_dump_stdout.txt";
  const fs::path err_path = folder / "neo_shader_dump_stderr.txt";
  std::fflush(stdout);
  std::fflush(stderr);
  const int saved_out = _dup(_fileno(stdout));
  const int saved_err = _dup(_fileno(stderr));
  FILE* out_file = nullptr;
  FILE* err_file = nullptr;
  const bool redirected = saved_out >= 0 && saved_err >= 0 &&
                          _wfreopen_s(&out_file, out_path.c_str(), L"wb", stdout) == 0 &&
                          _wfreopen_s(&err_file, err_path.c_str(), L"wb", stderr) == 0;
  RunResult result;
  if (redirected) {
    std::string arg = input.string();
    char* argv[] = {const_cast<char*>("neo_shader_dump"), arg.data(), nullptr};
    result.status = run(2, argv);
    std::fflush(stdout);
    std::fflush(stderr);
  }
  if (saved_out >= 0) {
    _dup2(saved_out, _fileno(stdout));
    _close(saved_out);
  }
  if (saved_err >= 0) {
    _dup2(saved_err, _fileno(stderr));
    _close(saved_err);
  }
  _setmode(_fileno(stdout), _O_TEXT);
  _setmode(_fileno(stderr), _O_TEXT);
  if (!redirected) return result;
  result.out = read_text(out_path);
  result.err = read_text(err_path);
  return result;
}

}  // namespace

TEST(neo_shader_dump_native_decode_error_fails) {
  const std::vector<u8> bytes = decode_error_container();
  const auto container = s::Container::parse(bytes);
  REQUIRE(container.has_value());
  const s::Part* const part = container->part(s::fourcc::kDxil);
  REQUIRE(part != nullptr);
  const auto programs = s::native_programs(part->data);
  REQUIRE(programs.has_value());
  REQUIRE(programs->size() == 1);
  const auto decoded = g::decode((*programs)[0].code);
  REQUIRE(!decoded.has_value());
  CHECK(decoded.error().offset == 0);
  CHECK(decoded.error().reason == "unknown encoding");

  const fs::path folder = check::temp_dir();
  const fs::path input = folder / "decode_error.cdxil";
  write_bytes(input, bytes);
  const RunResult result = run_capturing(input, folder);
  CHECK(result.status != 0);
  CHECK(result.err.find("decode error at offset 0x0: unknown encoding\n") != std::string::npos);
  CHECK(result.out.empty());
}
