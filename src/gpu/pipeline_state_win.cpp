#include "larp/gpu/pipeline_state.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>

#include "larp/gpu/formats.h"

namespace larp::gpu::pipeline {
namespace {

template <class T>
T read_at(const u8* at) {
  T v;
  std::memcpy(&v, at, sizeof v);
  return v;
}

// Integer render target formats: D3D12 cannot blend into them.
bool integer_format(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SINT: return true;
    default: return false;
  }
}

// ---- The Rust's derived `{:?}` of the windows crate's structures ----

void num(std::string& out, i64 v) { out += std::to_string(v); }
void unum(std::string& out, u64 v) { out += std::to_string(v); }
// A newtype: `NAME(value)`.
void wrapped(std::string& out, std::string_view name, i64 v) {
  out += name;
  out += '(';
  num(out, v);
  out += ')';
}
// A D3D12 enum: the windows crate's newtype holds an i32. MSVC gives an unfixed enum int, GCC unsigned int when
// no enumerator is negative, so the value goes through i32 (D3D12_BLEND(-1), not D3D12_BLEND(4294967295)).
template <class E>
  requires std::is_enum_v<E>
void wrapped(std::string& out, std::string_view name, E v) {
  wrapped(out, name, i64{static_cast<i32>(v)});
}
void boolean(std::string& out, BOOL v) { wrapped(out, "BOOL", v); }

void target_blend(std::string& out, const D3D12_RENDER_TARGET_BLEND_DESC& t) {
  out += "D3D12_RENDER_TARGET_BLEND_DESC { BlendEnable: ";
  boolean(out, t.BlendEnable);
  out += ", LogicOpEnable: ";
  boolean(out, t.LogicOpEnable);
  out += ", SrcBlend: ";
  wrapped(out, "D3D12_BLEND", t.SrcBlend);
  out += ", DestBlend: ";
  wrapped(out, "D3D12_BLEND", t.DestBlend);
  out += ", BlendOp: ";
  wrapped(out, "D3D12_BLEND_OP", t.BlendOp);
  out += ", SrcBlendAlpha: ";
  wrapped(out, "D3D12_BLEND", t.SrcBlendAlpha);
  out += ", DestBlendAlpha: ";
  wrapped(out, "D3D12_BLEND", t.DestBlendAlpha);
  out += ", BlendOpAlpha: ";
  wrapped(out, "D3D12_BLEND_OP", t.BlendOpAlpha);
  out += ", LogicOp: ";
  wrapped(out, "D3D12_LOGIC_OP", t.LogicOp);
  out += ", RenderTargetWriteMask: ";
  unum(out, t.RenderTargetWriteMask);
  out += " }";
}

void blend_desc(std::string& out, const D3D12_BLEND_DESC& b) {
  out += "D3D12_BLEND_DESC { AlphaToCoverageEnable: ";
  boolean(out, b.AlphaToCoverageEnable);
  out += ", IndependentBlendEnable: ";
  boolean(out, b.IndependentBlendEnable);
  out += ", RenderTarget: [";
  for (usize i = 0; i < 8; ++i) {
    if (i != 0) out += ", ";
    target_blend(out, b.RenderTarget[i]);
  }
  out += "] }";
}

void rasterizer_desc(std::string& out, const D3D12_RASTERIZER_DESC& r) {
  out += "D3D12_RASTERIZER_DESC { FillMode: ";
  wrapped(out, "D3D12_FILL_MODE", r.FillMode);
  out += ", CullMode: ";
  wrapped(out, "D3D12_CULL_MODE", r.CullMode);
  out += ", FrontCounterClockwise: ";
  boolean(out, r.FrontCounterClockwise);
  out += ", DepthBias: ";
  num(out, r.DepthBias);
  out += ", DepthBiasClamp: ";
  out += detail::debug_f32(r.DepthBiasClamp);
  out += ", SlopeScaledDepthBias: ";
  out += detail::debug_f32(r.SlopeScaledDepthBias);
  out += ", DepthClipEnable: ";
  boolean(out, r.DepthClipEnable);
  out += ", MultisampleEnable: ";
  boolean(out, r.MultisampleEnable);
  out += ", AntialiasedLineEnable: ";
  boolean(out, r.AntialiasedLineEnable);
  out += ", ForcedSampleCount: ";
  unum(out, r.ForcedSampleCount);
  out += ", ConservativeRaster: ";
  wrapped(out, "D3D12_CONSERVATIVE_RASTERIZATION_MODE", r.ConservativeRaster);
  out += " }";
}

void stencil_op(std::string& out, const D3D12_DEPTH_STENCILOP_DESC& f) {
  out += "D3D12_DEPTH_STENCILOP_DESC { StencilFailOp: ";
  wrapped(out, "D3D12_STENCIL_OP", f.StencilFailOp);
  out += ", StencilDepthFailOp: ";
  wrapped(out, "D3D12_STENCIL_OP", f.StencilDepthFailOp);
  out += ", StencilPassOp: ";
  wrapped(out, "D3D12_STENCIL_OP", f.StencilPassOp);
  out += ", StencilFunc: ";
  wrapped(out, "D3D12_COMPARISON_FUNC", f.StencilFunc);
  out += " }";
}

void depth_desc(std::string& out, const D3D12_DEPTH_STENCIL_DESC& d) {
  out += "D3D12_DEPTH_STENCIL_DESC { DepthEnable: ";
  boolean(out, d.DepthEnable);
  out += ", DepthWriteMask: ";
  wrapped(out, "D3D12_DEPTH_WRITE_MASK", d.DepthWriteMask);
  out += ", DepthFunc: ";
  wrapped(out, "D3D12_COMPARISON_FUNC", d.DepthFunc);
  out += ", StencilEnable: ";
  boolean(out, d.StencilEnable);
  out += ", StencilReadMask: ";
  unum(out, d.StencilReadMask);
  out += ", StencilWriteMask: ";
  unum(out, d.StencilWriteMask);
  out += ", FrontFace: ";
  stencil_op(out, d.FrontFace);
  out += ", BackFace: ";
  stencil_op(out, d.BackFace);
  out += " }";
}

void targets_desc(std::string& out, const D3D12_RT_FORMAT_ARRAY& t) {
  out += "D3D12_RT_FORMAT_ARRAY { RTFormats: [";
  for (usize i = 0; i < 8; ++i) {
    if (i != 0) out += ", ";
    wrapped(out, "DXGI_FORMAT", t.RTFormats[i]);
  }
  out += "], NumRenderTargets: ";
  unum(out, t.NumRenderTargets);
  out += " }";
}

}  // namespace

