// The colour without the interface (hudless.rs): the switch, the composite's
// shaders, and what a present finds when no copy was submitted for it.
#include <d3d12.h>

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "check.h"
#include "larp/gpu/hudless.h"

using namespace larp;
namespace hl = larp::gpu::hudless;
namespace pl = larp::gpu::pipeline;

namespace {

class FakeTex final : public ID3D12Resource {
 public:
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override {
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG left = --refs_;
    if (left == 0) delete this;
    return left;
  }
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void** out) override {
    *out = nullptr;
    return E_NOINTERFACE;
  }
  HRESULT STDMETHODCALLTYPE Map(UINT, const D3D12_RANGE*, void**) override { return E_NOTIMPL; }
  void STDMETHODCALLTYPE Unmap(UINT, const D3D12_RANGE*) override {}
  D3D12_RESOURCE_DESC STDMETHODCALLTYPE GetDesc() override {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = 1920;
    d.Height = 1080;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    return d;
  }
  D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE GetGPUVirtualAddress() override { return 0; }
  HRESULT STDMETHODCALLTYPE WriteToSubresource(UINT, const D3D12_BOX*, const void*, UINT, UINT) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE ReadFromSubresource(void*, UINT, UINT, UINT, const D3D12_BOX*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GetHeapProperties(D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS*) override { return E_NOTIMPL; }

  ULONG refs() const noexcept { return refs_.load(); }

 private:
  ~FakeTex() = default;
  std::atomic<ULONG> refs_{1};
};

u32 g_each = 0;

void add_stage(pl::HostPipeline& p, std::string_view stage, const char* hash) {
  pl::Stage s;
  s.shader = std::make_shared<pl::Shader>(stage, std::string(hash), std::vector<u8>{});
  p.stages.push_back(std::move(s));
}

}  // namespace

TEST(gpu_hudless_switch_values) {
  CHECK(!hl::detail::switched_off(std::nullopt));
  for (const char* off : {"0", "off", "false", "no", " 0 ", "off\n"}) CHECK(hl::detail::switched_off(off));
  for (const char* on : {"", "1", "on", "OFF", "No", "00"}) CHECK(!hl::detail::switched_off(on));
}

TEST(gpu_hudless_composite_is_both_shaders) {
  pl::HostPipeline both;
  add_stage(both, "vertex", "0602c2384acbb3b2");
  add_stage(both, "pixel", "a78d088fa55aa495");
  CHECK(hl::detail::is_composite(both));
  pl::HostPipeline swapped;
  add_stage(swapped, "vertex", "a78d088fa55aa495");
  add_stage(swapped, "pixel", "0602c2384acbb3b2");
  CHECK(hl::detail::is_composite(swapped));
  pl::HostPipeline one;
  add_stage(one, "vertex", "0602c2384acbb3b2");
  add_stage(one, "pixel", "0000000000000000");
  CHECK(!hl::detail::is_composite(one));
  const pl::HostPipeline none;
  CHECK(!hl::detail::is_composite(none));
}

TEST(gpu_hudless_present_with_no_copy) {
  hl::detail::reset();
  hl::HudlessHooks hooks;
  hooks.dlssfg_generated_each = [] { return g_each; };
  hl::set_hudless_hooks(hooks);
  // No frame generation: nothing wanted, nothing missed.
  g_each = 0;
  CHECK(!hl::wanted());
  auto* const shown = reinterpret_cast<ID3D12Resource*>(usize{0x1000});
  CHECK(hl::presented(shown) == nullptr);
  CHECK(hl::detail::counts()[2] == 0);
  // With it, a present with no copy is counted as missing one.
  g_each = 1;
  CHECK(hl::wanted());
  CHECK(hl::presented(shown) == nullptr);
  CHECK(hl::detail::counts()[2] == 1);
  CHECK(hl::detail::counts()[1] == 0);
  // A copy id no list recorded is nothing.
  hl::submitted(0);
  hl::submitted(77);
  CHECK(hl::presented(shown) == nullptr);
  hl::set_hudless_hooks({});
  hl::detail::reset();
}

TEST(gpu_hudless_discarded_drops_pending_and_pool_respects_com_refcount) {
  hl::detail::reset();
  static std::vector<FakeTex*> s_allocated;
  s_allocated.clear();

  hl::HudlessHooks hooks;
  hooks.dlssfg_generated_each = [] { return u32{1}; };
  hooks.host_swap_format = [](u32 f) -> std::optional<u32> { return f; };
  hooks.dlssfg_texture = [](const D3D12_RESOURCE_DESC*, u32) -> ID3D12Resource* {
    auto* t = new FakeTex();
    s_allocated.push_back(t);
    return t;
  };
  hl::set_hudless_hooks(hooks);

  auto* const shown = new FakeTex();
  // Acquire 8 slots while keeping all 8 COM refs alive (simulating in-flight GPU work).
  std::vector<ID3D12Resource*> held;
  for (u64 i = 1; i <= 8; ++i) {
    ID3D12Resource* slot = hl::detail::acquire_texture_for_tests(shown, i);
    REQUIRE(slot != nullptr);
    held.push_back(slot);
  }
  CHECK(s_allocated.size() == 8);
  // 9th simultaneous acquisition must fail with kBusy (counts[6] == 1) rather than overwriting slot 0.
  CHECK(hl::detail::acquire_texture_for_tests(shown, 9) == nullptr);
  CHECK(hl::detail::counts()[6] == 1);

  // Release slot 0's external ref; next acquisition reuses an existing slot without allocating a 9th texture.
  held[0]->Release();
  held[0] = nullptr;
  ID3D12Resource* reused = hl::detail::acquire_texture_for_tests(shown, 10);
  REQUIRE(reused != nullptr);
  CHECK(s_allocated.size() == 8);
  reused->Release();
  for (ID3D12Resource* r : held) {
    if (r != nullptr) r->Release();
  }

  // Discarding a pending copy removes it without promoting to presented().
  ID3D12Resource* copy_discard = hl::detail::acquire_texture_for_tests(shown, 11);
  REQUIRE(copy_discard != nullptr);
  hl::detail::add_pending_for_tests(101, shown, copy_discard);
  copy_discard->Release();
  hl::discarded(101);
  CHECK(hl::presented(shown) == nullptr);

  // Submitting a pending copy promotes it to presented().
  ID3D12Resource* copy_submit = hl::detail::acquire_texture_for_tests(shown, 12);
  REQUIRE(copy_submit != nullptr);
  hl::detail::add_pending_for_tests(102, shown, copy_submit);
  copy_submit->Release();
  hl::submitted(102);
  ID3D12Resource* out = hl::presented(shown);
  CHECK(out == copy_submit);
  if (out != nullptr) out->Release();

  shown->Release();
  hl::set_hudless_hooks({});
  hl::detail::reset();
}
