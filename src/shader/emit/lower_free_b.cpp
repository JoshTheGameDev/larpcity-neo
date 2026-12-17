// The free items of emit/lower.rs, second part: the blocks every lane runs,
// the regions of branches, quads, scalars that escape a region, the values
// alike in every lane and the values made of scalars.
#include <algorithm>
#include <variant>

#include "lower_impl.h"

namespace larp::shader::emit::lower {

using gfx10::Operand;
using ir::Inst;
using ir::Program;
using ir::Reg;
using ir::Value;
using structure::Atom;
using structure::Bool;
using structure::LaneExit;
using structure::Structured;
namespace fields = gfx10::fields;

namespace {

// `all.get(q).copied().unwrap_or(false)`
bool at_or_false(const std::vector<bool>& v, usize i) { return i < v.size() && v[i]; }

bool is_mask(const Structured& st, Value v) { return st.masks.contains(v) || st.highs.contains(v); }

// The successors of a block by its lane exit: none for an end or an indirect exit.
std::vector<usize> lane_succ(const Structured& st, usize b) {
  const LaneExit& e = st.exits[b];
  switch (e.kind) {
    case LaneExit::Jump: return {e.taken};
    case LaneExit::Branch: return {e.taken, e.not_taken};
    case LaneExit::End:
    case LaneExit::Indirect: return {};
  }
  return {};
}

}  // namespace

// Per IR block: every lane of the wave that started the program runs it – no per-lane branch
// separates it from the entry (it lies in no lane branch's region: the blocks reachable from
// the branch that do not post-dominate it). None with an indirect exit (not followed).
std::optional<std::vector<bool>> all_lane_blocks(const Structured& st) {
  const usize n = st.exits.size();
  std::vector<bool> all(n, true);
  const auto regions = lane_regions(st);
  if (!regions) return std::nullopt;
  for (const auto& [d, region] : *regions) {
    for (usize b = 0; b < n; ++b) {
      if (region[b]) all[b] = false;
    }
  }
  return all;
}

// Every per-lane branch (by its block) with its region: the blocks reachable from it that do
// not post-dominate it, which only some lanes run. Not the branches the wave takes together
// (`Structured::wide`), nor those on scalar conditions. None with an indirect exit.
std::optional<Regions> lane_regions(const Structured& st) { return branch_regions(st, false); }

namespace {
bool is_lane_branch(const Structured& st, usize b, const Bool& when) {
  if (st.wide.contains(b)) return false;
  for (const Atom& a : st.bools.support(when)) {
    if (a.kind != Atom::Uniform) return true;
  }
  return false;
}
}  // namespace

// Branches whose host lanes may part. MODE is the guest wave's own bit, so these branches must keep the wave
// together even when they only select a source of a later MODE write.
std::vector<usize> ieee_lane_branches(const Structured& st) {
  std::vector<usize> out;
  for (usize b = 0; b < st.exits.size(); ++b) {
    const LaneExit& e = st.exits[b];
    if (e.kind == LaneExit::Branch && is_lane_branch(st, b, e.when)) out.push_back(b);
  }
  return out;
}

// `lane_regions`; with `every`, of every branch (a wave-wide or uniform one too).
std::optional<Regions> branch_regions(const Structured& st, bool every) {
  const usize n = st.exits.size();
  struct Succ {
    std::array<usize, 2> to{};
    u8 count = 0;
  };
  std::vector<Succ> succ(n);
  std::vector<usize> branches;
  for (usize b = 0; b < n; ++b) {
    const LaneExit& e = st.exits[b];
    switch (e.kind) {
      case LaneExit::Jump:
        succ[b] = {{e.taken, 0}, 1};
        break;
      case LaneExit::Branch: {
        succ[b] = {{e.taken, e.not_taken}, 2};
        if (every || is_lane_branch(st, b, e.when)) branches.push_back(b);
        break;
      }
      case LaneExit::End:
        break;
      case LaneExit::Indirect:
        return std::nullopt;
    }
  }
  if (branches.empty()) return Regions{};
  // post-dominators (flat bitset: n * words u64s)
  const usize words = (n + 63) / 64;
  std::vector<u64> pdom(n * words, ~u64{0});
  for (usize b = 0; b < n; ++b) {
    if (succ[b].count == 0) {
      std::fill(pdom.begin() + b * words, pdom.begin() + (b + 1) * words, u64{0});
      pdom[b * words + b / 64] = u64{1} << (b % 64);
    }
  }
  std::vector<u64> scratch(words, 0);
  bool changed = true;
  while (changed) {
    changed = false;
    for (usize b = n; b-- > 0;) {
      const Succ s = succ[b];
      if (s.count == 0) continue;
      const usize t0 = s.to[0] * words;
      std::copy(pdom.begin() + t0, pdom.begin() + t0 + words, scratch.begin());
      if (s.count == 2) {
        const usize t1 = s.to[1] * words;
        for (usize w = 0; w < words; ++w) scratch[w] &= pdom[t1 + w];
      }
      scratch[b / 64] |= u64{1} << (b % 64);
      if (!std::equal(scratch.begin(), scratch.end(), pdom.begin() + b * words)) {
        std::copy(scratch.begin(), scratch.end(), pdom.begin() + b * words);
        changed = true;
      }
    }
  }
  const bool own = detail::switches.console_branches;
  Regions regions;
  regions.reserve(branches.size());
  std::vector<usize> stack;
  for (usize d : branches) {
    const LaneExit e = st.exits[d];
    // blocks reachable from the lane branch that do not post-dominate it
    std::vector<bool> seen(n, false);
    stack.clear();
    const Succ ds = succ[d];
    stack.insert(stack.end(), ds.to.begin(), ds.to.begin() + ds.count);
    const usize d_row = d * words;
    while (!stack.empty()) {
      const usize b = stack.back();
      stack.pop_back();
      if (seen[b] || (!(own && b == d) && ((pdom[d_row + b / 64] >> (b % 64)) & 1) == 1)) continue;
      seen[b] = true;
      const Succ bs = succ[b];
      stack.insert(stack.end(), bs.to.begin(), bs.to.begin() + bs.count);
    }
    // `with_console_branches`: a branch that is reached again that way closes a loop the
    // lanes go around on their own, so after the first round its own block holds only the
    // lanes still going around. What else is not whole depends on the side the console's
    // wave takes as soon as one lane asks for it (`Structured::wave_any`), carrying the
    // other lanes along masked. If that side stays in the loop (a loop each lane leaves on
    // its own), the lanes that left wait where the loop ends and the wave arrives there
    // whole, once. If it is the side that leaves the loop (lanes that step out and come
    // back: a `continue` with work, a `break` that may yet return), the console runs that
    // side's blocks once per round with every lane, but here only the lanes that asked
    // come, each in its own round: those blocks, as far as they lead back to the
    // branch, are not whole either.
    if (own && seen[d]) {
      seen[d] = true;
      const auto reach = [&](usize from, const std::vector<bool>* inside, bool back) {
        std::vector<bool> r(n, false);
        std::vector<usize> stack{from};
        while (!stack.empty()) {
          const usize b = stack.back();
          stack.pop_back();
          const bool was = r[b];
          r[b] = true;
          if (was || (inside != nullptr && !(*inside)[b])) continue;
          if (back) {
            for (usize q = 0; q < n; ++q) {
              const Succ qs = succ[q];
              if (std::find(qs.to.begin(), qs.to.begin() + qs.count, b) != qs.to.begin() + qs.count) {
                stack.push_back(q);
              }
            }
          } else {
            const Succ bs = succ[b];
            stack.insert(stack.end(), bs.to.begin(), bs.to.begin() + bs.count);
          }
        }
        return r;
      };
      if (e.kind != LaneExit::Branch) panic("branch_regions: a branch that is none");
      std::vector<usize> sides;
      const std::optional<bool> any = d < st.wave_any.size() ? st.wave_any[d] : std::nullopt;
      if (!any) {
        sides = {e.taken, e.not_taken};
      } else if (*any) {
        sides = {e.taken};
      } else {
        sides = {e.not_taken};
      }
      const std::vector<bool> before = reach(d, nullptr, true);
      for (usize side : sides) {
        if (seen[side] && reach(side, &seen, false)[d]) continue;  // the wave's side is the loop itself
        const std::vector<bool> after = reach(side, nullptr, false);
        for (usize b = 0; b < n; ++b) seen[b] = seen[b] || (after[b] && before[b]);
      }
    }
    regions.push_back({d, std::move(seen)});
  }
  return regions;
}

// Per IR block: it ends in a per-lane branch that is reached again from itself by way of
// blocks only some lanes run (`lane_regions`), and the lanes it lets go come together again
// with those that stay (the branch has a post-dominator) – the test of a loop each lane
// leaves on its own. Every lane runs such a block once (`all_lane_blocks` counts it in),
// but a further round holds only the lanes still going around: the threads of a group pass
// through it a different number of times, and all of them run on behind the loop. None with
// an indirect exit.
std::optional<std::vector<bool>> own_loop_tests(const Structured& st) {
  const usize n = st.exits.size();
  std::vector<bool> tests(n, false);
  const auto regions = lane_regions(st);
  if (!regions) return std::nullopt;
  for (const auto& [d, region] : *regions) {
    // what the branch leads to: its region, and the blocks the region ends at
    std::vector<usize> next;
    for (usize b = 0; b < n; ++b) {
      if (b == d || region[b]) {
        for (usize t : lane_succ(st, b)) next.push_back(t);
      }
    }
    const bool again = region[d] || std::find(next.begin(), next.end(), d) != next.end();
    bool rejoin = false;
    for (usize b : next) rejoin = rejoin || (b != d && !region[b]);
    tests[d] = again && rejoin;
  }
  return tests;
}

// Per IR block: the lanes of a quad are in it together, all of them or none, so quad reads
// there see the whole quad. No per-lane branch whose lanes can differ within a quad
// separates the block from the entry: branches on uniform conditions, those the wave takes
// together, and those whose condition is made of whole-quad answers (`Atom::Quad`,
// `Atom::QuadLive`) do not. A kill's way out (`Atom::QuadLive`) is not followed: a
// quad takes it whole, or no lane does (`Lower::quad_live`), so it does not keep the
// lanes of another branch from meeting again. None with an indirect exit.
std::optional<std::vector<bool>> quad_blocks(const Structured& st) {
  const usize n = st.exits.size();
  const auto by_quad = [&](usize d, Bool when) {
    if (st.wide.contains(d)) return true;
    for (const Atom& a : st.bools.support(when)) {
      if (!(a.kind == Atom::Uniform || a.kind == Atom::Quad || a.kind == Atom::QuadLive)) return false;
    }
    return true;
  };
  const auto kill = [&](Bool when) {
    for (const Atom& a : st.bools.support(when)) {
      if (a.kind == Atom::QuadLive) return true;
    }
    return false;
  };
  std::vector<std::vector<usize>> succ(n);
  for (usize b = 0; b < n; ++b) {
    const LaneExit& e = st.exits[b];
    switch (e.kind) {
      case LaneExit::Jump:
        succ[b].push_back(e.taken);
        break;
      case LaneExit::Branch:
        // (the way out of a kill: the side the lanes of a quad without a live lane take)
        if (by_quad(b, e.when) && kill(e.when)) {
          const auto leaves = [&](usize t) { return st.exits[t].kind == LaneExit::End; };
          const bool lt = leaves(e.taken), ln = leaves(e.not_taken);
          if (lt && !ln) {
            succ[b].push_back(e.not_taken);
          } else if (!lt && ln) {
            succ[b].push_back(e.taken);
          } else {
            succ[b].push_back(e.taken);
            succ[b].push_back(e.not_taken);
          }
        } else {
          succ[b].push_back(e.taken);
          succ[b].push_back(e.not_taken);
        }
        break;
      case LaneExit::End:
        break;
      case LaneExit::Indirect:
        return std::nullopt;
    }
  }
  // post-dominators (bitsets; a virtual exit after every End)
  const usize words = (n + 63) / 64;
  const std::vector<u64> full(words, ~u64{0});
  std::vector<std::vector<u64>> pdom;
  pdom.reserve(n);
  for (usize b = 0; b < n; ++b) {
    std::vector<u64> v = succ[b].empty() ? std::vector<u64>(words, 0) : full;
    v[b / 64] |= u64{1} << (b % 64);
    pdom.push_back(std::move(v));
  }
  bool changed = true;
  while (changed) {
    changed = false;
    for (usize b = n; b-- > 0;) {
      if (succ[b].empty()) continue;
      std::vector<u64> v = full;
      for (usize t : succ[b]) {
        for (usize w = 0; w < words; ++w) v[w] &= pdom[t][w];
      }
      v[b / 64] |= u64{1} << (b % 64);
      if (v != pdom[b]) {
        pdom[b] = std::move(v);
        changed = true;
      }
    }
  }
  std::vector<bool> whole(n, true);
  for (usize d = 0; d < n; ++d) {
    const LaneExit& e = st.exits[d];
    if (e.kind != LaneExit::Branch) continue;
    if (by_quad(d, e.when)) continue;
    // the blocks reachable from the branch that do not post-dominate it
    std::vector<bool> seen(n, false);
    std::vector<usize> stack = succ[d];
    while (!stack.empty()) {
      const usize b = stack.back();
      stack.pop_back();
      if (seen[b] || (pdom[d][b / 64] >> (b % 64) & 1) == 1) continue;
      seen[b] = true;
      stack.insert(stack.end(), succ[b].begin(), succ[b].end());
    }
    for (usize b = 0; b < n; ++b) {
      if (seen[b]) whole[b] = false;
    }
  }
  return whole;
}

// Scalars (SGPR values that are not lane masks, and SCC) written where only some lanes run
// (in the region of a per-lane branch) and read where the others run too: (code offset of
// the block that writes, of the block that reads). A thread that was not in the region
// holds another value there than one that was, where the console has one value for the
// wave; a wave-wide branch, a scalar branch or an exchange that depends on such a value
// would not be the same in every thread. None with an indirect exit.
std::optional<std::vector<std::pair<usize, usize>>> scalar_escapes(const Program& p, const Structured& st) {
  const auto scalar = [&](Reg r, Value v) {
    if (r.is_s()) return r.n() != ir::kExec && r.n() != ir::kExec + 1 && !is_mask(st, v);
    if (r.is_scc()) return !st.scc_some.contains(v);
    return false;
  };
  std::map<Value, usize> def;
  for (usize b = 0; b < p.blocks.size(); ++b) {
    const ir::Block& block = p.blocks[b];
    for (const ir::Phi& phi : block.phis) {
      if (scalar(phi.reg, phi.value)) def.insert_or_assign(phi.value, b);
    }
    for (const Inst& inst : block.insts) {
      for (const auto& [r, w] : inst.writes) {
        if (scalar(r, w)) def.insert_or_assign(w, b);
      }
    }
  }
  std::vector<std::pair<usize, usize>> out;
  const auto regions = lane_regions(st);
  if (!regions) return std::nullopt;
  for (const auto& [branch, region] : *regions) {
    const auto inside = [&](usize b) { return at_or_false(region, b); };
    for (usize b = 0; b < p.blocks.size(); ++b) {
      const ir::Block& block = p.blocks[b];
      if (inside(b)) continue;
      for (const ir::Phi& phi : block.phis) {
        // (a join outside the region takes what the region's edges bring)
        for (usize q : block.preds) {
          if (inside(q) && scalar(phi.reg, phi.value)) out.push_back({p.blocks[q].offset, p.blocks[b].offset});
        }
      }
      for (const Inst& inst : block.insts) {
        for (const auto& [r, v] : inst.reads) {
          const auto d = def.find(v);
          if (d != def.end() && inside(d->second)) {
            out.push_back({p.blocks[d->second].offset, p.blocks[b].offset});
          }
        }
      }
    }
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

// The per-lane branches (by block) whose regions hold a block of `needs` (blocks where two
// host waves must meet, `take_needs`): the ones to take wave-wide
// (`structure::structure_wide`) so that every lane runs those blocks. None if one
// of them is a branch whose wave-wide meaning is not known (`Structured::wave_any`).
std::optional<std::vector<usize>> branches_around(const Structured& st, std::span<const usize> needs) {
  std::vector<usize> out;
  const auto regions = lane_regions(st);
  if (!regions) return std::nullopt;
  for (const auto& [d, region] : *regions) {
    bool holds = false;
    for (usize b : needs) holds = holds || at_or_false(region, b);
    if (holds) {
      if (!(d < st.wave_any.size() && st.wave_any[d])) return std::nullopt;
      out.push_back(d);
    }
  }
  return out;
}

// `branches_around` for the program being emitted: with `by_hash`'s alike list, the branches
// at which lanes may part are those `alike` finds.
std::optional<std::vector<usize>> branches_around_of(const Program& p, const Structured& st,
                                                     const resource::Resources& res, std::span<const usize> needs) {
  if (by_hash::current_lowering().alike) {
    const auto found = alike::find(p, st, res.waterfall.reads);
    if (!found) return std::nullopt;
    return found->branches_around(p, st, needs);
  }
  return branches_around(st, needs);
}

// Whether a refusal is of code that needs every lane of the wave where it stands (two host
// waves meeting there), which the other forms of the program may give it.
bool needs_every_lane(std::string_view what) {
  return what.ends_with("where not every lane runs") || what == kMaskElsewhere;
}

// VGPR values that are the same in every lane holding them (`all` is `all_lane_blocks`):
// written by an instruction every arriving lane runs (no guard), lane by lane, from scalars,
// constants and such values; or loaded from an address made of them. The compiler keeps
// wave-uniform data in VGPRs and fetches it with `v_readfirstlane`.
// shortcut: a value joined by a phi counts only where every predecessor is a block all lanes
// run (no lane branch can have split the arriving lanes); loop-carried values never do.
std::set<Value> lane_uniform(const Program& p, const Structured& st, const std::vector<bool>& all) {
  std::set<Value> same;
  for (usize b : ir::reverse_postorder(p.blocks)) {
    const ir::Block& block = p.blocks[b];
    bool whole = true;
    for (usize q : block.preds) whole = whole && at_or_false(all, q);
    for (const ir::Phi& phi : block.phis) {
      if (!(phi.reg.is_v() && whole)) continue;
      bool every = true;
      for (Value a : phi.args) every = every && same.contains(a);
      if (every) same.insert(phi.value);
    }
    for (usize i = 0; i < block.insts.size(); ++i) {
      const Inst& inst = block.insts[i];
      const std::string_view name = inst.name();
      const auto* v = std::get_if<gfx10::Valu>(&inst.fields);
      if (v == nullptr || v->dpp || v->sdwa || name.starts_with("v_mbcnt") || name.starts_with("v_cmpx") ||
          name.contains("lane")) {
        continue;
      }
      const std::vector<Operand>& ops = v->src;
      if (st.guards[b][i]) continue;  // lanes outside EXEC keep another value
      bool alike = true;
      for (const Operand& op : ops) {
        if (op.kind == Operand::Vector) {
          // every dword of the operand the instruction reads from that register on
          bool any = false, every = true;
          for (const auto& [r, x] : inst.reads) {
            if (r.is_v() && r.n() >= op.code) {
              any = true;
              every = every && same.contains(x);
            }
          }
          alike = any && every;
        } else if (op.kind == Operand::Scalar && op.code != gfx10::kNull) {
          // a scalar is one value; a lane mask is not, unless a compare of such values made it
          const auto x = inst.read(Reg::s(op.code));
          alike = !x || !is_mask(st, *x) || same.contains(*x);
        }
        if (!alike) break;
      }
      if (alike) {
        for (const auto& [r, w] : inst.writes) {
          if (!r.is_scc()) same.insert(w);
        }
      }
    }
  }
  return same;
}

// The compiler computes with scalars in VGPRs (a float operation has no scalar form) and
// takes the result back with `v_readfirstlane_b32`: every lane in EXEC holds the same number,
// a function of scalars. Two host waves need not exchange such a read (two or four group
// barriers): each lane computes the number itself, with the operation's operands replaced by
// the numbers they were made as, whether it is in EXEC or not (a lane outside EXEC keeps
// its register, which the value proper still says).
//
// A value is made of scalars when a plain operation (or a buffer load at such an address)
// writes it from constants, scalars the whole console wave shares, and such values; or a
// join brings such values over edges the wave takes together (`all`: the blocks every lane
// runs). An operand, and the read at the end, must stand where the lanes in EXEC all hold
// the made number: the write was not masked (every lane that passed it has it), or it was
// masked by an EXEC that holds every lane of the EXEC here and that no block between the
// two can have changed (`covers`).
// `shared` are the scalars that are not the wave's: a waterfall loop's first-lane reads and
// what a loop over a wave OR's own bits keeps per host wave, with all that derives from them.
// shortcut: with no lane in EXEC the console's first-lane read gives lane 0's register, which
// such a lane does not hold as made; the made number is given all the same. The compiler reads
// a first lane only for values it uses under that EXEC.
Made scalar_made(const Program& p, const Structured& st, const std::vector<bool>& all,
                 std::span<const Value> per_lane) {
  static constexpr std::string_view kPlain[] = {
      "v_mov_b32",        "v_add_f32",        "v_sub_f32",        "v_subrev_f32",     "v_mul_f32",
      "v_mul_legacy_f32", "v_rcp_f32",        "v_rcp_iflag_f32",  "v_rsq_f32",        "v_sqrt_f32",
      "v_max_f32",        "v_min_f32",        "v_fma_f32",        "v_mad_f32",        "v_mad_legacy_f32",
      "v_cvt_f32_u32",    "v_cvt_f32_i32",    "v_cvt_u32_f32",    "v_cvt_i32_f32",    "v_add_nc_u32",
      "v_sub_nc_u32",     "v_subrev_nc_u32",  "v_mul_lo_u32",     "v_mul_hi_u32",     "v_lshlrev_b32",
      "v_lshrrev_b32",    "v_ashrrev_i32",    "v_and_b32",        "v_or_b32",         "v_xor_b32",
      "v_not_b32",        "v_lshl_add_u32",   "v_add3_u32",       "v_min_u32",        "v_max_u32",
      "v_floor_f32",      "v_trunc_f32",      "v_rndne_f32",      "v_ceil_f32",       "v_cvt_f32_f16",
      "v_cvt_f32_ubyte0", "v_cvt_f32_ubyte1", "v_cvt_f32_ubyte2", "v_cvt_f32_ubyte3", "v_fma_mix_f32",
  };
  using Sites = std::vector<std::pair<usize, usize>>;
  const usize n = p.blocks.size();
  // scalars that derive from a per-lane or per-host-wave scalar (through scalars: what a
  // VGPR or a lane mask gives back to a scalar is a first lane, a lane or a ballot)
  const auto scalar = [](Reg r) { return r.is_scc() || (r.is_s() && r.n() != ir::kExec && r.n() != ir::kExec + 1); };
  std::set<Value> tainted(per_lane.begin(), per_lane.end());
  std::map<Value, usize> def;
  for (usize b = 0; b < n; ++b) {
    const ir::Block& block = p.blocks[b];
    for (const ir::Phi& phi : block.phis) def.insert_or_assign(phi.value, b);
    for (const Inst& i : block.insts) {
      for (const auto& w : i.writes) def.insert_or_assign(w.second, b);
    }
  }
  bool changed = !tainted.empty();
  while (changed) {
    changed = false;
    for (const ir::Block& block : p.blocks) {
      for (const ir::Phi& phi : block.phis) {
        if (!scalar(phi.reg)) continue;
        bool any = false;
        for (Value a : phi.args) any = any || tainted.contains(a);
        if (any) changed |= tainted.insert(phi.value).second;
      }
      for (const Inst& inst : block.insts) {
        bool any = false;
        for (const auto& r : inst.reads) any = any || (scalar(r.first) && tainted.contains(r.second));
        if (any) {
          for (const auto& w : inst.writes) {
            if (scalar(w.first)) changed |= tainted.insert(w.second).second;
          }
        }
      }
    }
  }
  // The blocks that can run after block `from` before one of `walls` runs again (the walls
  // themselves where reached).
  const auto onward = [&](usize from, const Sites& walls) {
    std::vector<bool> seen(n, false);
    std::vector<usize> stack = p.blocks[from].exit.successors();
    while (!stack.empty()) {
      const usize x = stack.back();
      stack.pop_back();
      const bool was = seen[x];
      seen[x] = true;
      if (was) continue;
      bool wall = false;
      for (const auto& w : walls) wall = wall || w.first == x;
      if (!wall) {
        for (usize s : p.blocks[x].exit.successors()) stack.push_back(s);
      }
    }
    return seen;
  };
  // Whether the lanes in EXEC at `at` were in EXEC at each of `sites` (the writes a made
  // value comes from; a lane that holds the value passed the one that wrote it last).
  structure::Bools bools = st.bools;
  const auto covers = [&](const Sites& sites, std::pair<usize, usize> at) {
    const std::optional<Bool> here = st.guards[at.first][at.second];
    for (const auto& [b, i] : sites) {
      const std::optional<Bool> there = st.guards[b][i];
      if (!there) continue;  // no lane passed that write outside EXEC
      const Bool g = *there;
      // EXEC here is that EXEC or a part of it (as functions of the lanes' mask bits;
      // what holds in every lane that enters this block counts for the lanes here)
      if (there != here && !(here && bools.implies(*here, g)) && !bools.implies(st.reach[at.first], g)) {
        return false;
      }
      if (b == at.first && i < at.second) continue;
      // That function names the same lanes as it did at the write, unless a value it
      // reads was written anew on the way from that write to here. A way that passes
      // another of the writes does not count: the value is then that one's.
      const std::vector<bool> after = onward(b, sites);
      for (const Atom& a : st.bools.support(g)) {
        for (Value v : a.values()) {
          const auto found = def.find(v);
          if (found == def.end()) continue;
          const usize d = found->second;
          if (!after[d]) continue;
          bool wall = false;
          for (const auto& w : sites) wall = wall || w.first == d;
          if (d == at.first || (!wall && onward(d, sites)[at.first])) return false;
        }
      }
    }
    return true;
  };
  std::vector<std::map<usize, wave::Section>> sections;
  sections.reserve(n);
  for (usize b = 0; b < n; ++b) sections.push_back(wave::sections(p, b));
  std::map<Value, Sites> sites;
  Made out;
  const std::vector<usize> order = ir::reverse_postorder(p.blocks);
  changed = true;
  while (changed) {
    changed = false;
    for (usize b : order) {
      const ir::Block& block = p.blocks[b];
      for (const ir::Phi& phi : block.phis) {
        if (!phi.reg.is_v() || sites.contains(phi.value)) continue;
        bool whole = true;
        for (usize q : block.preds) whole = whole && at_or_false(all, q);
        if (!whole) continue;
        bool made = true;
        for (Value a : phi.args) made = made && sites.contains(a);
        if (!made) continue;
        Sites from;
        for (Value a : phi.args) {
          const Sites& of = sites.at(a);
          from.insert(from.end(), of.begin(), of.end());
        }
        std::sort(from.begin(), from.end());
        from.erase(std::unique(from.begin(), from.end()), from.end());
        sites.insert_or_assign(phi.value, std::move(from));
        out.makes.insert(phi.value);
        changed = true;
      }
      for (usize i = 0; i < block.insts.size(); ++i) {
        const Inst& inst = block.insts[i];
        const std::string_view name = inst.name();
        bool in_section = false;
        for (const auto& [s, sec] : sections[b]) in_section = in_section || (i > s && i < sec.end);
        if (in_section) continue;
        const auto made_at = [&](u8 reg) {
          const auto y = inst.read(Reg::v(reg));
          if (!y) return false;
          const auto s = sites.find(*y);
          return s != sites.end() && covers(s->second, {b, i});
        };
        if (name == "v_readfirstlane_b32") {
          if (const auto* v = std::get_if<gfx10::Valu>(&inst.fields);
              v != nullptr && !v->src.empty() && v->src[0].kind == Operand::Vector && made_at(v->src[0].code)) {
            changed |= out.reads.insert({b, i}).second;
          }
          continue;
        }
        if (out.evals.contains({b, i})) continue;
        // (scalars: the wave's own, and no lane mask but EXEC)
        bool skip = inst.writes.empty();
        for (const auto& [r, x] : inst.reads) skip = skip || (scalar(r) && (tainted.contains(x) || is_mask(st, x)));
        for (const auto& w : inst.writes) skip = skip || !w.first.is_v();
        if (skip) continue;
        bool ok = false;
        if (const auto* v = std::get_if<gfx10::Valu>(&inst.fields)) {
          ok = std::find(std::begin(kPlain), std::end(kPlain), name) != std::end(kPlain) && !v->dpp && !v->sdwa &&
               inst.writes.size() == 1 && v->dst && v->dst->kind == Operand::Vector && v->dst->dwords == 1;
          if (ok) {
            for (const Operand& op : v->src) {
              bool fits = false;
              switch (op.kind) {
                case Operand::Vector: fits = op.dwords == 1 && made_at(op.code); break;
                case Operand::Scalar:
                case Operand::Const:
                case Operand::Literal: fits = true; break;
                default: fits = false; break;
              }
              if (!fits) {
                ok = false;
                break;
              }
            }
          }
        } else if (const auto* buffer = std::get_if<fields::Buffer>(&inst.fields)) {
          ok = name.starts_with("buffer_load_") && !buffer->lds && !buffer->tfe &&
               (buffer->soffset.kind == Operand::Scalar || buffer->soffset.kind == Operand::Const);
          if (ok && buffer->addr.kind == Operand::Vector && (buffer->offen || buffer->idxen)) {
            for (u8 k = 0; k < buffer->addr.dwords && ok; ++k) ok = made_at(static_cast<u8>(buffer->addr.code + k));
          }
        } else if (const auto* image = std::get_if<fields::Image>(&inst.fields)) {
          ok = name == "image_load" || name == "image_load_mip";
          if (ok) {
            for (const Operand& op : image->addr) {
              if (op.kind != Operand::Vector) {
                ok = false;
                break;
              }
              for (u8 k = 0; k < op.dwords && ok; ++k) ok = made_at(static_cast<u8>(op.code + k));
              if (!ok) break;
            }
          }
        }
        if (ok) {
          for (const auto& w : inst.writes) {
            sites.insert_or_assign(w.second, Sites{{b, i}});
            out.makes.insert(w.second);
          }
          out.evals.insert({b, i});
          changed = true;
        }
      }
    }
  }
  return out;
}

}  // namespace larp::shader::emit::lower