namespace detail {

std::string debug_f32(f32 v) {
  if (std::isnan(v)) return "NaN";
  if (std::isinf(v)) return v < 0 ? "-inf" : "inf";
  // The shortest digits that read back as `v`, as d.ddde[+-]XX.
  std::array<char, 32> buffer{};
  const auto done = std::to_chars(buffer.data(), buffer.data() + buffer.size(), v, std::chars_format::scientific);
  const std::string_view text(buffer.data(), static_cast<usize>(done.ptr - buffer.data()));
  const bool negative = text.starts_with('-');
  const usize e = text.find('e');
  std::string digits;
  for (const char c : text.substr(negative ? 1 : 0, e - (negative ? 1 : 0)))
    if (c != '.') digits += c;
  int exponent = 0;
  const std::string_view exp_text = text.substr(e + 1);
  std::from_chars(exp_text.data() + (exp_text.starts_with('+') ? 1 : 0), exp_text.data() + exp_text.size(), exponent);
  const f32 abs = std::fabs(v);
  // Where two texts of that length read back as `v` and `v` lies exactly
  // between them, Rust takes the upper one (to_chars takes the even one).
  {
    std::array<char, 200> exact{};
    const auto all = std::to_chars(exact.data(), exact.data() + exact.size(), abs, std::chars_format::scientific, 150);
    std::string_view rest(exact.data(), static_cast<usize>(all.ptr - exact.data()));
    rest = rest.substr(0, rest.find('e'));
    std::string every;
    for (const char c : rest)
      if (c != '.') every += c;
    const std::string_view tail = std::string_view(every).substr(std::min(digits.size(), every.size()));
    const bool tie = tail.starts_with('5') && tail.find_first_not_of('0', 1) == std::string_view::npos;
    if (tie && every.compare(0, digits.size(), digits) == 0 && digits.find_first_not_of('9') != std::string::npos) {
      std::string upper = digits;
      for (usize i = upper.size(); i-- > 0;) {
        if (upper[i] != '9') {
          ++upper[i];
          break;
        }
        upper[i] = '0';
      }
      const std::string text_up =
          upper.substr(0, 1) + (upper.size() > 1 ? "." + upper.substr(1) : "") + "e" + std::to_string(exponent);
      f32 back = 0;
      const auto read = std::from_chars(text_up.data(), text_up.data() + text_up.size(), back);
      if (read.ec == std::errc() && back == abs) digits = std::move(upper);
    }
  }
  std::string out = negative ? "-" : "";
  if ((abs != 0.0f && abs < 1e-4f) || abs >= 1e+16f) {
    out += digits[0];
    if (digits.size() > 1) {
      out += '.';
      out += digits.substr(1);
    }
    out += 'e';
    out += std::to_string(exponent);
    return out;
  }
  if (exponent < 0) {
    out += "0.";
    out.append(static_cast<usize>(-exponent - 1), '0');
    out += digits;
    return out;
  }
  const usize whole = static_cast<usize>(exponent) + 1;
  if (digits.size() <= whole) {
    out += digits;
    out.append(whole - digits.size(), '0');
    out += ".0";
  } else {
    out += digits.substr(0, whole);
    out += '.';
    out += digits.substr(whole);
  }
  return out;
}

std::string debug_cstr(std::string_view bytes) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out = "\"";
  for (const char c : bytes) {
    const u8 b = static_cast<u8>(c);
    switch (b) {
      case '\t': out += "\\t"; break;
      case '\r': out += "\\r"; break;
      case '\n': out += "\\n"; break;
      case '\'': out += "\\'"; break;
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      default:
        if (b >= 0x20 && b < 0x7f) {
          out += c;
        } else {
          out += "\\x";
          out += kHex[b >> 4];
          out += kHex[b & 15];
        }
    }
  }
  out += '"';
  return out;
}

