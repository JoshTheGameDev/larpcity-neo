// neo_shader_dump <file.cdxil>: prints the native GFX10 programs in a shader container saved by LARP_SHADER_SAVE
// as SP3 text, with each program's stage, user SGPRs and used resources.
#include <cstdio>
#include <format>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "larp/shader/dxbc.h"
#include "larp/shader/gfx10.h"
#include "larp/shader/gfx10_sp3.h"
#include "larp/shader/native.h"

using namespace larp;
namespace s = larp::shader;
namespace g = larp::shader::gfx10;

namespace {

const char* stage_text(s::HwStage stage) noexcept {
  switch (stage) {
    case s::HwStage::Vs: return "vs (vertex)";
    case s::HwStage::Ps: return "ps (pixel)";
    case s::HwStage::Ms: return "ms (mesh)";
    case s::HwStage::Cs: return "cs (compute)";
    case s::HwStage::Ls: return "ls";
    case s::HwStage::Hs: return "hs";
    case s::HwStage::Es: return "es";
    case s::HwStage::Gs: return "gs";
  }
  return "?";
}

std::string root_text(s::RootType type) {
  switch (type) {
    case s::RootType::Constants: return "Constants";
    case s::RootType::Descriptor: return "Descriptor";
    case s::RootType::Table: return "Table";
    case s::RootType::ImmediateSampler: return "ImmediateSampler";
    case s::RootType::ResourceHeap: return "ResourceHeap";
    case s::RootType::SamplerHeap: return "SamplerHeap";
  }
  return std::format("Other({})", static_cast<u32>(type));
}

std::string resource_text(s::ResourceType type) {
  switch (type) {
    case s::ResourceType::Srv: return "Srv";
    case s::ResourceType::Sampler: return "Sampler";
    case s::ResourceType::Cbv: return "Cbv";
    case s::ResourceType::Uav: return "Uav";
  }
  return std::format("Other({})", static_cast<u32>(type));
}

bool dump_program(const s::NativeProgram& p, usize index) {
  const auto code = g::decode(p.code);
  if (!code) {
    const std::string error = std::format("decode error at offset {:#x}: {}\n", code.error().offset,
                                          code.error().reason);
    std::fputs(error.c_str(), stderr);
    return false;
  }
  std::printf("== program %zu stage=%s wave=%s vgprs=%u ==\n", index, stage_text(p.stage),
              p.wave64 ? "wave64" : "wave32", static_cast<unsigned>(p.vgprs));
  if (const auto* cs = std::get_if<s::ComputeIo>(&p.io)) {
    std::printf("compute user_sgprs=%u initialized_sgprs=%u threads=%ux%ux%u lds_bytes=%u\n",
                static_cast<unsigned>(cs->user_sgprs()), static_cast<unsigned>(cs->initialized_sgprs()),
                cs->threads[0], cs->threads[1], cs->threads[2], cs->lds_bytes());
  }
  std::printf("layout %zu\n", p.layout.size());
  for (usize i = 0; i < p.layout.size(); ++i) {
    const s::RootParam& r = p.layout[i];
    const std::string root = root_text(r.root);
    std::printf("  layout[%zu] root=%s table_offset_dwords=%u sgprs=%u base_register=%u user_data=%u slot=%u\n", i,
                root.c_str(), r.table_offset_dwords, r.sgprs, r.base_register,
                static_cast<unsigned>(r.user_data), static_cast<unsigned>(r.slot));
  }
  std::printf("used %zu\n", p.used.size());
  for (usize i = 0; i < p.used.size(); ++i) {
    const s::UsedResource& u = p.used[i];
    const std::string kind = resource_text(u.kind);
    const std::string root = root_text(u.root);
    std::printf(
        "  used[%zu] kind=%s root=%s table_offset_dwords=%u lower_bound=%u stride=%u dwords=%u user_data=%u "
        "slot=%u\n",
        i, kind.c_str(), root.c_str(), u.table_offset_dwords, u.lower_bound, u.stride,
        static_cast<unsigned>(u.dwords), static_cast<unsigned>(u.user_data), static_cast<unsigned>(u.slot));
  }
  for (const g::Instruction& inst : *code) {
    const std::string line = std::format("{:#06x}  {}\n", inst.offset, g::text(inst, p.wave64));
    std::fputs(line.c_str(), stdout);
  }
  return true;
}

int run(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: neo_shader_dump <file.cdxil>\n");
    return 2;
  }
  std::ifstream in(argv[1], std::ios::binary);
  if (!in) {
    std::fprintf(stderr, "cannot open %s\n", argv[1]);
    return 1;
  }
  const std::vector<u8> file((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (file.empty()) {
    std::fprintf(stderr, "cannot read %s\n", argv[1]);
    return 1;
  }
  const auto container = s::Container::parse(file);
  if (!container) {
    std::fprintf(stderr, "parse failed: %s\n", container.error().message().c_str());
    return 1;
  }
  const s::Part* const part = container->part(s::fourcc::kDxil);
  if (part == nullptr) {
    std::fprintf(stderr, "no DXIL part in %s\n", argv[1]);
    return 1;
  }
  const auto programs = s::native_programs(part->data);
  if (!programs) {
    std::fprintf(stderr, "native programs failed: %s\n", programs.error().message().c_str());
    return 1;
  }
  if (programs->empty()) {
    std::printf("no native programs\n");
    return 0;
  }
  for (usize i = 0; i < programs->size(); ++i) {
    if (!dump_program((*programs)[i], i)) {
      // Output already written to stdout for earlier programs stays there, as with the tool's other errors: the
      // failing program prints nothing on stdout, its diagnostic goes to stderr, and no later program is dumped.
      return 1;
    }
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) { return run(argc, argv); }
