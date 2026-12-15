// The host-free part of texevents.rs: shapes, runs, and the comparisons a
// slot's hold is decided by.
#include <bit>
#include <cstring>
#include <utility>
#include <vector>

#include "check.h"
#include "larp/gpu/device.h"
#include "larp/gpu/formats.h"
#include "larp/gpu/texevents.h"

using namespace larp;
namespace tx = larp::gpu::texevents;
namespace rs = larp::gpu::resource;
namespace ds = larp::gpu::descriptor;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

rs::Words tex2d(u64 width, u32 height, u32 format, u16 mips, u16 slices = 1) {
  rs::ResourceDesc d{};
  d.dimension = gpu::formats::kTexture2d;
  d.width = width;
  d.height = height;
  d.depth_or_array_size = slices;
  d.mip_levels = mips;
  d.format = format;
  d.sample_count = 1;
  rs::Words w;
  std::memcpy(w.data(), &d, sizeof d);
  return w;
}

u32 bits(f32 v) {
  u32 b = 0;
  std::memcpy(&b, &v, 4);
  return b;
}

using Runs = std::vector<std::pair<u64, u64>>;

}  // namespace

TEST(gpu_texevents_shape_of_a_whole_texture_and_of_its_levels) {
  const rs::Words key = tex2d(1024, 1024, 28, 11);
  const auto whole = tx::shape(key, 0, false);
  REQUIRE(whole != nullptr);
  CK(whole->base == 0 && whole->held == 0 && whole->levels == 11);
  CK(whole->size == whole->layout.size && whole->runs == Runs{{0, whole->layout.size}});
  CK(whole->len == whole->size && whole->desc == key);
  // The same key again is the same shape.
  CK(tx::shape(key, 0, false) == whole);

  const auto from2 = tx::shape(key, 2, false);
  REQUIRE(from2 != nullptr);
  CK(from2->held == 2 && from2->base == 2 && from2->levels == 9);
  CK(from2->size == whole->layout.bytes_from(2) && from2->size < whole->size);
  CK(from2->desc == rs::placed_desc_from(key, 2, 11));
  CK(from2->len == rs::placed_bytes_from(key, 2).value_or(0));
  // A first level past the last shows the whole texture.
  const auto past = tx::shape(key, 11, false);
  REQUIRE(past != nullptr);
  CK(past->held == 0 && past->size == whole->size);
  // A mip handle's shape is kept apart from the placed one.
  CK(tx::handle_shape(key, 2) != from2 && tx::handle_shape(key, 2)->held == 2);
}

TEST(gpu_texevents_volume_handle_keeps_the_depth_of_each_resident_mip) {
  rs::Words volume = tex2d(64, 32, 28, 7, 16);
  volume[0] = gpu::formats::kTexture3d;
  for (const u32 first : {0u, 2u, 5u, 6u}) {
    const auto shape = tx::handle_shape(volume, first);
    REQUIRE(shape != nullptr);
    REQUIRE(shape->base == first && shape->levels == 7 - first);
    const auto host = rs::placed_host_desc(shape->desc);
    REQUIRE(host.has_value());
    CK(host->depth_or_array_size == shape->layout.subresource_depth(first));
    CK(host->mip_levels == shape->levels);
    if (first == 2) CK(host->width == 16 && host->height == 8 && host->depth_or_array_size == 4);

    // A mip copied between two resident ranges must keep the same depth.
    const auto resident = rs::placed_layout(shape->desc);
    REQUIRE(resident.has_value());
    for (u32 level = 0; level < shape->levels; ++level)
      CK(resident->subresource_depth(level) == shape->layout.subresource_depth(first + level));
  }
}

TEST(gpu_texevents_array_handle_keeps_all_layers_at_a_later_mip) {
  const auto shape = tx::handle_shape(tex2d(64, 32, 28, 7, 16), 2);
  REQUIRE(shape != nullptr);
  const auto host = rs::placed_host_desc(shape->desc);
  REQUIRE(host.has_value());
  CK(host->width == 16 && host->height == 8 && host->depth_or_array_size == 16 && host->mip_levels == 5);
}

TEST(gpu_texevents_shape_of_a_buffer_is_none) {
  rs::Words key{};
  key[0] = 1;
  key[4] = 64;
  CK(tx::shape(key, 0, false) == nullptr);
  CK(!tx::detail::make_shape(key, 0, false).has_value());
}