// Of text that is printable ASCII (what debug_cstr and numbers make).
std::string debug_str(std::string_view text) {
  std::string out = "\"";
  for (const char c : text) {
    switch (c) {
      case '\0': out += "\\0"; break;
      case '\t': out += "\\t"; break;
      case '\r': out += "\\r"; break;
      case '\n': out += "\\n"; break;
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      default: out += c;
    }
  }
  out += '"';
  return out;
}

}  // namespace detail

GraphicsState::GraphicsState() noexcept : blend{}, rasterizer{}, depth{}, targets{}, samples{1, 0} {
  D3D12_RENDER_TARGET_BLEND_DESC target{};
  target.SrcBlend = D3D12_BLEND_ONE;
  target.DestBlend = D3D12_BLEND_ZERO;
  target.BlendOp = D3D12_BLEND_OP_ADD;
  target.SrcBlendAlpha = D3D12_BLEND_ONE;
  target.DestBlendAlpha = D3D12_BLEND_ZERO;
  target.BlendOpAlpha = D3D12_BLEND_OP_ADD;
  target.LogicOp = D3D12_LOGIC_OP_NOOP;
  target.RenderTargetWriteMask = static_cast<u8>(D3D12_COLOR_WRITE_ENABLE_ALL);
  for (auto& t : blend.RenderTarget) t = target;
  rasterizer.FillMode = D3D12_FILL_MODE_SOLID;
  rasterizer.CullMode = D3D12_CULL_MODE_BACK;
  rasterizer.DepthClipEnable = TRUE;
  const D3D12_DEPTH_STENCILOP_DESC keep{D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                        D3D12_COMPARISON_FUNC_ALWAYS};
  depth.DepthEnable = TRUE;
  depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
  depth.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
  depth.StencilReadMask = 0xff;
  depth.StencilWriteMask = 0xff;
  depth.FrontFace = keep;
  depth.BackFace = keep;
}

