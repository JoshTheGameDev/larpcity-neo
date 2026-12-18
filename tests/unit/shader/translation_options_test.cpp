// Small native programs through SSA, structurisation and DXIL emission.
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <expected>
#include <initializer_list>
#include <set>
#include <string>
#include <vector>

#include "check.h"
#include "larp/core/hash.h"
#include "larp/shader/emit/compact_half.h"
#include "larp/shader/emit/lower.h"
#include "larp/shader/emit/shader.h"
#include "larp/shader/emit/validator.h"

#ifdef _WIN32
#include <windows.h>
#include <wrl/client.h>
#include <dxcapi.h>
#endif

namespace {
using namespace larp;
namespace sh = larp::shader;
namespace em = sh::emit;
using Options = em::TranslationOptions;
using Words = std::vector<u32>;

constexpr Options kCompact{.compact_half = true};
constexpr Options kFast{.fast_minmax = true};
constexpr Options kLegacy{.fast_legacy_mul = true};
constexpr Options kCounts{.mesh_counts = true};
constexpr Options kConvert{.native_f16 = true, .supports_f16 = true, .convert_half = true};
constexpr Options kNative{.native_f16 = true, .supports_f16 = true};

std::expected<std::vector<u8>, sh::ShaderError> translate_result(Words words, Options options, bool mesh = false,
                                                                 u32 threads = 4, bool wave64 = false,
                                                                 const sh::ComputeIo* compute = nullptr) {
  sh::NativeProgram native;
  native.stage = mesh ? sh::HwStage::Ms : sh::HwStage::Ps;
  native.vgprs = 8;
  native.wave64 = wave64;
  std::vector<em::container::SigElement> inputs, outputs;
  if (compute) {
    native.stage = sh::HwStage::Cs;
    native.io = *compute;
  } else if (mesh) {
    native.io = sh::MeshIo{.outputs = {}, .threads = threads, .max_vertices = 128,
                           .max_primitives = 128, .topology = 2};
    outputs.push_back({"SV_Position", 0, 3, 9, 0, 0, 0, 4});
  } else {
    native.io = sh::PsIo{.inputs = {}, .input_addr = 0x300, .patches = {}};
    inputs.push_back({"SV_Position", 0, 3, 9, 4, 0, 0, 4});
    outputs.push_back({"SV_Target", 0, 16, 9, 0, 0, 0, 1});
    words.insert(words.end(), {0xf800'1801, 2});  // exp mrt0, v2
  }
  words.push_back(0xbf81'0000);
  native.code.resize(words.size() * 4);
  std::memcpy(native.code.data(), words.data(), native.code.size());
  const auto error = [](const sh::ShaderError& e) { return std::unexpected(e); };
  const auto p = sh::ir::build(native.code, wave64, native.vgprs);
  if (!p) return error(p.error());
  const auto st = sh::structure::structure(*p);
  if (!st) return error(st.error());
  const auto res = sh::resource::track(*p, native.layout, native.stage, &*st);
  if (!res) return error(res.error());
  const auto io = sh::io::raise(*p, native);
  if (!io) return error(io.error());
  const em::lower::Parts parts{native, *p, *st, *io, *res, inputs, outputs, {}, 0, options};
  auto out = em::lower::lower(parts);
  if (!out) return error(out.error());
#ifdef _WIN32
  static auto validator = em::Validator::load(em::Validator::default_path());
  if (validator) {
    auto copy = out->dxil;
    auto result = validator->validate(copy);
    if (!result) std::printf("validator %s\n", result.error().c_str());
    CHECK(result.has_value());
  }
#endif
  return out->dxil;
}

std::vector<u8> translate(Words words, Options options, bool mesh = false, u32 threads = 4) {
  auto out = translate_result(std::move(words), options, mesh, threads);
  if (!out) {
    std::printf("translation failed %s\n", out.error().message().c_str());
    CHECK(false);
    return {};
  }
  return std::move(*out);
}

// Compare the relevant instructions as well as the complete container hashes.
void instructions(const std::vector<u8>& bytes, std::string_view present, std::string_view absent,
                  std::initializer_list<std::string_view> extra = {}) {
#ifdef _WIN32
  using Microsoft::WRL::ComPtr;
  const auto path = em::Validator::default_path();
  if (!path) return;
  static const HMODULE dll = LoadLibraryW((std::filesystem::path(*path).parent_path() / L"dxcompiler.dll").c_str());
  REQUIRE(dll);
  const auto create = reinterpret_cast<DxcCreateInstanceProc>(
      reinterpret_cast<void*>(GetProcAddress(dll, "DxcCreateInstance")));
  REQUIRE(create);
  ComPtr<IDxcCompiler3> compiler;
  REQUIRE(SUCCEEDED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler))));
  const DxcBuffer input{bytes.data(), bytes.size(), 0};
  ComPtr<IDxcResult> result;
  REQUIRE(SUCCEEDED(compiler->Disassemble(&input, IID_PPV_ARGS(&result))) && result);
  ComPtr<IDxcBlob> text;
  REQUIRE(SUCCEEDED(result->GetResult(&text)) && text);
  const std::string_view listing(static_cast<const char*>(text->GetBufferPointer()), text->GetBufferSize());
  CHECK(listing.contains(present));
  for (const auto pattern : extra) CHECK(listing.contains(pattern));
  CHECK(!listing.contains(absent));
#else
  (void)bytes;
  (void)present;
  (void)absent;
  (void)extra;
#endif
}

void golden(const char* name, const std::vector<u8>& bytes) {
  const auto hash = to_hex(blake3_128(bytes));
  std::printf("golden %s %.32s\n", name, hash.data());
  CHECK(!bytes.empty());
}

// GroupId.x in s0 supplies a byte address. Five 512-byte granules give
// 640 guest words. Store both result registers at a fixed address so
// even a read's second word and the untouched D16 half stay live.
TEST(translation_lds_group_bounds) {
  const sh::ComputeIo cs{.rsrc2 = (5u << 15) | (1u << 7), .threads = {32, 1, 1}};
  const auto program = [](u32 op, u32 operands, u32 offset) {
    return Words{0x7e02'0200,                         // v_mov_b32 v1, s0
                 0x7e04'02ff, 0x1234'5678,            // v_mov_b32 v2, literal
                 0x7e06'0281,                         // v_mov_b32 v3, 1
                 0x7e08'0290,                         // v_mov_b32 v4, 16
                 0xd800'0000 | (op << 18) | offset, operands,
                 0xd934'0000, 0x0000'0204};           // ds_write_b64 v4, v[2:3]
  };
  const auto check_ds = [&](u32 op, u32 operands, std::string_view operation) {
    auto bytes = translate_result(program(op, operands, 4), {}, false, 32, false, &cs);
    if (!bytes) std::printf("DS op %x failed %s\n", op, bytes.error().message().c_str());
    REQUIRE(bytes.has_value());
    // Test unsigned bounds and addition overflow (0xfffffffc + 4).
    instructions(*bytes, "icmp ult i32", "icmp slt i32", {", 640", "icmp uge i32", "br i1", operation});
  };
  check_ds(0x36, 0x0200'0001, "load i32");       // read_b32
  check_ds(0x76, 0x0200'0001, "load i32");       // read_b64
  check_ds(0x4d, 0x0000'0201, "store i32");      // write_b64
  check_ds(0xa6, 0x0200'0001, "and i32");        // read_u16_d16
  check_ds(0xa7, 0x0200'0001, "shl i32");        // read_u16_d16_hi
  check_ds(0x1e, 0x0000'0201, "atomicrmw and");  // write_b8
  check_ds(0x1f, 0x0000'0201, "atomicrmw or");   // write_b16
  check_ds(0x20, 0x0200'0301, "atomicrmw add");  // add_rtn_u32
  check_ds(0x30, 0x0203'0201, "cmpxchg");        // cmpst_rtn_b32
  check_ds(0x33, 0x0200'0301, "cmpxchg");        // max_rtn_f32

  // A lane index alone must not acquire a workgroup guard.
  auto lane = program(0x36, 0x0200'0001, 4);
  lane.front() = 0x7e02'0300;  // v_mov_b32 v1, v0
  auto local = translate_result(lane, {}, false, 32, false, &cs);
  REQUIRE(local.has_value());
  instructions(*local, "load i32", "icmp uge i32");

  auto zero = cs;
  zero.rsrc2 = 1u << 7;
  auto bad = translate_result(program(0x36, 0x0200'0001, 0), {}, false, 32, false, &zero);
  REQUIRE(!bad);
  CHECK(bad.error().message().contains("LDS the program does not allocate"));
}

TEST(translation_option_keys) {
  std::set<std::array<u8, 32>> keys;
  for (const auto options : {Options{}, Options{.table_bounds = true}, kCompact, kFast, kLegacy, kCounts, kNative, kConvert, Options{.sdk_layout = true},
                             Options{.native_f16 = true}}) {
    const auto digest = em::by_hash::detail::rules_digest(nullptr, {}, 0, false, em::by_hash::scoped_digests(),
                                                          nullptr, &options);
    CHECK(keys.insert(digest).second);
  }
}

TEST(translation_table_bounds) {
  using S = em::shader::Shader;
  constexpr u64 reach = em::shader::kConstantsReach;
  CHECK(S::shared_row_bound(0));
  CHECK(S::shared_row_bound(4092));
  CHECK(!S::shared_row_bound(4093));
  CHECK(!S::shared_row_bound(0xffff'ffffu));
  for (u32 row = 0; row < 4096; ++row) {
    CHECK(S::shared_row_bound(row) == (reach + 16 * row <= 0x7fff'ffc0u));
  }
}

TEST(translation_minmax) {
  struct Restore {
    em::HostVendor vendor = em::host_vendor();
    ~Restore() { em::set_host_vendor(vendor); }
  } restore;
  const auto digest = [] {
    return em::by_hash::detail::rules_digest(nullptr, {}, 0, false, em::by_hash::scoped_digests(), nullptr, &kFast);
  };
  em::set_host_nvidia(false);
  const auto other = digest();
  // Export the raw result, including the zero sign.
  for (u32 op : {0x2004'0300u, 0x1e04'0300u, 0x7204'0300u, 0x7404'0300u}) {
    const Words program{op};
    em::set_host_nvidia(false);
    const auto fixed = translate(program, {});
    CHECK(translate(program, kFast) == fixed);
    em::set_host_nvidia(true);
    CHECK(digest() != other);
    CHECK(translate(program, {}) == fixed);
    const auto fast = translate(program, kFast);
    CHECK(fixed != fast);
    if (op == 0x2004'0300u) {
      instructions(fixed, "select i1", "binary.f32(i32 36,");
      instructions(fast, "binary.f32(i32 35,", "select i1");
      golden("max_off", fixed);
      golden("max_on", fast);
    }
  }
}

TEST(translation_fast_legacy_mul) {
  struct Restore {
    em::HostVendor vendor = em::host_vendor();
    ~Restore() { em::set_host_vendor(vendor); }
  } restore;
  const auto digest = [] {
    return em::by_hash::detail::rules_digest(nullptr, {}, 0, false, em::by_hash::scoped_digests(), nullptr, &kLegacy);
  };
  em::set_host_nvidia(false);
  const auto other = digest();
  // v_mul_legacy_f32 v2, v0, v1 and v_mac_legacy_f32 v2, v0, v1.
  for (u32 op : {0x0e04'0300u, 0x0c04'0300u}) {
    const Words program{op};
    em::set_host_nvidia(false);
    const auto exact = translate(program, {});
    // Off, or on another host: the zero tests stay (`Lower::legacy_mul`).
    CHECK(translate(program, kLegacy) == exact);
    instructions(exact, "fcmp oeq", "binary.f32(");
    em::set_host_nvidia(true);
    CHECK(digest() != other);
    CHECK(translate(program, {}) == exact);
    const auto fast = translate(program, kLegacy);
    CHECK(fast != exact);
    instructions(fast, "fmul float", "fcmp oeq");
    if (op == 0x0e04'0300u) {
      golden("legacy_mul_off", exact);
      golden("legacy_mul_on", fast);
    }
  }
  // A source times itself is already the plain product either way.
  const Words square{0x0e04'0100u};  // v_mul_legacy_f32 v2, v0, v0
  CHECK(translate(square, kLegacy) == translate(square, {}));
}

TEST(translation_mesh_counts) {
  // m0 = 4 vertices and 1 primitive. Export all four positions,
  // then only thread 0 exports triangle (0,1,2).
  const Words program{0xbefc'03ff, 0x1004, 0xbf90'0009,
                      0x7e00'02f2, 0x7e02'02ff, 0x0020'0400,
                      0xf800'00cf, 0, 0xd765'0002, 0x0001'00c1,
                      0x7da8'0481, 0xf800'0941, 1};
  const auto off = translate(program, {}, true);
  const auto on = translate(program, kCounts, true);
  CHECK(off != on);
  constexpr auto small_counts = "setMeshOutputCounts(i32 168, i32 4, i32 1)";
  constexpr auto full_counts = "setMeshOutputCounts(i32 168, i32 128, i32 128)";
  instructions(off, full_counts, small_counts);
  instructions(on, small_counts, full_counts);
  golden("mesh_off", off);
  golden("mesh_on", on);
  for (u32 bad : {0x1003u, 0x2004u, 0x1005u, 0x81004u}) {
    auto changed = program;
    changed[1] = bad;
    CHECK(translate(changed, {}, true) == translate(changed, kCounts, true));
  }
  // Four waves. Add the wave base (s3 >> 19) to the per-wave count.
  auto multi = program;
  multi[1] = 0x1080;
  multi.insert(multi.begin() + 10, {0x9004'9303, 0x4a04'0404});
  const auto reduced = translate(multi, kCounts, true, 128);
  CHECK(reduced != translate(multi, {}, true, 128));
  instructions(reduced, "setMeshOutputCounts(i32 168, i32 128, i32 1)", full_counts);
  // Without that add each wave exports its first lane. A single
  // primitive would discard three of those exports.
  multi.erase(multi.begin() + 10, multi.begin() + 12);
  CHECK(translate(multi, kCounts, true, 128) == translate(multi, {}, true, 128));
  auto missing = program;
  missing[2] = 0xbf80'0000;
  CHECK(translate(missing, {}, true) == translate(missing, kCounts, true));
  auto twice = program;
  twice.insert(twice.begin() + 3, 0xbf90'0009);
  CHECK(translate(twice, {}, true) == translate(twice, kCounts, true));
}

TEST(translation_compact_half) {
  using Bin = em::bitcode::Bin;
  const auto narrow = [](u32 bits, bool rtz) {
    return em::lower::compact_half_bits(bits, rtz, [](u32 x) { return x; },
        [](Bin op, u32 x, u32 y) -> u32 {
          switch (op) {
            case Bin::And: return x & y;
            case Bin::Or: return x | y;
            case Bin::Add: return x + y;
            case Bin::Sub: return x - y;
            case Bin::Shl: return x << y;
            case Bin::LShr: return x >> y;
            default: CHECK(false); return 0;
          }
        }, [](u32 x, u32 y, u32 left, u32 right) { return x > y ? left : right; });
  };
  // Every positive finite half and its successor are exact in binary32.
  // Include the virtual successor of 65504 for the overflow midpoint.
  const auto wide = [](u32 h) {
    const int exponent = static_cast<int>(h >> 10);
    return std::ldexp(static_cast<float>((h & 1023u) + (exponent ? 1024u : 0u)),
                      exponent ? exponent - 25 : -24);
  };
  for (u32 sign : {0u, 0x8000u}) {
    const u32 top = sign << 16;
    for (u32 h = 0; h < 0x7c00u; ++h) {
      const float a = wide(h), b = wide(h + 1);
      const u32 mid = std::bit_cast<u32>((a + b) * 0.5f);
      const u32 lo = sign | h;
      REQUIRE(narrow(top | std::bit_cast<u32>(a), false) == lo);
      REQUIRE(narrow(top | std::bit_cast<u32>(a), true) == lo);
      REQUIRE(narrow(top | (mid - 1), false) == lo);
      REQUIRE(narrow(top | mid, false) == lo + (h & 1u));
      REQUIRE(narrow(top | (mid + 1), false) == lo + 1);
      REQUIRE(narrow(top | (std::bit_cast<u32>(b) - 1), true) == lo);
    }
    for (bool rtz : {false, true}) {
      REQUIRE(narrow(top | 1u, rtz) == sign);
      REQUIRE(narrow(top | 0x7f7fffffu, rtz) == sign + (rtz ? 0x7bffu : 0x7c00u));
      REQUIRE(narrow(top | 0x7f800000u, rtz) == sign + 0x7c00u);
      for (u32 i = 0; i < 1024; ++i)
        REQUIRE(narrow(top | 0x7f800001u | (i << 13), rtz) == (sign | 0x7e00u | i));
    }
  }
  // Count emitted operations before the optimizer. No separate exponent
  // shift or add is needed, and only truncation has a separate infinity test.
  for (bool rtz : {false, true}) {
    unsigned shifts = 0, adds = 0, selects = 0;
    (void)em::lower::compact_half_bits(0u, rtz, [](u32 x) { return x; },
        [&](Bin op, u32, u32) {
          shifts += op == Bin::Shl;
          adds += op == Bin::Add;
          return 0u;
        }, [&](u32, u32, u32, u32) {
          ++selects;
          return 0u;
        });
    CHECK(shifts <= (rtz ? 0u : 1u));
    CHECK(adds <= (rtz ? 0u : 2u));
    CHECK(selects <= (rtz ? 6u : 5u));
  }
  for (const Words& program : {Words{0x6404'0300}, Words{0xbfa4'000c, 0x6404'0300}}) {
    const auto standard = translate(program, {});
    const auto compact = translate(program, kCompact);
    CHECK(standard != compact);
  }
}

TEST(translation_convert_half) {
  struct Restore {
    em::HostVendor vendor = em::host_vendor();
    ~Restore() { em::set_host_vendor(vendor); }
  } restore;
  for (const Words& op : {Words{0x6404'0300}, Words{0xcc0e'4002, 0x1c02'0300}}) {
    for (const bool zero : {false, true}) {
      Words program = op;
      if (zero) program.insert(program.begin(), 0xbfa4'000c);
      em::set_host_nvidia(false);
      CHECK(translate(program, kConvert) == translate(program, {}));
      em::set_host_nvidia(true);
      Options no_caps = kConvert;
      no_caps.supports_f16 = false;
      CHECK(translate(program, no_caps) == translate(program, {}));
      const auto converted = translate(program, kConvert);
      const auto cast = "fptrunc float";
      const auto legacy = "legacyF32ToF16(i32 130";
      instructions(converted, zero ? legacy : cast, zero ? cast : legacy);
      instructions(converted, "legacyF16ToF32", "fadd half");
    }
  }
}

TEST(translation_native_half) {
  // add, subtract, reverse subtract, multiply, FMA, and both halves
  // of packed add, multiply and FMA. Inputs are runtime position bits.
  const Words programs[] = {{0x6404'0300}, {0x6604'0300}, {0x6804'0300}, {0x6a04'0300},
                            {0xd74b'0002, 0x0402'0300}, {0xcc0f'0002, 0x1802'0300},
                            {0xcc10'0002, 0x1802'0300}, {0xcc0e'4002, 0x1c02'0300}};
  for (const auto& program : programs) {
    const auto off = translate(program, {});
    const auto on = translate(program, kNative);
    CHECK(off != on);
    const auto container = sh::Container::parse(on);
    REQUIRE(container.has_value());
    const auto* flags = container->part(sh::fourcc::kSfi0);
    REQUIRE(flags && flags->data.size() == 8);
    CHECK((flags->data[2] & 4) != 0);
    CHECK(translate(program, Options{.native_f16 = true}) == off);
    if (program == programs[0] || program == programs[7]) {
      const auto native = program == programs[0] ? "fadd half" : "tertiary.f16(i32 46,";
      instructions(off, "legacyF16ToF32", native);
      instructions(on, native, "fast half");
      instructions(on, "fptrunc float", "fpext float");
      golden("half_off", off);
      golden("half_on", on);
    }
    auto rtz = program;
    rtz.insert(rtz.begin(), 0xbfa4'000c);
    CHECK(translate(rtz, {}) == translate(rtz, kNative));
  }
  // Directed rounding, an unknown MODE write and an output clamp.
  for (u32 mode : {0xbfa4'0004u, 0xbfa4'0008u, 0xb980'0881u}) {
    const Words changed{mode, 0x6404'0300};
    CHECK(translate(changed, {}) == translate(changed, kNative));
  }
  const Words clamp{0xd74b'8002, 0x0402'0300};
  CHECK(translate(clamp, {}) == translate(clamp, kNative));
  const Words min16{0x7404'0300};
  CHECK(translate(min16, {}) == translate(min16, kNative));
}
constexpr u32 hwreg(u32 id, u32 offset, u32 width) { return id | offset << 6 | (width - 1) << 11; }
Words set_mode(u32 offset, u32 width, u32 value) {
  return {0xba80'0000u | hwreg(1, offset, width), value};
}
Words concat(Words a, const Words& b) {
  a.insert(a.end(), b.begin(), b.end());
  return a;
}
constexpr u32 kNop = 0xbf80'0007;
// v_med3_f32 v2, v1, v2, v3 (or, with constant operands, v2, 1.0, -1.0, v1), and the same with MUL:2, CLAMP, NEG.
Words med3(u32 s0, u32 s1, u32 s2, u32 extra_high = 0, u32 extra_low = 0) {
  return {0xd557'0002u | extra_low, s0 | s1 << 9 | s2 << 18 | extra_high};
}
constexpr u32 kVgpr = 256, kOne = 242, kNegOne = 243;
constexpr u32 kMul2 = 1u << 27, kNeg0 = 1u << 29, kClamp = 1u << 15;

TEST(translation_med3_ieee_follows_explicit_fixed_writes) {
  const std::array<std::array<u32, 3>, 2> sets{{{kVgpr + 1, kVgpr + 2, kVgpr + 3}, {kOne, kNegOne, kVgpr + 1}}};
  for (const auto& operands : sets) {
    const auto body = [&](const Words& prefix, u32 high = 0, u32 low = 0) {
      return concat(prefix, med3(operands[0], operands[1], operands[2], high, low));
    };
    const auto untouched = translate(body({}), {});
    CHECK(untouched == translate(body(concat(set_mode(9, 1, 0), {kNop})), {}));
    const auto enabled = translate(body(concat(set_mode(9, 1, 1), {kNop})), {});
    CHECK(untouched != enabled);
    CHECK(enabled == translate(body(concat(set_mode(8, 2, 2), {kNop})), {}));
    CHECK(enabled != translate(body(concat(set_mode(9, 1, 1), {kNop}), kNeg0), {}));
  }
  const auto enabled = concat(set_mode(9, 1, 1), {kNop});
  const auto dynamic = [&](const Words& prefix, u32 high = 0, u32 low = 0) {
    return translate(concat(prefix, med3(kVgpr + 1, kVgpr + 2, kVgpr + 3, high, low)), {});
  };
  // GFX10 ignores OMOD while IEEE is set, and CLAMP still applies.
  CHECK(dynamic({}) != dynamic({}, kMul2));
  CHECK(dynamic(enabled) == dynamic(enabled, kMul2));
  CHECK(dynamic(enabled) != dynamic(enabled, 0, kClamp));
  CHECK(dynamic(enabled, 0, kClamp) == dynamic(enabled, kMul2, kClamp));
}

TEST(translation_med3_ieee_runtime_mode) {
  // s_mov_b32 s3, 1; s_setreg_b32 hwreg(HW_REG_MODE, 9, 1), s3; s_nop 7.
  const Words runtime{0xbe83'0381, 0xb983'0000u | hwreg(1, 9, 1), kNop};
  const Words operands = med3(kVgpr + 1, kVgpr + 2, kVgpr + 3);
  const Words scaled = med3(kVgpr + 1, kVgpr + 2, kVgpr + 3, kMul2);
  const auto off = translate(operands, {});
  const auto on = translate(concat(concat(set_mode(9, 1, 1), {kNop}), operands), {});
  const auto picked = translate(concat(runtime, operands), {});
  CHECK(picked != off && picked != on);
  // The disabled arm still scales by OMOD where the enabled one does not.
  CHECK(picked != translate(concat(runtime, scaled), {}));
  // s_getreg_b32 s6, hwreg(HW_REG_MODE, 9, 1); v_mov_b32 v2, s6.
  const Words readback{0xb906'0000u | hwreg(1, 9, 1), 0x7e04'0206};
  const auto read = translate_result(concat(concat(runtime, operands), readback), {});
  CHECK(read.has_value());
  const auto fixed = translate_result(concat(concat(set_mode(9, 1, 1), {kNop}), readback), {});
  CHECK(fixed.has_value());
  CHECK(read != fixed);
}

TEST(translation_mode_ieee_readback_needs_an_explicit_write) {
  const Words readback{0xb906'0000u | hwreg(1, 9, 1), 0x7e04'0206};
  for (const Words& prefix : {Words{}, concat(set_mode(8, 1, 1), {kNop})}) {
    const auto read = translate_result(concat(prefix, readback), {});
    REQUIRE(!read.has_value());
    CHECK(read.error().kind == sh::ShaderError::Unsupported && read.error().reason == "initial HW_REG_MODE.IEEE");
  }
  CHECK(translate_result(concat(concat(set_mode(9, 1, 1), {kNop}), readback), {}).has_value());
  CHECK(translate_result(concat(concat(set_mode(9, 1, 0), {kNop}), readback), {}).has_value());
}
TEST(translation_mode_ieee_in_one_pixel_branch_needs_wave_control) {
  const auto mov = [](u32 dst, u32 src) { return 0x7e00'0200u | dst << 17 | src; };
  const Words ieee_off = concat(set_mode(9, 1, 0), {kNop});
  const Words write_on = concat(set_mode(9, 1, 1), {kNop});
  const Words idle{kNop, kNop, kNop};
  for (const bool wave64 : {false, true}) {
    const auto build = [&](const Words& prefix, const Words& arm, bool read_mode) {
      Words words = prefix;
      for (u32 i = 1; i <= 3; ++i) words.push_back(mov(i, i == 1 ? kNegOne : i == 2 ? kOne : 240));
      // v_mbcnt_lo_u32_b32 v4, -1, 0; keep the lanes whose index exceeds 15, and skip the arm when none remain.
      words.insert(words.end(), {0xd765'0004, 0x0201'00c1, 0x7d82'088f});
      words.insert(words.end(), {wave64 ? 0xbe8c'246au : 0xbe8c'3c6au, 0xbf88'0003});
      words.insert(words.end(), arm.begin(), arm.end());
      words.push_back(wave64 ? 0xbefe'040cu : 0xbefe'030cu);
      const Words med = med3(kVgpr + 1, kVgpr + 2, kVgpr + 3);
      words.insert(words.end(), med.begin(), med.end());
      // s_getreg_b32 s6, hwreg(HW_REG_MODE, 9, 1); v_mov_b32 v2, s6.
      if (read_mode) words.insert(words.end(), {0xb906'0000u | hwreg(1, 9, 1), mov(2, 6)});
      return translate_result(words, {}, false, 4, wave64);
    };
    const auto fallback = build(ieee_off, write_on, false);
    const auto control = build(ieee_off, idle, false);
    REQUIRE(fallback.has_value() && control.has_value());
    CHECK(*fallback == *control);
    const auto exact = build(ieee_off, write_on, true);
    REQUIRE(!exact.has_value());
    CHECK(exact.error().kind == sh::ShaderError::Unsupported && exact.error().reason == em::lower::kIeeeWave);
  }
}

TEST(translation_swizzle_source_type) {
  namespace gf = sh::gfx10;
  // ds_swizzle_b32 takes its source value in the address field, with no data operands.
  gf::Instruction swizzle;
  swizzle.encoding = gf::Encoding::Ds;
  swizzle.opcode = 0x35;
  gf::fields::Ds swizzle_fields;
  swizzle_fields.addr = gf::Operand::vector(5, 1);
  const sh::ir::Inst inst{swizzle, swizzle_fields, {}, {}};
  const std::array source{sh::ir::Reg::v(5)};
  CHECK(em::lower::is_type_neutral_passthrough(inst, source));
  CHECK(!em::lower::is_int_only_consumer(inst, source));
  const std::array other{sh::ir::Reg::v(6)};
  CHECK(!em::lower::is_type_neutral_passthrough(inst, other));
  CHECK(!em::lower::is_int_only_consumer(inst, other));

  // ds_bpermute_b32 keeps its address in addr and its source value in data.
  gf::Instruction permute;
  permute.encoding = gf::Encoding::Ds;
  permute.opcode = 0xb3;
  gf::fields::Ds permute_fields;
  permute_fields.addr = gf::Operand::vector(5, 1);
  permute_fields.data.push_back(gf::Operand::vector(6, 1));
  const sh::ir::Inst permute_inst{permute, permute_fields, {}, {}};
  const std::array data{sh::ir::Reg::v(6)};
  CHECK(em::lower::is_type_neutral_passthrough(permute_inst, data));
  CHECK(!em::lower::is_int_only_consumer(permute_inst, data));
  const std::array addr{sh::ir::Reg::v(5)};
  CHECK(!em::lower::is_type_neutral_passthrough(permute_inst, addr));
  CHECK(em::lower::is_int_only_consumer(permute_inst, addr));
}
}  // namespace
