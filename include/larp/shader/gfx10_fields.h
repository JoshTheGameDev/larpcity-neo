// Operand fields of GFX10 instructions, by encoding (port of larp-shader
// gfx10/fields.rs).
//
// Layouts follow AMD's RDNA ISA reference. Register ranges carry their size
// in dwords, which depends on the opcode (read from its name) and, for lane
// masks (VCC, EXEC, compare results), on the wave size.
#pragma once

#include <array>
#include <optional>
#include <string_view>
#include <variant>
#include <vector>

#include "larp/shader/gfx10.h"

namespace larp::shader::gfx10 {

// A source or destination of an instruction.
struct Operand {
  enum Kind : u8 {
    // Scalar registers by operand code: 0-105 s0-s105, 106/107 vcc_lo/hi,
    // 108-123 ttmp0-15, 124 m0, 125 null, 126/127 exec_lo/hi. The decoder
    // gives a code above 127 only from an 8-bit VALU scalar destination,
    // where it names no register; codes from 128 up name scalars parked in
    // VGPR lanes (the IR's PARKED).
    Scalar,
    Vector,
    // Inline constant or read-only special source, by operand code.
    Const,
    // The 32-bit literal that follows the instruction.
    Literal,
    // Interpolation attribute and channel (0-3 = x-w); `high` selects the upper f16 half.
    Attr,
  };
  Kind kind = Scalar;
  u8 code = 0;    // Scalar code, Vector reg, Const code, Attr index
  u8 dwords = 0;  // Scalar/Vector; Attr: chan
  bool high = false;
  u32 literal = 0;

  static constexpr Operand scalar(u8 code, u8 dwords) noexcept { return {Scalar, code, dwords, false, 0}; }
  static constexpr Operand vector(u32 reg, u8 dwords) noexcept {
    return {Vector, static_cast<u8>(reg), dwords, false, 0};
  }
  static constexpr Operand constant(u8 code) noexcept { return {Const, code, 0, false, 0}; }
  static constexpr Operand lit(u32 v) noexcept { return {Literal, 0, 0, false, v}; }
  static constexpr Operand attr(u8 index, u8 chan, bool high) noexcept { return {Attr, index, chan, high, 0}; }
  friend constexpr bool operator==(const Operand&, const Operand&) = default;
};

// Operand code of `null` (no register; reads as 0).
inline constexpr u8 kNull = 125;

struct Cache {
  bool glc = false, slc = false, dlc = false;
  friend constexpr bool operator==(const Cache&, const Cache&) = default;
};

struct Sdwa {
  // Selects: 0-3 byte, 4-5 word, 6 dword. Compares have no dst_sel.
  u8 dst_sel = 0;
  // 0 pad with zeros, 1 sign-extend, 2 preserve.
  u8 dst_unused = 0;
  std::array<u8, 2> src_sel{};
  // Bit i sign-extends src[i].
  u8 sext = 0;
  friend constexpr bool operator==(const Sdwa&, const Sdwa&) = default;
};

struct Dpp {
  // Row: DPP16, `ctrl` the 9-bit permutation. Lanes: DPP8, eight 3-bit selects in `sel`.
  enum Kind : u8 { Row, Lanes } kind = Row;
  u16 ctrl = 0;
  u8 row_mask = 0, bank_mask = 0;
  bool bound_ctrl = false;
  bool fi = false;
  u32 sel = 0;
  friend constexpr bool operator==(const Dpp&, const Dpp&) = default;
};

// VOP1, VOP2, VOPC, VOP3 and VOP3P, with their SDWA and DPP forms.
struct Valu {
  std::optional<Operand> dst;
  // Carry-out or the second result of VOP3B.
  std::optional<Operand> carry;
  // In operand order, including the implicit VCC of v_cndmask_b32 and
  // carry-in, and the literal of v_madmk/v_madak forms.
  std::vector<Operand> src;
  u8 neg = 0, abs = 0, neg_hi = 0, opsel = 0, opsel_hi = 0;
  bool clamp = false;
  // Output modifier: 1 x2, 2 x4, 3 /2.
  u8 omod = 0;
  std::optional<Sdwa> sdwa;
  std::optional<Dpp> dpp;
  friend bool operator==(const Valu&, const Valu&) = default;
};

namespace fields {
// SOP1, SOP2, SOPC, SOPK; `imm` is SOPK's 16-bit immediate.
struct Sop {
  std::optional<Operand> dst;
  std::vector<Operand> src;
  std::optional<u16> imm;
  friend bool operator==(const Sop&, const Sop&) = default;
};
struct Sopp {
  u16 imm = 0;
  friend bool operator==(const Sopp&, const Sopp&) = default;
};
struct Smem {
  std::optional<Operand> data;
  Operand base;
  i32 offset = 0;  // signed byte offset, added to soffset
  Operand soffset;
  Cache cache;
  friend bool operator==(const Smem&, const Smem&) = default;
};
struct Vintrp {
  Operand dst, src, attr;
  friend bool operator==(const Vintrp&, const Vintrp&) = default;
};
struct Ds {
  std::optional<Operand> dst, addr;
  std::vector<Operand> data;
  u8 offset0 = 0, offset1 = 0;
  bool gds = false;
  friend bool operator==(const Ds&, const Ds&) = default;
};
// MUBUF, and MTBUF with `format` set.
struct Buffer {
  std::optional<Operand> data;
  Operand addr, rsrc, soffset;
  u16 offset = 0;
  bool offen = false, idxen = false;
  std::optional<u8> format;
  bool lds = false, tfe = false;
  Cache cache;
  friend bool operator==(const Buffer&, const Buffer&) = default;
};
struct Image {
  Operand data;
  // One range, or one VGPR per address with the NSA form.
  std::vector<Operand> addr;
  Operand rsrc;
  std::optional<Operand> sampler;
  u8 dmask = 0, dim = 0;
  bool unorm = false, r128 = false, a16 = false, d16 = false, tfe = false, lwe = false;
  Cache cache;
  friend bool operator==(const Image&, const Image&) = default;
};
// FLAT, GLOBAL and SCRATCH.
struct Flat {
  std::optional<Operand> dst, addr, data, saddr;
  i16 offset = 0;
  bool lds = false;
  Cache cache;
  friend bool operator==(const Flat&, const Flat&) = default;
};
struct Exp {
  u8 target = 0;
  std::array<std::optional<Operand>, 4> src;  // per channel; none when disabled
  bool compr = false, done = false, vm = false;
  friend bool operator==(const Exp&, const Exp&) = default;
};
}  // namespace fields

using Fields = std::variant<fields::Sop, fields::Sopp, fields::Smem, Valu, fields::Vintrp, fields::Ds,
                            fields::Buffer, fields::Image, fields::Flat, fields::Exp>;

// Decodes the operand fields. `wave64` sizes lane masks.
[[nodiscard]] Fields decode_fields(const Instruction& inst, bool wave64);

// LDS opcodes on two addresses (ds_read2_b32...), with offset0/offset1.
[[nodiscard]] bool ds_pair(std::string_view name) noexcept;

}  // namespace larp::shader::gfx10
