// The free items of emit/lower.rs, first part: the entry `lower`, the small
// tables, `Readers`, `Fixed`, the round mode of 16-bit floats, the switches,
// the packed 16-bit rows, and the helpers after `impl Lower`.
#include "larp/shader/emit/dense.h"
#include <algorithm>
#include <stdexcept>
#include <variant>

#include "lower_impl.h"

namespace larp::shader::emit::lower {

using gfx10::Operand;
using ir::Inst;
using ir::Program;
using ir::Reg;
using ir::Value;
using resource::Role;
using resource::Site;
using resource::Source;
namespace fields = gfx10::fields;

namespace detail {
thread_local Switches switches;
}  // namespace detail

namespace {

template <class F>
std::expected<Lowered, ShaderError> guarded(F&& body) {
  try {
    return body();
  } catch (const Panic&) {
    return std::unexpected(ShaderError::unsupported(0, kPanicked));
  } catch (const WhyErr&) {
    // (never in a correct port: every Why is converted where the Rust converts it)
    return std::unexpected(ShaderError::unsupported(0, kPanicked));
  } catch (const std::out_of_range&) {
    return std::unexpected(ShaderError::unsupported(0, kPanicked));
  } catch (const std::bad_optional_access&) {
    return std::unexpected(ShaderError::unsupported(0, kPanicked));
  } catch (const std::bad_variant_access&) {
    return std::unexpected(ShaderError::unsupported(0, kPanicked));
  }
}

std::expected<Lowered, ShaderError> lower_ordinary(const Parts& parts) {
  Parts plain = parts;
  plain.options.direct_words = false;
  return lower(plain);
}

std::expected<Lowered, ShaderError> lower_with_ieee(const Parts& parts, Fixed& fixed, const IeeeUses& ieee,
                                                    bool dense) {
  return guarded([&]() -> std::expected<Lowered, ShaderError> {
    std::map<Value, Why> bad;
    std::set<usize> ask, together, wavewise;
    for (;;) {
      // The kills are counted for the attempt that stands, not for each one tried.
      detail::switches.live_quads = {0, 0};
      try {
        auto result = Lower(parts, fixed, ieee, bad, ask, together, wavewise).run();
        // The runtime uses the presence of direct words to restore the
        // original layout for replacements. Never expose a compact layout
        // without that marker, even if no eligible entry was encountered.
        if (dense &&
            std::ranges::none_of(result.user_data, [](const auto& u) {
              return static_cast<u32>(u.root) == resource::kUserTableWord;
            })) {
          return lower_ordinary(parts);
        }
        return result;
      } catch (const JoinRetries& retries) {
        for (const auto& [v, why] : retries.entries) {
          if (!bad.try_emplace(v, why).second)
            return std::unexpected(ShaderError::unsupported(0, "a phi that does not settle"));
        }
      } catch (Stop& stop) {
        switch (stop.kind) {
          case Stop::Retry: {
            const bool was = bad.contains(stop.v);
            bad.insert_or_assign(stop.v, stop.why);
            if (was) return std::unexpected(ShaderError::unsupported(0, "a phi that does not settle"));
            break;
          }
          case Stop::Ask: {
            const usize before = ask.size() + together.size() + wavewise.size();
            ask.insert(stop.sites.begin(), stop.sites.end());
            together.insert(stop.held.begin(), stop.held.end());
            wavewise.insert(stop.own.begin(), stop.own.end());
            if (ask.size() + together.size() + wavewise.size() == before) {
              return std::unexpected(ShaderError::unsupported(0, "branches left out that do not settle"));
            }
            break;
          }
          case Stop::Fail:
            return std::unexpected(stop.error);
        }
      }
    }
  });
}

}  // namespace

std::expected<Lowered, ShaderError> lower(const Parts& parts) {
  // (not ported: diagnostics, the profiler zone)
  return guarded([&]() -> std::expected<Lowered, ShaderError> {
    const auto options = parts.options.direct_words ? emit::shader_opt() : 0u;
    const bool dense = (options & kOptDense) != 0;
    if (!emit::word_stage_allowed(options, parts.native.stage == HwStage::Cs)) return lower_ordinary(parts);
    // Do not lower twice when a fixed table entry is impossible.
    if (dense && std::ranges::none_of(parts.native.used, [](const auto& u) {
          return u.root == RootType::Table && u.table_offset_dwords < 8u * 16384 &&
                 u.table_offset_dwords % 8 == 0;
        })) return lower_ordinary(parts);
    Fixed fixed(parts);
    auto exact = lower_with_ieee(parts, fixed, fixed.ieee, dense);
    if (parts.native.stage != HwStage::Cs && fixed.ieee.runtime_med3 && !exact &&
        exact.error().kind == ShaderError::Unsupported) {
      // Graphics stages cannot widen branches to a console wave. Also, a runtime MODE update inside a whole-wave
      // section can prevent its usual reduction from lowering. Keep the previous MED3 in those shaders. Exact
      // s_getreg reads still need a value.
      const IeeeUses ieee = IeeeUses::find(parts.p, fixed.float_modes, fixed.phi_at, fixed.readers, false);
      (void)take_needs();
      if (auto shader = lower_with_ieee(parts, fixed, ieee, dense)) return shader;
    }
    return exact;
  });
}

// The f16 bits of inline float constant `c` (240..=248: 0.5, -0.5, 1.0,
// -1.0, 2.0, -2.0, 4.0, -4.0, 1/(2 pi)).
u32 inline_f16(u8 c) {
  static constexpr std::array<u32, 9> kBits = {0x3800, 0xB800, 0x3C00, 0xBC00, 0x4000, 0xC000, 0x4400, 0xC400, 0x3118};
  const usize k = static_cast<usize>(c) - 240;
  if (k >= kBits.size()) panic("inline_f16: not an inline float constant");
  return kBits[k];
}

// A GFX10 buffer format (the unified format of typed buffer loads): the
// channel widths from the lowest bits up, and how the channels convert.
// Formats are numbered in families (`8`, `16`, `8_8`, ...: AMD names
// list channels from the highest bits), each with its numeric formats in
// the order unorm, snorm, uscaled, sscaled, uint, sint, float.
std::optional<std::pair<std::span<const u32>, Numeric>> buffer_format(u8 format) {
  using enum Numeric;
  static constexpr std::array<Numeric, 6> kNorm = {Unorm, Snorm, Uscaled, Sscaled, Uint, Sint};
  static constexpr std::array<Numeric, 7> kAll = {Unorm, Snorm, Uscaled, Sscaled, Uint, Sint, Float};
  static constexpr std::array<Numeric, 3> kWide = {Uint, Sint, Float};
  // Numbers and order from LLVM's `UfmtGFX10` (`SIDefines.h`); the GFX10
  // buffer formats have no 5_9_9_9. Channel order from Mesa
  // (`ac_formats.c`): R11G11B10_FLOAT is 10_11_11, and 10_10_10_2 has
  // its 2-bit channel in the lowest bits.
  static constexpr u32 k8[] = {8};
  static constexpr u32 k16[] = {16};
  static constexpr u32 k8_8[] = {8, 8};
  static constexpr u32 k32[] = {32};
  static constexpr u32 k16_16[] = {16, 16};
  static constexpr u32 k10_11_11[] = {11, 11, 10};
  static constexpr u32 k11_11_10[] = {10, 11, 11};
  static constexpr u32 k10_10_10_2[] = {2, 10, 10, 10};
  static constexpr u32 k2_10_10_10[] = {10, 10, 10, 2};
  static constexpr u32 k8_8_8_8[] = {8, 8, 8, 8};
  static constexpr u32 k32_32[] = {32, 32};
  static constexpr u32 k16_16_16_16[] = {16, 16, 16, 16};
  static constexpr u32 k32_32_32[] = {32, 32, 32};
  static constexpr u32 k32_32_32_32[] = {32, 32, 32, 32};
  struct Family {
    std::span<const u32> bits;
    std::span<const Numeric> numerics;
  };
  static const std::array<Family, 14> kFamilies = {{
      {k8, kNorm},
      {k16, kAll},
      {k8_8, kNorm},
      {k32, kWide},
      {k16_16, kAll},
      {k10_11_11, kAll},    // 10_11_11
      {k11_11_10, kAll},    // 11_11_10
      {k10_10_10_2, kNorm}, // 10_10_10_2
      {k2_10_10_10, kNorm}, // 2_10_10_10
      {k8_8_8_8, kNorm},
      {k32_32, kWide},
      {k16_16_16_16, kAll},
      {k32_32_32, kWide},
      {k32_32_32_32, kWide},
  }};
  if (format == 0) return std::nullopt;
  usize n = static_cast<usize>(format) - 1;
  for (const Family& f : kFamilies) {
    if (n < f.numerics.size()) return std::pair{f.bits, f.numerics[n]};
    n -= f.numerics.size();
  }
  return std::nullopt;
}

// How far a float channel of `width` bits (16, or the unsigned 11- and
// 10-bit floats of the packed formats) shifts up to be a half:
// the small floats are a half's exponent (5 bits, biased 15) and the top
// of its mantissa, without the sign, so `legacyF16ToF32` widens them
// exactly, denormals, infinities and NaNs included.
u32 half_shift(u32 width) { return width == 16 ? 0 : 15 - width; }

// ---- Readers ----

namespace {
void read_program(Readers& r, const Program& p) {
  for (usize b = 0; b < p.blocks.size(); ++b) {
    const ir::Block& block = p.blocks[b];
    for (const ir::Phi& phi : block.phis) {
      for (Value a : phi.args) r.phis[a].push_back(phi.value);
    }
    for (usize i = 0; i < block.insts.size(); ++i) {
      for (const auto& [reg, v] : block.insts[i].reads) r.insts[v].push_back({b, i});
    }
  }
}
}  // namespace

Readers Readers::of(const Program& p, const resource::Resources& res) {
  Readers r;
  read_program(r, p);
  for (const resource::Descriptor& d : res.descriptors) {
    std::vector<Site> mine;
    for (const Source* leaf : d.source.leaves()) {
      if (leaf->kind == Source::Loaded || leaf->kind == Source::Fetched) r.taken[leaf->load].insert(d.site);
      if (leaf->kind == Source::Loaded) {
        const Site load = leaf->load;
        const u8 first = leaf->first;
        if (d.role == Role::Resource && std::find(mine.begin(), mine.end(), load) == mine.end()) {
          mine.push_back(load);
          r.loaded_uses[load].push_back({d.site, first});
        } else if (d.role == Role::Sampler) {
          r.sampler_loads.insert(load);
        }
      }
    }
  }
  return r;
}

Readers Readers::from_program(const Program& p) {
  Readers r;
  read_program(r, p);
  return r;
}

// ---- Fixed ----

// What `Lower::new` takes from the program alone: the same for every attempt of `lower`,
// which differ only in what the attempts before found (`bad`, `ask`, `together`, `wavewise`),
// so made once and borrowed by each (each field is the `Lower` field of its name). A program
// that needs many attempts spent a large part of its lowering building these again for each.
Fixed::Fixed(const Parts& x) {
  const Program& p = x.p;
  for (usize b = 0; b < p.blocks.size(); ++b) {
    const ir::Block& block = p.blocks[b];
    for (usize i = 0; i < block.phis.size(); ++i) phi_at.insert_or_assign(block.phis[i].value, std::pair{b, i});
  }
  std::vector<ir::Left> left_out = ir::left(p);
  readers = Readers::of(p, x.res);
  // Compute once across lowering retries. Follow existing def-use edges instead
  // of rescanning every block for each loop back edge. EXEC is control, not data.
  if (const auto* cs = std::get_if<ComputeIo>(&x.native.io); cs && cs->lds_bytes() != 0) {
    std::vector<Value> work;
    const auto push = [&](Value v) {
      if (group_values.insert(v).second) work.push_back(v);
    };
    const auto mask = [](Reg r) { return r == Reg::s(ir::kExec) || r == Reg::s(ir::kExec + 1); };
    for (const auto& [v, input] : x.io.inputs)
      if (input.kind == io::Input::GroupId) push(v);
    while (!work.empty()) {
      const Value v = work.back();
      work.pop_back();
      if (auto it = readers.phis.find(v); it != readers.phis.end()) {
        for (Value dst : it->second) {
          const auto [b, i] = phi_at.at(dst);
          if (!mask(p.blocks[b].phis[i].reg)) push(dst);
        }
      }
      const auto sites = readers.insts.find(v);
      if (sites == readers.insts.end()) continue;
      for (const auto& [b, i] : sites->second) {
        const Inst& inst = p.blocks[b].insts[i];
        if (!std::holds_alternative<fields::Sop>(inst.fields) &&
            !std::holds_alternative<gfx10::Valu>(inst.fields)) continue;
        if (!std::ranges::any_of(inst.reads, [&](const auto& r) { return r.second == v && !mask(r.first); }))
          continue;
        for (const auto& [reg, dst] : inst.writes)
          if (!mask(reg)) push(dst);
      }
    }
  }
  for (const auto& param : x.res.params) params.insert_or_assign(param.value, std::pair{param.param, param.dword});
  for (const resource::Descriptor& d : x.res.descriptors) {
    descriptors.insert_or_assign(std::pair{d.site, d.role == Role::Sampler}, &d.source);
  }
  for (const auto& [site, address] : x.res.scalar) scalar.insert_or_assign(site, address);
  for (const io::Export& e : x.io.exports) exports.insert_or_assign(e.site, &e);
  for (const auto& [site, interp] : x.io.interps) interps.insert_or_assign(site, &interp);
  // A first half whose result is also read as data (an f16 second half keeps
  // the other half of its dst): evaluated as the pair it
  // starts. Approximate for those other bits (P0 + i P10 on the console); a
  // first half only the second half reads is gone before lowering.
  for (const auto& [site, interp] : x.io.interps) {
    if (interp.kind == io::Interp::Interpolated) {
      for (const Site& s : interp.first) interps.try_emplace(s, &interp);
    }
  }
  bool has_ieee_write = false;
  for (usize b = 0; b < p.blocks.size(); ++b) {
    const ir::Block& block = p.blocks[b];
    for (const Inst& i : block.insts) {
      for (const auto& w : i.writes) {
        has_ieee_write = has_ieee_write || w.first.is_mode_ieee();
        def_block.insert_or_assign(w.second, b);
      }
    }
    for (const ir::Phi& phi : block.phis) def_block.insert_or_assign(phi.value, b);
  }
  float_modes = lower::float_modes(p);
  if (has_ieee_write) ieee = IeeeUses::find(p, float_modes, phi_at, readers, true);
  if (!left_out.empty()) {
    if (const std::vector<bool>* whole = whole_blocks(x.st)) every = *whole;
  }
  if (ir::gone_on()) left = std::move(left_out);
  half_outputs = lower::half_outputs(x.native.io, x.outputs);
  writes_uavs = false;
  for (const ir::Block& b : p.blocks) {
    for (const Inst& i : b.insts) {
      if ((std::holds_alternative<fields::Image>(i.fields) || std::holds_alternative<fields::Buffer>(i.fields)) &&
          (i.name().contains("store") || i.name().contains("atomic"))) {
        writes_uavs = true;
      }
    }
  }
}

// `all_lane_blocks` of `st` (the program's structure), made once for every attempt.
const std::vector<bool>* Fixed::whole_blocks(const structure::Structured& st) {
  if (!whole_blocks_cell) whole_blocks_cell = all_lane_blocks(st);
  return whole_blocks_cell->has_value() ? &**whole_blocks_cell : nullptr;
}

bool computed_with_readers(const Program& p, const Readers& readers, Value v, u32 depth) {
  const auto sites = readers.insts.find(v);
  if (sites == readers.insts.end()) return false;
  std::optional<Site> prev;
  for (const Site& at : sites->second) {
    if (prev == std::optional<Site>(at)) continue;
    prev = at;
    const Inst& i = p.blocks[at.first].insts[at.second];
    const std::string_view name = i.name();
    const bool moves = name == "s_mov_b32" || name == "s_mov_b64" || name == "v_mov_b32" ||
                       name == "v_readfirstlane_b32" || name == "v_readlane_b32" || name == "v_writelane_b32" ||
                       name == "v_cndmask_b32";
    bool hit = false;
    if (std::holds_alternative<fields::Sop>(i.fields) || std::holds_alternative<gfx10::Valu>(i.fields)) {
      if (moves) {
        if (depth > 0) {
          for (const auto& w : i.writes) {
            if (computed_with_readers(p, readers, w.second, depth - 1)) {
              hit = true;
              break;
            }
          }
        }
      } else {
        hit = !(name.starts_with("v_cmp") || name.starts_with("s_cmp"));
      }
    }
    if (hit) return true;
  }
  return false;
}

IeeeMode IeeeMode::join(IeeeMode other) const noexcept {
  if (kind == Unknown || other.kind == Unknown) return {};
  if (kind == Fixed && other.kind == Fixed && on == other.on) return *this;
  return runtime();
}

// The MODE fields after `inst`, from these before it. The title writes the 16-bit round mode alone, with a
// constant (`s_setreg_imm32_b32 hwreg(HW_REG_MODE, 2, 2)`, 0 or 3).
FloatMode FloatMode::after(const Inst& inst) const {
  FloatMode mode = *this;
  const std::string_view name = inst.name();
  if (name == "s_round_mode") {
    if (const auto* sopp = std::get_if<fields::Sopp>(&inst.fields)) mode.round16 = static_cast<u8>(sopp->imm >> 2 & 3);
    return mode;
  }
  if (name == "s_setreg_imm32_b32" || name == "s_setreg_b32") {
    const auto* sop = std::get_if<fields::Sop>(&inst.fields);
    if (sop == nullptr || !sop->imm) return mode;
    const std::optional<gfx10::ModeBits> bits = gfx10::mode_bits(*sop->imm);
    if (!bits) return mode;
    std::optional<u32> literal;
    if (!sop->src.empty() && sop->src[0].kind == Operand::Literal) literal = sop->src[0].literal;
    if (bits->start < 4 && bits->end > 2) {
      if (bits->start <= 2 && bits->end >= 4) {
        mode.round16 = literal ? std::optional<u8>(static_cast<u8>(*literal >> (2 - bits->start) & 3)) : std::nullopt;
      } else {
        mode.round16 = std::nullopt;
      }
    }
    if (bits->contains(gfx10::kModeIeee)) {
      mode.ieee = literal ? IeeeMode::fixed(((*literal >> (gfx10::kModeIeee - bits->start)) & 1) != 0)
                          : IeeeMode::runtime();
    }
  }
  return mode;
}

FloatMode FloatMode::join(const FloatMode& other) const noexcept {
  return {round16 == other.round16 ? round16 : std::nullopt, ieee.join(other.ieee)};
}

// The MODE fields at each block's entry: nearest even 16-bit rounding at the program's start, then as the MODE
// writes on the way set them; unknown where paths that set them differently join (or a write is not a constant).
// (The start: every program record of the title holds 0xC0 at +0x44, read as its FLOAT_MODE: every rounding to
// nearest even.)
std::vector<FloatMode> float_modes(const Program& p) {
  // None: not reached yet.
  std::vector<std::optional<FloatMode>> entry(p.blocks.size());
  if (entry.empty()) panic("float_modes: a program without blocks");
  entry[0] = FloatMode::initial();
  const std::vector<usize> order = ir::reverse_postorder(p.blocks);
  for (;;) {
    bool changed = false;
    for (usize b : order) {
      if (!entry[b]) continue;
      FloatMode m = *entry[b];
      for (const Inst& inst : p.blocks[b].insts) m = m.after(inst);
      for (usize s : p.blocks[b].exit.successors()) {
        const std::optional<FloatMode> next = entry[s] ? entry[s]->join(m) : m;
        if (entry[s] != next) {
          entry[s] = next;
          changed = true;
        }
      }
    }
    if (!changed) {
      std::vector<FloatMode> out;
      out.reserve(entry.size());
      for (const auto& e : entry) out.push_back(e ? *e : FloatMode{});
      return out;
    }
  }
}

IeeeUses IeeeUses::find(const Program& p, std::span<const FloatMode> entry,
                        const ir::ValueMap<std::pair<usize, usize>>& phi_at, const Readers& readers,
                        bool enable_runtime_med3) {
  IeeeUses result;
  std::vector<Value> pending;
  for (usize b = 0; b < p.blocks.size(); ++b) {
    const ir::Block& block = p.blocks[b];
    FloatMode mode = entry[b];
    for (usize i = 0; i < block.insts.size(); ++i) {
      const Inst& inst = block.insts[i];
      const std::optional<Value> value = inst.read(Reg::mode_ieee());
      if (value && std::ranges::any_of(inst.writes, [&](const auto& w) { return readers.has_read(w.second); })) {
        const bool readback = inst.name() == "s_getreg_b32";
        if (mode.ieee.kind == IeeeMode::Runtime && (readback || enable_runtime_med3)) {
          pending.push_back(*value);
          result.reads.insert({b, i});
          result.runtime_med3 = result.runtime_med3 || !readback;
        } else if (mode.ieee.kind == IeeeMode::Fixed && readback) {
          result.reads.insert({b, i});
        }
      }
      mode = mode.after(inst);
    }
  }
  while (!pending.empty()) {
    const Value value = pending.back();
    pending.pop_back();
    if (result.runtime.insert(value).second) {
      if (const auto at = phi_at.find(value); at != phi_at.end()) {
        const auto& args = p.blocks[at->second.first].phis[at->second.second].args;
        pending.insert(pending.end(), args.begin(), args.end());
      }
    }
  }
  return result;
}

// ---- the switches ----

std::vector<usize> take_needs() { return std::exchange(detail::switches.needs, {}); }

std::array<u32, 2> take_live_quads() { return std::exchange(detail::switches.live_quads, {0, 0}); }

u32 take_uint_buffer_hits() { return std::exchange(detail::switches.uint_buffer_hits, 0u); }

void need(usize block) {
  auto& n = detail::switches.needs;
  if (std::find(n.begin(), n.end(), block) == n.end()) n.push_back(block);
}

// ---- 16-bit rows packed two per dword ----

// The parameters packing 16-bit rows two per dword and where each lays
// its elements out: (first row, [(dword, register, column, columns)]).
//
// The console gives every 16-bit element whole dwords. A parameter leads
// with the first element of its first row, then the first element of its
// second row. An element that shares a register behind another one (the
// signature packs a short element into the free columns of an earlier
// register) is NOT in that row's halves: it follows in the first
// parameter, in row order, that has whole dwords left.
// The title's packed shaders show both cases: TEXCOORD7 (register 1,
// columns 2-3, behind the two columns of TEXCOORD0) is exported in dword 3
// of parameter 0, after TEXCOORD1's two dwords; TEXCOORD6 (register 4,
// column 3, behind the three columns of TEXCOORD4) in dword 3 of
// parameter 3, after TEXCOORD5 and TEXCOORD7, while the high half of
// TEXCOORD4's second dword stays zero.
PackedLayout packed_layout(std::span<const container::SigElement> elements, Packs packs_in) {
  const auto of_row = [&](u8 r) {
    std::vector<const container::SigElement*> of;
    for (const container::SigElement& e : elements) {
      if (e.row == std::optional<u32>(u32{r})) of.push_back(&e);
    }
    std::stable_sort(of.begin(), of.end(),
                     [](const container::SigElement* a, const container::SigElement* b) { return a->col < b->col; });
    return of;
  };
  std::vector<std::pair<u8, std::optional<u8>>> packs(packs_in.begin(), packs_in.end());
  std::sort(packs.begin(), packs.end());
  packs.erase(std::unique(packs.begin(), packs.end(), [](const auto& a, const auto& b) { return a.first == b.first; }),
              packs.end());
  // Per parameter: its first row, the dwords used, the elements.
  struct Param {
    u8 first = 0;
    u8 used = 0;
    std::vector<std::tuple<u8, u8, u8, u8>> placed;
  };
  std::vector<Param> layout;
  std::vector<std::tuple<u8, u8, u8>> behind;
  for (const auto& [a, b] : packs) {
    std::vector<std::tuple<u8, u8, u8, u8>> placed;
    u8 at = 0;
    if (!of_row(a).empty()) {
      const std::array<std::optional<u8>, 2> rows = {std::optional<u8>(a), b};
      for (const std::optional<u8>& row : rows) {
        if (!row) continue;
        const u8 r = *row;
        const auto of = of_row(r);
        if (of.empty()) continue;
        const container::SigElement& lead = *of[0];
        placed.push_back({at, r, lead.col, lead.cols});
        at = static_cast<u8>(at + (lead.cols + 1) / 2);
        for (usize k = 1; k < of.size(); ++k) behind.push_back({r, of[k]->col, of[k]->cols});
      }
    }
    layout.push_back({a, at, std::move(placed)});
  }
  std::sort(behind.begin(), behind.end());
  for (const auto& [r, col, cols] : behind) {
    const u8 need = static_cast<u8>((cols + 1) / 2);
    for (Param& p : layout) {
      if (static_cast<u8>(p.used + need) <= 4) {
        p.placed.push_back({p.used, r, col, cols});
        p.used = static_cast<u8>(p.used + need);
        break;
      }
    }
  }
  PackedLayout out;
  out.reserve(layout.size());
  for (Param& p : layout) out.push_back({p.first, std::move(p.placed)});
  return out;
}

// Where half `h` (dword h / 2, the high half when odd) of the parameter
// whose first 16-bit row is `a` comes from: a register and column of
// `elements`, none for padding (`packed_layout`; `packs` lists every
// parameter packing two 16-bit rows per dword).
std::optional<std::pair<u8, u8>> packed_half(std::span<const container::SigElement> elements, Packs packs, u8 a,
                                             u8 h) {
  const PackedLayout layout = packed_layout(elements, packs);
  for (const auto& [first, of] : layout) {
    if (first != a) continue;
    for (const auto& [dword, row, col, cols] : of) {
      const u8 twice = static_cast<u8>(2 * dword);
      if (h < twice) continue;
      const u8 k = static_cast<u8>(h - twice);
      if (k < cols) return std::pair{row, static_cast<u8>(col + k)};
    }
    return std::nullopt;
  }
  return std::nullopt;
}

// The pixel inputs packing two 16-bit rows per dword, as (first row,
// second row) (`packed_layout`).
std::vector<std::pair<u8, std::optional<u8>>> input_packs(const StageIo& io,
                                                         std::span<const container::SigElement> inputs) {
  const auto* ps = std::get_if<PsIo>(&io);
  if (ps == nullptr) return {};
  const std::map<u8, u8> partners = half_input_partners(io, inputs);
  std::vector<std::pair<u8, std::optional<u8>>> out;
  for (const PsInput& i : ps->inputs) {
    if (!(i.fp16 && i.pack2)) continue;
    std::optional<u8> b;
    if (i.row2 != i.row) {
      b = i.row2;
    } else if (const auto it = partners.find(i.row); it != partners.end()) {
      b = it->second;
    }
    out.push_back({i.row, b});
  }
  return out;
}

namespace {
// The 16-bit rows of a signature with an arbitrary semantic, as u8.
std::vector<u8> half_rows(std::span<const container::SigElement> elements) {
  std::vector<u8> rows;
  for (const container::SigElement& e : elements) {
    if (e.half && e.kind == 0 && e.row && *e.row <= 0xFF) rows.push_back(static_cast<u8>(*e.row));
  }
  return rows;
}
}  // namespace

// Vertex or mesh outputs of 16-bit values (see `Lower::half_outputs`):
// a packed row's partner is the next 16-bit row of the signature that no
// output entry names, taken in row order.
std::map<u8, std::pair<bool, std::optional<u8>>> half_outputs(const StageIo& io,
                                                              std::span<const container::SigElement> outputs) {
  const std::vector<VsOutput>* entries = nullptr;
  if (const auto* vs = std::get_if<VsIo>(&io)) {
    entries = &vs->outputs;
  } else if (const auto* ms = std::get_if<MeshIo>(&io)) {
    entries = &ms->outputs;
  } else {
    return {};
  }
  const auto per_vertex = [](const VsOutput& o) { return (o.param & 0x80) == 0; };
  std::vector<u8> free;
  for (u8 r : half_rows(outputs)) {
    bool named = false;
    for (const VsOutput& o : *entries) named = named || (per_vertex(o) && o.row == r);
    if (!named) free.push_back(r);
  }
  std::sort(free.begin(), free.end());
  free.erase(std::unique(free.begin(), free.end()), free.end());
  std::vector<const VsOutput*> halves;
  for (const VsOutput& o : *entries) {
    if (per_vertex(o) && o.fp16) halves.push_back(&o);
  }
  std::stable_sort(halves.begin(), halves.end(), [](const VsOutput* a, const VsOutput* b) { return a->row < b->row; });
  std::map<u8, std::pair<bool, std::optional<u8>>> out;
  for (const VsOutput* o : halves) {
    std::optional<u8> b;
    if (o->pack2) {
      const auto it = std::find_if(free.begin(), free.end(), [&](u8 r) { return r > o->row; });
      if (it != free.end()) {
        b = *it;
        free.erase(it);
      }
    }
    out.insert_or_assign(o->row, std::pair{o->pack2, b});
  }
  return out;
}

// Pixel inputs packing two 16-bit rows per dword whose second row the
// metadata leaves out (`row2` = `row`): as for outputs
// (`half_outputs`), the next 16-bit row of the signature that no input
// entry names, taken in row order (rows the metadata does give are taken
// first).
std::map<u8, u8> half_input_partners(const StageIo& io, std::span<const container::SigElement> inputs) {
  const auto* ps = std::get_if<PsIo>(&io);
  if (ps == nullptr) return {};
  const std::vector<PsInput>& entries = ps->inputs;
  const auto packed = [](const PsInput& i) { return i.fp16 && i.pack2; };
  std::vector<u8> free;
  for (u8 r : half_rows(inputs)) {
    bool named = false;
    for (const PsInput& i : entries) named = named || i.row == r;
    if (named) continue;
    bool second = false;
    for (const PsInput& i : entries) second = second || (packed(i) && i.row2 != i.row && i.row2 == r);
    if (!second) free.push_back(r);
  }
  std::sort(free.begin(), free.end());
  free.erase(std::unique(free.begin(), free.end()), free.end());
  std::vector<const PsInput*> missing;
  for (const PsInput& i : entries) {
    if (packed(i) && i.row2 == i.row) missing.push_back(&i);
  }
  std::stable_sort(missing.begin(), missing.end(), [](const PsInput* a, const PsInput* b) { return a->row < b->row; });
  std::map<u8, u8> partners;
  for (const PsInput* i : missing) {
    const auto it = std::find_if(free.begin(), free.end(), [&](u8 r) { return r > i->row; });
    if (it != free.end()) {
      partners.insert_or_assign(i->row, *it);
      free.erase(it);
    }
  }
  return partners;
}

// Whether the console runs a pixel program's depth and stencil tests
// before the program (`DB_SHADER_CONTROL` bit 12, DEPTH_BEFORE_SHADER:
// what HLSL's `[earlydepthstencil]` sets), and the host can be told the
// same (ShaderFlags ForceEarlyDepthStencil): not for a program that
// exports depth, a stencil value or a coverage mask (bits 0 to 2 and 8,
// or such an output), which the host cannot test before it has run.
// Without it the host tests after the program, and what the program
// stores through unordered views is stored for pixels the test rejects.
bool early_depth(const StageIo& io, std::span<const container::SigElement> outputs) {
  constexpr u32 kDepthBeforeShader = 1 << 12;
  // Z_EXPORT_ENABLE, STENCIL_TEST_VAL_EXPORT_ENABLE,
  // STENCIL_OP_VAL_EXPORT_ENABLE, MASK_EXPORT_ENABLE.
  constexpr u32 kExports = 0b111 | 1 << 8;
  const auto* ps = std::get_if<PsIo>(&io);
  if (ps == nullptr) return false;
  // Coverage, depth, depth less-equal, depth greater-equal, stencil ref.
  if ((ps->db_shader_control & kDepthBeforeShader) == 0 || (ps->db_shader_control & kExports) != 0) return false;
  for (const container::SigElement& o : outputs) {
    if (o.kind == 14 || o.kind == 17 || o.kind == 18 || o.kind == 19 || o.kind == 20) return false;
  }
  return true;
}

// ---- after `impl Lower` ----

// The DXIL interpolation mode of a kind of barycentrics (none for the
// pull model).
std::optional<u8> interp_mode(io::Barycentric kind) {
  switch (kind) {
    case io::Barycentric::PerspectiveCenter: return u8{2};
    case io::Barycentric::PerspectiveCentroid: return u8{3};
    case io::Barycentric::PerspectiveSample: return u8{6};
    case io::Barycentric::LinearCenter: return u8{4};
    case io::Barycentric::LinearCentroid: return u8{5};
    case io::Barycentric::LinearSample: return u8{7};
    case io::Barycentric::PerspectivePullModel: return std::nullopt;
  }
  return std::nullopt;
}

bool operand_has_reg(const Operand& op, Reg r) {
  const u32 end = std::min<u32>(255, u32{op.code} + u32{op.dwords});  // saturating_add
  if (op.kind == Operand::Vector && r.is_v()) return r.n() >= op.code && r.n() < end;
  if (op.kind == Operand::Scalar && r.is_s()) return r.n() >= op.code && r.n() < end;
  return false;
}

namespace {
bool all_have(std::span<const Reg> regs, const Operand& op) {
  return std::all_of(regs.begin(), regs.end(), [&](Reg r) { return operand_has_reg(op, r); });
}
bool any_has(std::span<const Reg> regs, const Operand& op) {
  return std::any_of(regs.begin(), regs.end(), [&](Reg r) { return operand_has_reg(op, r); });
}
bool has(const std::optional<Operand>& op, Reg r) { return op && operand_has_reg(*op, r); }
bool one_of(std::string_view name, std::initializer_list<std::string_view> names) {
  return std::find(names.begin(), names.end(), name) != names.end();
}
bool modified(const gfx10::Valu& v) { return v.abs != 0 || v.neg != 0 || v.neg_hi != 0 || v.clamp || v.omod != 0; }
}  // namespace

// Whether `u` copies, selects, or applies type-neutral bitwise/lane-shuffle
// ops to `regs` without implying either float or integer interpretation on its
// own.
bool is_type_neutral_passthrough(const Inst& u, std::span<const Reg> regs) {
  const std::string_view name = u.name();
  if (const auto* v = std::get_if<gfx10::Valu>(&u.fields)) {
    if (modified(*v)) return false;
    if (one_of(name, {"v_readlane_b32", "v_permlane16_b32", "v_permlanex16_b32"})) {
      if (v->src.empty() || !all_have(regs, v->src[0])) return false;
      for (usize k = 1; k < v->src.size(); ++k) {
        if (any_has(regs, v->src[k])) return false;
      }
      return true;
    }
    return one_of(name, {"v_mov_b32", "v_cndmask_b32", "v_readfirstlane_b32", "v_and_b32", "v_or_b32", "v_xor_b32",
                         "v_not_b32", "v_or3_b32", "v_xor3_b32", "v_and_or_b32", "v_bfi_b32"});
  }
  if (std::holds_alternative<fields::Sop>(u.fields)) {
    return one_of(name, {"s_mov_b32", "s_cmov_b32", "s_cselect_b32", "s_and_b32", "s_andn2_b32", "s_or_b32",
                         "s_orn2_b32", "s_xor_b32", "s_xnor_b32", "s_nand_b32", "s_nor_b32", "s_not_b32"});
  }
  if (const auto* ds = std::get_if<fields::Ds>(&u.fields)) {
    if (!one_of(name, {"ds_swizzle_b32", "ds_bpermute_b32"})) return false;
    // `ds_swizzle_b32` takes its source value in the address field; `ds_bpermute_b32`'s is in `data`.
    const bool swizzle = name == "ds_swizzle_b32";
    for (Reg r : regs) {
      if (swizzle) {
        if (!has(ds->addr, r)) return false;
        continue;
      }
      bool in_data = false;
      for (const Operand& d : ds->data) in_data = in_data || operand_has_reg(d, r);
      if (!(in_data && !has(ds->addr, r))) return false;
    }
    return true;
  }
  return false;
}

// Whether `u` consumes `regs` unambiguously as integer data (integer ALU,
// integer compare/convert, bit shift/extract, or memory address/coordinate).
bool is_int_only_consumer(const Inst& u, std::span<const Reg> regs) {
  const std::string_view name = u.name();
  if (const auto* v = std::get_if<gfx10::Valu>(&u.fields)) {
    if (modified(*v)) return false;
    if (one_of(name, {"v_readlane_b32", "v_permlane16_b32", "v_permlanex16_b32"})) {
      bool later = false;
      for (usize k = 1; k < v->src.size() && !later; ++k) later = all_have(regs, v->src[k]);
      return later && !(!v->src.empty() && any_has(regs, v->src[0]));
    }
    for (std::string_view s : {"_u32", "_i32", "_u16", "_i16", "_u24", "_i24", "_u8", "_i8", "_u64", "_i64",
                               "_ubyte0", "_ubyte1", "_ubyte2", "_ubyte3"}) {
      if (name.ends_with(s)) return true;
    }
    return one_of(name, {"v_lshlrev_b32", "v_lshlrev_b16", "v_lshlrev_b64", "v_lshrrev_b32", "v_lshrrev_b16",
                         "v_lshrrev_b64", "v_lshl_or_b32", "v_bfm_b32", "v_bfrev_b32", "v_ffbl_b32",
                         "v_bcnt_u32_b32", "v_alignbit_b32", "v_alignbyte_b32", "v_perm_b32"});
  }
  if (std::holds_alternative<fields::Sop>(u.fields)) {
    for (std::string_view s : {"_u32", "_i32", "_u64", "_i64"}) {
      if (name.ends_with(s)) return true;
    }
    return one_of(name, {"s_lshl_b32", "s_lshr_b32", "s_lshl_b64", "s_lshr_b64", "s_bitcmp0_b32", "s_bitcmp1_b32",
                         "s_bitset0_b32", "s_bitset1_b32", "s_ff0_i32_b32", "s_ff1_i32_b32", "s_bcnt0_i32_b32",
                         "s_bcnt1_i32_b32", "s_flbit_i32_b32"});
  }
  if (const auto* image = std::get_if<fields::Image>(&u.fields)) {
    if (!(one_of(name, {"image_load", "image_load_mip", "image_store"}) || name.starts_with("image_atomic_"))) {
      return false;
    }
    for (Reg r : regs) {
      bool in_addr = false;
      for (const Operand& a : image->addr) in_addr = in_addr || operand_has_reg(a, r);
      if (!(in_addr && !operand_has_reg(image->data, r) && !operand_has_reg(image->rsrc, r) &&
            !has(image->sampler, r))) {
        return false;
      }
    }
    return true;
  }
  if (const auto* buffer = std::get_if<fields::Buffer>(&u.fields)) {
    for (Reg r : regs) {
      if (!((operand_has_reg(buffer->addr, r) || operand_has_reg(buffer->soffset, r)) && !has(buffer->data, r) &&
            !operand_has_reg(buffer->rsrc, r))) {
        return false;
      }
    }
    return true;
  }
  if (const auto* ds = std::get_if<fields::Ds>(&u.fields)) {
    // `ds_swizzle_b32`'s address field holds its source value, not an address.
    if (name == "ds_swizzle_b32") return false;
    for (Reg r : regs) {
      bool in_data = false;
      for (const Operand& d : ds->data) in_data = in_data || operand_has_reg(d, r);
      if (!(has(ds->addr, r) && !in_data)) return false;
    }
    return true;
  }
  if (const auto* smem = std::get_if<fields::Smem>(&u.fields)) {
    for (Reg r : regs) {
      if (!(operand_has_reg(smem->soffset, r) && !operand_has_reg(smem->base, r) && !has(smem->data, r))) {
        return false;
      }
    }
    return true;
  }
  if (const auto* flat = std::get_if<fields::Flat>(&u.fields)) {
    for (Reg r : regs) {
      if (!((has(flat->addr, r) || has(flat->saddr, r)) && !has(flat->data, r))) return false;
    }
    return true;
  }
  return false;
}

}  // namespace larp::shader::emit::lower