D3D12_BLEND_DESC host_blend(const D3D12_BLEND_DESC& blend, const D3D12_RT_FORMAT_ARRAY& targets) noexcept {
  const usize count = std::min<usize>(targets.NumRenderTargets, 8);
  const bool per_target = blend.IndependentBlendEnable != 0;
  const auto blends = [&](usize i) { return blend.RenderTarget[per_target ? i : 0].BlendEnable != 0; };
  bool any = false;
  for (usize i = 0; i < count; ++i) any = any || (integer_format(targets.RTFormats[i]) && blends(i));
  if (!any) return blend;
  D3D12_BLEND_DESC host = blend;
  if (!per_target) {
    host.IndependentBlendEnable = TRUE;
    for (auto& t : host.RenderTarget) t = blend.RenderTarget[0];
  }
  for (usize i = 0; i < count; ++i)
    if (integer_format(targets.RTFormats[i])) host.RenderTarget[i].BlendEnable = FALSE;
  return host;
}

bool GraphicsState::read(u32 kind, const u8* at) {
  const u8* const data = at + 4;
  switch (kind) {
    case 8: blend = read_at<D3D12_BLEND_DESC>(data); break;
    case 9: sample_mask = read_at<u32>(data); break;
    case 10: rasterizer = read_at<D3D12_RASTERIZER_DESC>(data); break;
    case 11:
      depth = read_at<D3D12_DEPTH_STENCIL_DESC>(data);
      depth_bounds = false;
      break;
    case 21: {
      const auto d = read_at<D3D12_DEPTH_STENCIL_DESC1>(data);
      depth_bounds = d.DepthBoundsTestEnable != 0;
      depth = D3D12_DEPTH_STENCIL_DESC{d.DepthEnable,      d.DepthWriteMask,   d.DepthFunc, d.StencilEnable,
                                       d.StencilReadMask, d.StencilWriteMask, d.FrontFace, d.BackFace};
      break;
    }
    case 12: {
      const auto layout = read_at<D3D12_INPUT_LAYOUT_DESC>(at + 8);
      if (layout.pInputElementDescs == nullptr) return false;
      names.clear();
      inputs.clear();
      names.reserve(layout.NumElements);
      inputs.reserve(layout.NumElements);
      for (u32 i = 0; i < layout.NumElements; ++i) {
        // (the title's elements may lie unaligned)
        D3D12_INPUT_ELEMENT_DESC e = read_at<D3D12_INPUT_ELEMENT_DESC>(
            reinterpret_cast<const u8*>(layout.pInputElementDescs) + usize{i} * sizeof(D3D12_INPUT_ELEMENT_DESC));
        const usize len = std::strlen(e.SemanticName);
        auto name = std::make_unique<char[]>(len + 1);
        std::memcpy(name.get(), e.SemanticName, len + 1);
        e.SemanticName = name.get();
        e.Format = static_cast<DXGI_FORMAT>(static_cast<i32>(formats::pc_format(static_cast<u32>(e.Format))));
        names.push_back(std::move(name));
        inputs.push_back(e);
      }
      break;
    }
    case 13: strip_cut = static_cast<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>(read_at<i32>(data)); break;
    case 14: topology = static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(read_at<i32>(data)); break;
    case 15:
      targets = read_at<D3D12_RT_FORMAT_ARRAY>(data);
      for (auto& f : targets.RTFormats)
        f = static_cast<DXGI_FORMAT>(
            static_cast<i32>(formats::target_format(formats::pc_format(static_cast<u32>(f)))));
      break;
    case 16:
      depth_format = static_cast<DXGI_FORMAT>(static_cast<i32>(formats::pc_format(read_at<u32>(data))));
      break;
    case 17: samples = read_at<DXGI_SAMPLE_DESC>(data); break;
    default: return false;
  }
  return true;
}

