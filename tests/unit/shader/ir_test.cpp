// The SSA form of small native programs: value numbering, the old-value read
// of a masked VGPR write, a parked scalar's move, a branch to the entry.
// The transforms are checked against the Rust by `refdiff ir`.
#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <string_view>
#include <vector>

#include "check.h"
#include "larp/shader/ir.h"

using namespace larp;
namespace ir = larp::shader::ir;

namespace {
std::vector<u8> bytes(std::initializer_list<u32> words) {
  std::vector<u8> b(words.size() * 4);
  std::memcpy(b.data(), words.begin(), b.size());
  return b;
}
using Access = ir::Access;
}  // namespace

TEST(ir_build_straight_line) {
  // s_mov_b32 s17, exec_lo; v_readlane_b32 s13, v31, 3; v_add_f32 v29, v10, v12;
  // s_add_u32 s1, s13, s20; s_mov_b32 s10, exec_lo; s_endpgm (wave64, 35 VGPRs).
  const auto p = ir::build(
      bytes({0xBE91'037E, 0xD760'000D, 0x0001'071F, 0x063A'190A, 0x8001'140D, 0xBE8A'037E, 0xBF81'0000}), true, 35);
  REQUIRE(p.has_value());
  CHECK(p->wave64 && p->vgprs == 35);
  REQUIRE(p->blocks.size() == 1);
  const auto& b = p->blocks[0];
  CHECK(b.offset == 0 && b.preds.empty() && b.phis.empty() && b.exit == ir::Exit::end());
  REQUIRE(b.insts.size() == 6);
  // Registers read before any write, in register order; v31 is not one: its lane 3 is a
  // parked scalar, which got the first trap temporary's code (108).
  CHECK(p->inputs == (Access{{ir::Reg::s(20), {0}},
                             {ir::Reg::s(108), {1}},
                             {ir::Reg::s(126), {2}},
                             {ir::Reg::s(127), {3}},
                             {ir::Reg::v(10), {4}},
                             {ir::Reg::v(12), {5}},
                             {ir::Reg::v(29), {6}}}));
  CHECK(b.insts[0].name() == "s_mov_b32");
  CHECK(b.insts[0].reads == (Access{{ir::Reg::s(126), {2}}}) && b.insts[0].writes == (Access{{ir::Reg::s(17), {7}}}));
  // The restore of the parked scalar is a scalar move.
  CHECK(b.insts[1].name() == "s_mov_b32" && b.insts[1].machine.offset == 4);
  CHECK(b.insts[1].reads == (Access{{ir::Reg::s(108), {1}}}) && b.insts[1].writes == (Access{{ir::Reg::s(13), {8}}}));
  // A vector instruction reads EXEC and the old value of the VGPR it writes.
  CHECK(b.insts[2].name() == "v_add_f32");
  CHECK(b.insts[2].reads == (Access{{ir::Reg::v(10), {4}},
                                    {ir::Reg::v(12), {5}},
                                    {ir::Reg::s(126), {2}},
                                    {ir::Reg::s(127), {3}},
                                    {ir::Reg::v(29), {6}}}));
  CHECK(b.insts[2].writes == (Access{{ir::Reg::v(29), {9}}}));
  CHECK(b.insts[2].read(ir::Reg::v(12)) == std::optional(ir::Value{5}));
  CHECK(!b.insts[2].read(ir::Reg::v(11)) && b.insts[2].write(ir::Reg::v(29)) == std::optional(ir::Value{9}));
  // s_add_u32 writes SCC.
  CHECK(b.insts[3].writes == (Access{{ir::Reg::s(1), {10}}, {ir::Reg::scc(), {11}}}));
  CHECK(b.insts[5].name() == "s_endpgm" && b.insts[5].reads.empty() && b.insts[5].writes.empty());
  CHECK(!ir::without_early_outs(*p) && !ir::without_skips(*p, true) && ir::left(*p).empty());
  CHECK(ir::ways(*p) == std::vector<std::optional<ir::Way>>(1));
}

TEST(ir_self_swap_writes_its_destination_once) {
  // v_add_f32 v1, v2, v3; v_swap_b32 v1, v1; v_add_f32 v2, v1, v1; s_endpgm.
  // The self-swap's two operands are one destination: one SSA value, which the next read selects.
  const auto p = ir::build(bytes({0x0602'0702, 0x7E02'CB01, 0x0604'0301, 0xBF81'0000}), false, 4);
  REQUIRE(p);
  REQUIRE(p->blocks.size() == 1);
  const auto& insts = p->blocks[0].insts;
  REQUIRE(insts.size() == 4);
  const auto& swap = insts[1];
  CHECK(swap.name() == "v_swap_b32");
  REQUIRE(swap.writes.size() == 1);
  CHECK(swap.writes[0].first == ir::Reg::v(1));
  const auto written = swap.write(ir::Reg::v(1));
  REQUIRE(written);
  CHECK(insts[2].read(ir::Reg::v(1)) == written);
  CHECK(written != insts[0].write(ir::Reg::v(1)));
}

TEST(ir_build_branch_to_entry) {
  // s_branch -1: the entry would need a phi for what the hardware set up.
  const auto p = ir::build(bytes({0xBF82'FFFF}), false, 32);
  REQUIRE(!p.has_value());
  CHECK(p.error() == shader::ShaderError::unsupported(0, "a branch to the program entry"));
}

namespace {
// Synthetic v10 lane 4/5 saves and restores, following the upstream #432
// cases. Lane 4 later carries a different scalar by itself.
constexpr u32 kSave = 0xD761'000A;
constexpr u32 kLo = 0x0001'0814, kHi = 0x0001'0A15;  // s20, s21
constexpr u32 kReadLo = 0xD760'0016, kReadHi = 0xD760'0017;
constexpr u32 kLane4 = 0x0001'090A, kLane5 = 0x0001'0B0A;
constexpr u32 kSingle = 0x0001'081E, kReadSingle = 0xD760'001F;
constexpr u32 kEnd = 0xBF81'0000;
}  // namespace

TEST(ir_reused_parked_pair_has_separate_scalar_lifetimes) {
  const auto code = bytes({kSave, kLo, kSave, kHi, 0x7E04'0281, kReadLo, kLane4, kReadHi, kLane5,
                           kSave, kSingle, kReadSingle, kLane4, kEnd});
  const auto single = ir::build(code, false, 32);
  REQUIRE(single);
  CHECK(ir::build(code, false, 32, true) == single);
  const auto ordinary = ir::build(code, true, 32);
  const auto retry = ir::build(code, true, 32, true);
  REQUIRE(ordinary && retry && retry->blocks.size() == 1);
  CHECK(*ordinary != *retry);
  std::vector<const ir::Inst*> wide, narrow;
  for (const auto& i : retry->blocks[0].insts) {
    if (i.name() == "s_mov_b64") wide.push_back(&i);
    if (i.name() == "s_mov_b32") narrow.push_back(&i);
  }
  REQUIRE(wide.size() == 2 && narrow.size() == 2);
  CHECK(wide[0]->read(ir::Reg::s(20)) && wide[0]->read(ir::Reg::s(21)));
  CHECK(wide[1]->write(ir::Reg::s(22)) && wide[1]->write(ir::Reg::s(23)));
  CHECK(wide[0]->writes == wide[1]->reads);
  CHECK(narrow[0]->read(ir::Reg::s(30)) && narrow[1]->write(ir::Reg::s(31)));
  CHECK(narrow[0]->writes == narrow[1]->reads);
  REQUIRE(narrow[0]->writes.size() == 1);
  CHECK(!wide[0]->write(narrow[0]->writes[0].first));
}

TEST(ir_reused_pair_requires_every_reaching_save_and_every_restore) {
  const auto unchanged = [](const std::vector<u8>& code) {
    const auto ordinary = ir::build(code, true, 32);
    REQUIRE(ordinary);
    CHECK(ir::build(code, true, 32, true) == ordinary);
  };
  // Another restore reads only one half.
  unchanged(bytes({kSave, kLo, kSave, kHi, kReadLo, kLane4, kReadHi, kLane5, kReadSingle, kLane4, kEnd}));
  // One branch overwrites only the low lane.
  unchanged(bytes({kSave, kLo, kSave, kHi, 0xBF06'8001, 0xBF85'0002, kSave, kSingle,
                   kReadLo, kLane4, kReadHi, kLane5, kEnd}));
  // One branch skips both halves of the save.
  unchanged(bytes({0xBF06'8001, 0xBF85'0004, kSave, kLo, kSave, kHi, kReadLo, kLane4, kReadHi,
                   kLane5, kSave, kSingle, kReadSingle, kLane4, kEnd}));

  // Both branches save the full pair. The restores read the joined values.
  const auto both = bytes({0xBF06'8001, 0xBF85'0005, kSave, kLo, kSave, kHi, 0xBF82'0004,
                           kSave, 0x0001'0818, kSave, 0x0001'0A19, kReadLo, kLane4, kReadHi,
                           kLane5, kSave, kSingle, kReadSingle, kLane4, kEnd});
  const auto retry = ir::build(both, true, 32, true);
  REQUIRE(retry);
  usize wide = 0;
  for (const auto& b : retry->blocks)
    for (const auto& i : b.insts)
      if (i.name() == "s_mov_b64") ++wide;
  CHECK(wide == 3);
}

TEST(ir_reused_pair_falls_back_when_definitions_or_code_space_run_out) {
  const auto unchanged = [](u32 registers, u32 saves) {
    std::vector<u8> code;
    const auto add = [&](const std::vector<u8>& x) { code.insert(code.end(), x.begin(), x.end()); };
    for (u32 v = 0; v < registers; ++v) {
      const auto pair = bytes({kSave + v, kLo, kSave + v, kHi, kReadLo, kLane4 + v, kReadHi, kLane5 + v});
      for (u32 k = 0; k < saves; ++k) add(pair);
      add(bytes({kSave + v, kSingle, kReadSingle, kLane4 + v}));
    }
    add(bytes({kEnd}));
    const auto ordinary = ir::build(code, true, 32);
    REQUIRE(ordinary);
    CHECK(ir::build(code, true, 32, true) == ordinary);
  };
  unchanged(1, 63);  // More saves than the per-lane bitset admits.
  unchanged(3, 42);  // 126 pairs cannot all get two private scalar codes.
}

namespace {
constexpr u32 hwreg(u32 id, u32 offset, u32 width) { return id | offset << 6 | (width - 1) << 11; }
constexpr u32 kMed3 = 0xD557'0000, kMed3Sources = 0x040E'0501;
}  // namespace

TEST(ir_mode_ieee_is_a_register_only_where_the_program_writes_it) {
  const std::array<u32, 2> set_ieee{0xBA80'0000u | hwreg(1, 9, 1), 1};
  const std::array<u32, 2> set_other{0xBA80'0000u | hwreg(1, 4, 5), 0};
  const auto build = [](std::initializer_list<u32> words) {
    auto p = ir::build(bytes(words), false, 8);
    CHECK(p.has_value());
    return p.value_or(ir::Program{});
  };
  const auto reads_mode = [](const ir::Program& p) {
    for (const auto& block : p.blocks)
      for (const auto& inst : block.insts)
        if (inst.name() == "v_med3_f32") return inst.read(ir::Reg::mode_ieee()).has_value();
    return false;
  };
  const auto writes_mode = [](const ir::Program& p) {
    for (const auto& block : p.blocks)
      for (const auto& inst : block.insts)
        if (inst.write(ir::Reg::mode_ieee())) return true;
    return false;
  };
  const auto without = build({kMed3, kMed3Sources, 0xBF81'0000});
  CHECK(!reads_mode(without) && !writes_mode(without));
  const auto other = build({set_other[0], set_other[1], kMed3, kMed3Sources, 0xBF81'0000});
  CHECK(!reads_mode(other) && !writes_mode(other));
  const auto wrote = build({set_ieee[0], set_ieee[1], kMed3, kMed3Sources, 0xBF81'0000});
  CHECK(reads_mode(wrote) && writes_mode(wrote));
  const auto covered = build({0xBA80'0000u | hwreg(1, 8, 2), 2, kMed3, kMed3Sources, 0xBF81'0000});
  CHECK(reads_mode(covered) && writes_mode(covered));
  CHECK(ir::Reg::mode_ieee() > ir::Reg::v(255) && !ir::Reg::mode_ieee().is_v() && !ir::Reg::mode_ieee().is_s());
}

TEST(ir_mode_ieee_survives_a_live_exec_skip) {
  // execz selects the original value or the SGPR-derived value for the whole wave. Both MED3 and s_getreg
  // consume that same join.
  const u32 mode = hwreg(1, 9, 1);
  const auto code = bytes({
      0xBA80'0000u | mode, 0,  // s_setreg_imm32_b32 MODE.IEEE, 0
      0x7D88'0000,             // v_cmp_gt_u32 vcc, s0, v0
      0xBE8C'246A,             // s_and_saveexec_b64 s[12:13], vcc
      0xBF88'0002,             // s_cbranch_execz restore
      0xB983'0000u | mode,     // s_setreg_b32 MODE.IEEE, s3
      0xBF80'0007,             // s_nop 7
      0xBEFE'040C,             // restore: s_mov_b64 exec, s[12:13]
      kMed3, kMed3Sources,
      0xB906'0000u | mode,     // s_getreg_b32 s6, MODE.IEEE
      0xBF81'0000,
  });
  const auto program = ir::build(code, true, 8);
  REQUIRE(program.has_value());
  const auto& join = program->blocks.back();
  const ir::Phi* phi = nullptr;
  for (const auto& candidate : join.phis)
    if (candidate.reg == ir::Reg::mode_ieee()) phi = &candidate;
  REQUIRE(phi != nullptr);
  CHECK(phi->args.size() == 2);
  for (const std::string_view name : {"v_med3_f32", "s_getreg_b32"}) {
    const auto it = std::ranges::find_if(join.insts, [&](const ir::Inst& inst) { return inst.name() == name; });
    REQUIRE(it != join.insts.end());
    CHECK(it->read(ir::Reg::mode_ieee()) == std::optional<ir::Value>(phi->value));
  }
  CHECK(!ir::without_skips(*program, true).has_value());
}

TEST(ir_refuses_reserved_scalar_destinations) {
  // An 8-bit VALU destination field can encode codes 128-255, which name no
  // machine register and are only for scalars parked by unspill.
  const auto refused = [&](const std::vector<u8>& code) {
    const auto p = ir::build(code, false, 32);
    CHECK(!p.has_value());
    if (!p) CHECK(p.error() == shader::ShaderError::isa(0, "register range out of bounds"));
  };
  // VOP3 v_readlane_b32 s200, v0, 0.
  refused(bytes({0xD400'0000u | (0x360u << 16) | 200u, 256u | (128u << 9), kEnd}));
  // VOP1 v_readfirstlane_b32 s200, v0.
  refused(bytes({0x7E00'0000u | (200u << 17) | (0x02u << 9) | 256u, kEnd}));
  // VOP3 v_cmp_eq_u32 s200, v0, v2 (one-dword mask in wave32).
  refused(bytes({0xD400'0000u | (0xC2u << 16) | 200u, 256u | (258u << 9), kEnd}));
}

TEST(ir_keeps_last_machine_scalar_destination) {
  // VOP3 v_readlane_b32 s127, v0, 0: code 127 is the last machine scalar.
  const auto p =
      ir::build(bytes({0xD400'0000u | (0x360u << 16) | 127u, 256u | (128u << 9), kEnd}), false, 32);
  REQUIRE(p.has_value());
  bool wrote = false;
  for (const auto& b : p->blocks)
    for (const auto& i : b.insts)
      for (const auto& w : i.writes) wrote |= w.first == ir::Reg::s(127);
  CHECK(wrote);
}

TEST(ir_parked_scalar_above_machine_codes) {
  // Loads mark every machine scalar code used, so unspill parks at kParked
  // (128), which the scalar move it makes still accepts.
  std::vector<u32> words;
  for (u32 sdata = 0; sdata < 112; sdata += 16) {
    words.push_back(0xF400'0000u | (4u << 18) | (sdata << 6));
    words.push_back(125u << 25);
  }
  words.push_back(0xF400'0000u | (3u << 18) | (112u << 6));
  words.push_back(125u << 25);
  words.push_back(0xF400'0000u | (2u << 18) | (120u << 6));
  words.push_back(125u << 25);
  // v_writelane_b32 v1, s0, 0; v_readlane_b32 s0, v1, 0.
  words.push_back(0xD400'0000u | (0x361u << 16) | 1u);
  words.push_back(128u << 9);
  words.push_back(0xD400'0000u | (0x360u << 16));
  words.push_back(257u | (128u << 9));
  words.push_back(kEnd);
  std::vector<u8> code(words.size() * 4);
  std::memcpy(code.data(), words.data(), code.size());
  const auto p = ir::build(code, false, 32);
  REQUIRE(p.has_value());
  bool parked = false;
  for (const auto& b : p->blocks)
    for (const auto& i : b.insts)
      for (const auto& w : i.writes) parked |= w.first == ir::Reg::s(128);
  CHECK(parked);
}
