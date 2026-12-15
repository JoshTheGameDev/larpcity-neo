#include "larp/gpu/dof.h"

#include <atomic>
#include <cctype>
#include <cstdlib>

namespace larp::gpu::dof {
namespace {

constexpr Program p(std::string_view hash, std::string_view name, Role role) noexcept {
  return Program{hash, name[0] == 'C' ? std::string_view("compute") : std::string_view("pixel"), name, role};
}

constexpr Program kPrograms[] = {
    p("4996d173208d83eb", "CS_AutofocusSceneDepthScanInitialReduction_cac01a67", Role::Focus),
    p("c3ed1564a33b2649", "CS_AutofocusSceneDepthScanFinalReduction_a00a21f4", Role::Focus),
    p("2bfdc19dc1f25b3a", "CS_ComputeLensParameters_42442947", Role::Lens),
    p("317f9d22d946ff2e", "CS_TileClassificationDownsample8x8_3a39267b", Role::Classify),
    p("291822a279c07067", "CS_DOF2TileClassificationDownsample8x8_3a39267b", Role::Classify),
    p("6aa0d2e1c65940f3", "CS_TileClassificationDownsample3x3_202d41a7", Role::Classify),
    p("2b17036bf3a1d615", "CS_TileClassificationNeighborhood3x3_f310e022", Role::Classify),
    p("f83f0ca30c60c3ac", "CS_TileClassificationNeighborhood3x3WithLookingGlassMask_f310e022", Role::Classify),
    p("f8a6133bfedc5759", "CS_TileClassificationNeighborhoodBoundary_38d976c4", Role::Classify),
    p("625d0224090f4914", "CS_PrefilterColor_ff3b9f16", Role::Prefilter),
    p("445c61b3089eb8f0", "CS_TileClassificationNeighborhoodBoundaryWithLookingGlassMask_38d976c4", Role::Classify),
    p("44fdeb707f882b7d", "CS_PrefilterBoundaryColor_2f0c1193", Role::Prefilter),
    p("eeed5064d5ad1c77", "CS_PrefilterColorFullRes_ff3b9f16", Role::Prefilter),
    p("2d6aa72e59ad512f", "CS_PrefilterBoundaryColorFullRes_2f0c1193", Role::Prefilter),
    p("3e899614f7e93280", "CS_SkipPrefilterColor_396b0e7d", Role::SkipPrefilter),
    p("71a05a51672e23a0", "CS_SimpleMainBlur_84889d4c", Role::Blur),
    p("03c01507703d7449", "CS_MainBlur_446b3af2", Role::Blur),
    p("0e0a8a266fe79a4a", "CS_SkipComposite_a818a0ae", Role::SkipComposite),
    p("e080e6a7cfb63a5b", "CS_ResetIndirectArgsBuffer_6615455a", Role::Args),
    p("8bdf68156179f2a0", "CS_Composite_19260497", Role::Composite),
    p("83d6b67393c1aa6d", "CS_SceneColorTemporalResolveDOFAware_ecd3fb1f", Role::AwareResolve),
    p("857144d087e8dbcb", "CS_SceneColorTemporalResolveWithLumaDOFAware_ecd3fb1f", Role::AwareResolve),
    p("c89f7bd38af4f529", "CS_SceneColorTemporalResolveDualOutputDOFAware_ecd3fb1f", Role::AwareResolve),
    p("b2b1ea29bc3987db", "CS_SceneColorTemporalResolveDualOutputWithLumaDOFAware_ecd3fb1f", Role::AwareResolve),
    p("2d4c9dc7640457e3", "PS_DownsampleDepth_03f5dec9", Role::Downsample),
    p("121bc9395ebef4c4", "PS_CopyDepth_03f5dec9", Role::Downsample),
    p("f987c56098b9faff", "PS_DownsampleColorAndCoC_2b2010b8", Role::Downsample),
    p("4786c6423491f17d", "PS_CopyColorAndCoC_c03c8b08", Role::Downsample),
    p("1dca253e4b0cc674", "PS_ClassificationTileDownsampleHorizontal_1ee0b30c", Role::Classify),
    p("6fb761d66618176d", "PS_ClassificationTileDownsampleVertical_48d51892", Role::Classify),
    p("d3a69677311a5eae", "PS_ClassificationTileNeighborhood_48d51892", Role::Classify),
    p("517d613c209f134e", "PS_PrefilterColor_dc42531a", Role::Prefilter),
    p("fa656998b7943391", "PS_PrefilterColorFullRes_dc42531a", Role::Prefilter),
    p("b8f550455b003db7", "PS_MainBlur_63780026", Role::Blur),
    p("fc1d3a0b71275bae", "PS_Composite_1c84c9be", Role::Composite),
    p("456f02b52910aabc", "PS_CompositeIndirectDrawBlend_b2bfd10d", Role::Composite),
};

}  // namespace

std::span<const Program> programs() noexcept { return kPrograms; }

const Program* program(std::string_view hash) noexcept {
  for (const Program& p : kPrograms)
    if (p.hash == hash) return &p;
  return nullptr;
}

namespace {

std::atomic<u8> g_skip_override{0};  // 0 = unset (check LARP_DOF), 1 = keep DoF, 2 = skip DoF

bool env_skip_dof() noexcept {
  static const bool cached = []() noexcept -> bool {
    const char* const raw = std::getenv("LARP_DOF");  // NOLINT(concurrency-mt-unsafe)
    if (raw == nullptr) return false;
    std::string_view s(raw);
    const auto is_blank = [](char c) noexcept { return c == ' ' || (c >= '\t' && c <= '\r'); };
    while (!s.empty() && is_blank(s.front())) s.remove_prefix(1);
    while (!s.empty() && is_blank(s.back())) s.remove_suffix(1);
    const auto ieq = [&](std::string_view lit) noexcept {
      if (s.size() != lit.size()) return false;
      for (usize i = 0; i < s.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) != static_cast<unsigned char>(lit[i])) return false;
      }
      return true;
    };
    return ieq("0") || ieq("off") || ieq("false") || ieq("no");
  }();
  return cached;
}

}  // namespace

void set_skip(bool skip) noexcept { g_skip_override.store(skip ? 2u : 1u, std::memory_order_relaxed); }

bool skip_enabled() noexcept {
  switch (g_skip_override.load(std::memory_order_relaxed)) {
    case 1: return false;
    case 2: return true;
    default: return env_skip_dof();
  }
}

bool skip_program(std::string_view hash) noexcept {
  if (!skip_enabled() || hash.size() != 16) return false;
  const Program* const p = program(hash);
  if (p == nullptr) return false;
  switch (p->role) {
    case Role::Downsample:
    case Role::Classify:
    case Role::Prefilter:
    case Role::Blur: return true;
    case Role::Composite: return p->hash == "456f02b52910aabc";
    default: return false;
  }
}

}  // namespace larp::gpu::dof