// Everything this description depends on must come from a file in LARP_PIPELINE_DESC_SOURCES (CMakeLists.txt): the warm
// manifest's identity hashes those files, and one missing from the list only leaves a stale manifest (pipelines
// compiled in play again, never a wrong one).
std::string GraphicsState::describe() const {
  std::string out;
  blend_desc(out, blend);
  out += ' ';
  unum(out, sample_mask);
  out += ' ';
  rasterizer_desc(out, rasterizer);
  out += ' ';
  depth_desc(out, depth);
  if (depth_bounds) out += " depth-bounds";
  out += " [";
  for (usize i = 0; i < inputs.size(); ++i) {
    const D3D12_INPUT_ELEMENT_DESC& e = inputs[i];
    std::string element = detail::debug_cstr(names[i].get());
    for (const i64 v : {i64{e.SemanticIndex}, i64{static_cast<i32>(e.Format)}, i64{e.InputSlot},
                        i64{e.AlignedByteOffset}, i64{static_cast<i32>(e.InputSlotClass)},
                        i64{e.InstanceDataStepRate}}) {
      element += ' ';
      num(element, v);
    }
    if (i != 0) out += ", ";
    out += detail::debug_str(element);
  }
  out += "] ";
  num(out, static_cast<i32>(strip_cut));
  out += ' ';
  num(out, static_cast<i32>(topology));
  out += ' ';
  targets_desc(out, targets);
  out += ' ';
  num(out, static_cast<i32>(depth_format));
  out += " DXGI_SAMPLE_DESC { Count: ";
  unum(out, samples.Count);
  out += ", Quality: ";
  unum(out, samples.Quality);
  out += " }";
  return out;
}

bool GraphicsState::takes_quad_mask() const noexcept {
  return depth.DepthEnable != 0 && static_cast<i32>(depth_format) == 20 && static_cast<i32>(topology) == 3 &&
         samples.Count == 1;
}

void GraphicsState::set_input_layout(std::span<const std::string> semantic_names,
                                     std::span<const std::array<u32, 6>> fields) {
  names.clear();
  inputs.clear();
  names.reserve(semantic_names.size());
  for (const std::string& text : semantic_names) {
    auto name = std::make_unique<char[]>(text.size() + 1);
    std::memcpy(name.get(), text.data(), text.size());
    name[text.size()] = '\0';
    names.push_back(std::move(name));
  }
  const usize count = std::min(names.size(), fields.size());
  inputs.reserve(count);
  for (usize i = 0; i < count; ++i) {
    const auto& f = fields[i];
    D3D12_INPUT_ELEMENT_DESC e{};
    e.SemanticName = names[i].get();
    e.SemanticIndex = f[0];
    e.Format = static_cast<DXGI_FORMAT>(static_cast<i32>(formats::pc_format(f[1])));
    e.InputSlot = f[2];
    e.AlignedByteOffset = f[3];
    e.InputSlotClass = static_cast<D3D12_INPUT_CLASSIFICATION>(static_cast<i32>(f[4]));
    e.InstanceDataStepRate = f[5];
    inputs.push_back(e);
  }
}

D3D12_DEPTH_STENCIL_DESC1 GraphicsState::depth1() const noexcept {
  D3D12_DEPTH_STENCIL_DESC1 d{};
  d.DepthEnable = depth.DepthEnable;
  d.DepthWriteMask = depth.DepthWriteMask;
  d.DepthFunc = depth.DepthFunc;
  d.StencilEnable = depth.StencilEnable;
  d.StencilReadMask = depth.StencilReadMask;
  d.StencilWriteMask = depth.StencilWriteMask;
  d.FrontFace = depth.FrontFace;
  d.BackFace = depth.BackFace;
  d.DepthBoundsTestEnable = depth_bounds ? TRUE : FALSE;
  return d;
}

u32 GraphicsState::slots() const noexcept {
  u32 mask = 0;
  for (const auto& e : inputs) mask |= u32{1} << std::min<u32>(e.InputSlot, 31);
  return mask;
}

std::vector<Input> GraphicsState::elements() const {
  std::array<u32, 32> next{};
  std::vector<Input> out;
  out.reserve(inputs.size());
  for (const auto& e : inputs) {
    const usize slot = std::min<u32>(e.InputSlot, 31);
    const u32 format = static_cast<u32>(e.Format);
    const u32 offset = e.AlignedByteOffset == D3D12_APPEND_ALIGNED_ELEMENT ? next[slot] : e.AlignedByteOffset;
    const auto element = formats::element(format);
    const u32 bytes = element ? static_cast<u32>(element->first) : 0;
    // Saturating: a catalog record can name an offset near the u32's end.
    next[slot] = bytes > ~u32{0} - offset ? ~u32{0} : offset + bytes;
    out.push_back(Input{static_cast<u32>(slot), offset, format,
                        e.InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA});
  }
  return out;
}

}  // namespace larp::gpu::pipeline