TEST(gpu_texevents_shape_meets_a_range) {
  const auto s = tx::shape(tex2d(256, 256, 28, 1), 0, false);
  REQUIRE(s != nullptr);
  CK(s->meets(0x1000, 0x1000, 0x1001) && s->meets(0x1000, 0, 0x1001));
  CK(!s->meets(0x1000, 0, 0x1000) && !s->meets(0x1000, 0x1000 + s->len, ~u64{0}));
  CK(s->meets(0x1000, 0x1000 + s->len - 1, ~u64{0}));
}

TEST(gpu_texevents_takes_placed_texture_views_only) {
  ds::Placed p;
  p.resource = tex2d(64, 64, 28, 1);
  p.desc[10] = 0x4000'0000;  // no texture object lies there
  CK(tx::takes(ds::View{p}));
  p.unordered = true;
  CK(!tx::takes(ds::View{p}));
  p.unordered = false;
  p.resource[0] = 1;
  CK(!tx::takes(ds::View{p}));
  CK(!tx::takes(ds::View{}));
  CK(tx::detail::address(p.desc) == 0x4000'0000);
  p.desc[11] = 7;
  CK(tx::detail::address(p.desc) == 0x7'4000'0000);
}

TEST(gpu_texevents_runs_join_and_hash) {
  CK(tx::detail::union_runs({{8, 4}, {0, 4}, {4, 2}, {10, 10}, {40, 1}}) == Runs{{0, 6}, {8, 12}, {40, 1}});
  CK(tx::detail::union_runs({}).empty());
  std::vector<u8> bytes(64);
  for (usize i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<u8>(i * 7);
  const Runs one = {{0, 32}}, two = {{0, 16}, {16, 16}}, apart = {{0, 16}, {32, 16}};
  CK(tx::detail::hash_runs(bytes, one) == tx::detail::hash_runs(bytes, two));
  CK(tx::detail::hash_runs(bytes, one) != tx::detail::hash_runs(bytes, apart));
}

TEST(gpu_texevents_pages_and_size_classes) {
  CK(tx::detail::whole_pages(0x1000, 0x3000) == 0x2000);
  CK(tx::detail::whole_pages(0x1001, 0x2fff) == 0 && tx::detail::whole_pages(0x1001, 0x3000) == 0x1000);
  CK(tx::detail::size_class(0) == 0 && tx::detail::size_class(16 << 10) == 0 && tx::detail::size_class((16 << 10) + 1) == 1);
  CK(tx::detail::size_class(4 << 20) == 6 && tx::detail::size_class((4 << 20) + 1) == 7);
}

TEST(gpu_texevents_view_levels_move_to_the_host_texture) {
  // A 2D view of levels 3.. of a texture whose host texture starts at level 2.
  std::array<u32, 10> w{};
  w[1] = 4;
  w[4] = 3;
  w[5] = ~u32{0};
  w[7] = bits(3.5f);
  CK(tx::detail::from_level(w, 2, 2, 9));
  CK(w[4] == 1 && w[5] == ~u32{0} && w[7] == bits(1.5f));
  // Levels before the first one filled are not shown; the count is clamped.
  w = {};
  w[1] = 4;
  w[4] = 0;
  w[5] = 20;
  w[7] = bits(1.0f);
  CK(tx::detail::from_level(w, 2, 4, 9));
  CK(w[4] == 2 && w[5] == 7 && w[7] == bits(0.0f));
  // A buffer view is not a texture's.
  w = {};
  w[1] = 1;
  CK(!tx::detail::from_level(w, 0, 0, 1));
}

TEST(gpu_texevents_same_texture_and_same_but_place) {
  const rs::Words big = tex2d(1024, 512, 71, 11), small = tex2d(256, 128, 71, 9);
  std::array<u32, 10> old{};
  old[0] = 71;
  old[1] = 4;
  std::array<u32, 16> fresh{};
  fresh[0] = 71;
  fresh[1] = 4;
  // Shifted descriptions: the same texture at other levels, both ways.
  CK(tx::detail::same_texture(big, old, small, fresh) && tx::detail::same_texture(small, old, big, fresh));
  CK(!tx::detail::same_but_place(big, old, small, fresh));
  // One description: the same texture only at another first level.
  CK(!tx::detail::same_texture(big, old, big, fresh) && tx::detail::same_but_place(big, old, big, fresh));
  fresh[4] = 2;
  CK(tx::detail::same_texture(big, old, big, fresh) && !tx::detail::same_but_place(big, old, big, fresh));
  // Another format, or a size that is no shift of the other.
  CK(!tx::detail::same_texture(big, old, tex2d(256, 128, 77, 9), fresh));
  CK(!tx::detail::same_texture(big, old, tex2d(256, 256, 71, 9), fresh));
  // 1D views are not compared.
  old[1] = fresh[1] = 2;
  CK(!tx::detail::same_texture(big, old, small, fresh) && !tx::detail::same_but_place(big, old, big, fresh));
}

TEST(gpu_texevents_object_unmapped_nested_write_flushes_and_read_lock_skips) {
  using ob = larp::gpu::object::This;
  using CreateCommitted = larp::gpu::object::Hresult (*)(ob, const rs::HeapProperties*, u32, const rs::ResourceDesc*,
                                                         u32, const void*, const larp::gpu::object::Iid*, ob*);
  using Release = u32 (*)(ob);
  constexpr rs::HeapProperties kDefault = {1, 0, 0, 1, 1};
  const auto make_tex = [&](u32 flags, u16 mips = 1, u16 slices = 1, u64 width = 64, u32 height = 64) -> ob {
    const ob dev = gpu::device::device();
    rs::ResourceDesc d{};
    d.dimension = gpu::formats::kTexture2d;
    d.width = width;
    d.height = height;
    d.depth_or_array_size = slices;
    d.mip_levels = mips;
    d.format = 28;
    d.sample_count = 1;
    d.flags = flags;
    ob out = nullptr;
    const auto create = std::bit_cast<CreateCommitted>(dev->table()[27]);
    const auto hr = create(dev, &kDefault, 0, &d, 0, nullptr, &rs::kResourceIids[0], &out);
    CK(hr == larp::gpu::object::kOk);
    return out;
  };
  const auto drop = [](ob o) { return std::bit_cast<Release>(o->table()[2])(o); };

  tx::detail::reset_objects();
  const ob tex = make_tex(0);
  const ob mip_tex = make_tex(0, 3);
  const ob rt_tex = make_tex(1);
  const ob rt_tex2 = make_tex(1);
  REQUIRE(tex != nullptr && mip_tex != nullptr && rt_tex != nullptr && rt_tex2 != nullptr);

  // 1. Read-only unmap (kReadLock = 1) never uploads.
  tx::object_mapped(tex);
  tx::unlocking(u8{1});
  tx::object_unmapped(tex);
  tx::unlocking(std::nullopt);
  CK(!tx::object_told(tex));
  CK(tx::detail::object_sizes().filled == 0 && tx::detail::object_sizes().open == 0);

  // 2. Nested map + explicit write unmap within the same frame flushes immediately.
  tx::object_mapped(tex);
  tx::object_mapped(tex);
  tx::unlocking(u8{2});
  tx::object_unmapped(tex);
  tx::unlocking(std::nullopt);
  CK(tx::object_told(tex));
  CK(tx::detail::object_sizes().filled == 1 && tx::detail::object_sizes().open == 1);

  // Closing the outer map with a read lock removes the open entry without re-uploading.
  tx::unlocking(u8{1});
  tx::object_unmapped(tex);
  tx::unlocking(std::nullopt);
  CK(tx::detail::object_sizes().open == 0);

  // 3. Nested map + unstated unmap (mode == 0): 1-mip 2D dynamic atlas flushes immediately,
  //    while multi-mip textures keep the 2-frame debounce until outer unmap.
  tx::detail::reset_objects();
  tx::object_mapped(tex);
  tx::object_mapped(tex);
  tx::unlocking(std::nullopt);
  tx::object_unmapped(tex);
  CK(tx::object_told(tex) && tx::detail::object_sizes().open == 1);
  tx::unlocking(u8{1});
  tx::object_unmapped(tex);
  tx::unlocking(std::nullopt);
  CK(tx::detail::object_sizes().open == 0);

  tx::detail::reset_objects();
  tx::object_mapped(mip_tex);
  tx::object_mapped(mip_tex);
  tx::unlocking(std::nullopt);
  tx::object_unmapped(mip_tex);
  CK(!tx::object_told(mip_tex) && tx::detail::object_sizes().open == 1);
  tx::object_unmapped(mip_tex);
  CK(tx::object_told(mip_tex) && tx::detail::object_sizes().open == 0);

  // 4. Host-side RT texture: nested map + explicit write unmap flushes via lock_written;
  //    unstated unmap does not overwrite GPU-rendered targets.
  tx::detail::reset_objects();
  tx::object_mapped(rt_tex);
  tx::object_mapped(rt_tex);
  tx::unlocking(u8{2});
  tx::object_unmapped(rt_tex);
  tx::unlocking(std::nullopt);
  CK(tx::object_told(rt_tex));
  tx::unlocking(u8{1});
  tx::object_unmapped(rt_tex);
  tx::unlocking(std::nullopt);

  tx::object_mapped(rt_tex2);
  tx::unlocking(std::nullopt);
  tx::object_unmapped(rt_tex2);
  CK(!tx::object_told(rt_tex2));

  CK(drop(rt_tex2) == 0 && drop(rt_tex) == 0 && drop(mip_tex) == 0 && drop(tex) == 0);
  tx::detail::reset_objects();
}

TEST(gpu_texevents_take_objects_flushes_pending_and_wide_2d_array_immediate) {
  using ob = larp::gpu::object::This;
  using CreateCommitted = larp::gpu::object::Hresult (*)(ob, const rs::HeapProperties*, u32, const rs::ResourceDesc*,
                                                         u32, const void*, const larp::gpu::object::Iid*, ob*);
  using Release = u32 (*)(ob);
  constexpr rs::HeapProperties kDefault = {1, 0, 0, 1, 1};
  const auto make_tex = [&](u16 mips, u16 slices, u64 width, u32 height) -> ob {
    const ob dev = gpu::device::device();
    rs::ResourceDesc d{};
    d.dimension = gpu::formats::kTexture2d;
    d.width = width;
    d.height = height;
    d.depth_or_array_size = slices;
    d.mip_levels = mips;
    d.format = 28;
    d.sample_count = 1;
    d.flags = 0;
    ob out = nullptr;
    const auto create = std::bit_cast<CreateCommitted>(dev->table()[27]);
    const auto hr = create(dev, &kDefault, 0, &d, 0, nullptr, &rs::kResourceIids[0], &out);
    CK(hr == larp::gpu::object::kOk);
    return out;
  };
  const auto drop = [](ob o) { return std::bit_cast<Release>(o->table()[2])(o); };

  tx::detail::reset_objects();
  const ob mip_tex = make_tex(3, 1, 64, 64);
  const ob array_tex = make_tex(1, 4, 4096, 64);
  REQUIRE(mip_tex != nullptr && array_tex != nullptr);

  // 1. Nested unstated unmap on mipped texture stays debounced after unmap, then flushes on take_objects().
  tx::object_mapped(mip_tex);
  tx::object_mapped(mip_tex);
  tx::unlocking(std::nullopt);
  tx::object_unmapped(mip_tex);
  CK(!tx::object_told(mip_tex) && tx::detail::object_sizes().open == 1);
  (void)tx::take_objects();
  CK(tx::object_told(mip_tex) && tx::detail::object_sizes().open == 1);
  tx::unlocking(u8{1});
  tx::object_unmapped(mip_tex);
  tx::unlocking(std::nullopt);
  CK(tx::detail::object_sizes().open == 0);

  // 2. 1-mip 2D array up to 4096x4096 / 8 slices flushes immediately on nested unmap.
  tx::detail::reset_objects();
  tx::object_mapped(array_tex);
  tx::object_mapped(array_tex);
  tx::unlocking(std::nullopt);
  tx::object_unmapped(array_tex);
  CK(tx::object_told(array_tex) && tx::detail::object_sizes().open == 1);
  tx::unlocking(u8{1});
  tx::object_unmapped(array_tex);
  tx::unlocking(std::nullopt);
  CK(tx::detail::object_sizes().open == 0);

  CK(drop(array_tex) == 0 && drop(mip_tex) == 0);
  tx::detail::reset_objects();
}
