// Persistent local storage (port of larp-hle modules/storage.rs); see the
// header.
#include "larp/hle/modules/storage.h"

#include "larp/hle/modules/xasync.h"

namespace larp::hle::storage {

namespace {

using xasync::AsyncBlock;
using xgameruntime::Object;

Hresult path_size(const Object*, usize* out) {
  const std::optional<std::string> path = detail::folder();
  if (!path) return xgameruntime::kNotSupported;
  return xgameruntime::put(out, path->size() + 1);
}

// A buffer too small for the path fails with `E_FAIL`, the documented Xbox
// result (a PC gets `ERROR_INSUFFICIENT_BUFFER`).
Hresult path_text(const Object*, usize size, u8* buffer, usize* used) {
  const std::optional<std::string> path = detail::folder();
  if (!path) return xgameruntime::kNotSupported;
  if (size <= path->size()) return kFail;
  return xgameruntime::put_string(*path, size, buffer, used);
}

Hresult space_info(const Object*, SpaceInfo* out) { return xgameruntime::put(out, detail::space()); }

// Tells our prompts apart from other calls on the same block.
const char kPrompt[] = "larp.storage.prompt";

// There is nobody to ask: granted when the quota has room, else declined.
Hresult prompt_for_space(const Object*, u64 bytes, AsyncBlock* block) {
  const Hresult hr = bytes <= detail::space().total_free ? xgameruntime::kOk : xasync::kAbort;
  return xasync::finished(block, kPrompt, hr);
}

Hresult prompt_result(const Object*, AsyncBlock* block) {
  return xasync::XAsyncGetResult(block, kPrompt, 0, nullptr, nullptr);
}

const xgameruntime::Methods<8> kVtable{{
    LARP_HLE_MISSING(0),
    LARP_HLE_SLOT(xgameruntime::add_ref),
    LARP_HLE_SLOT(xgameruntime::add_ref),
    LARP_HLE_SLOT(path_size),         // 0x18
    LARP_HLE_SLOT(path_text),         // 0x20
    LARP_HLE_SLOT(space_info),        // 0x28
    LARP_HLE_SLOT(prompt_for_space),  // 0x30
    LARP_HLE_SLOT(prompt_result),     // 0x38
}};

}  // namespace

const xgameruntime::Object object{kVtable.slots, "persistent local storage"};

std::span<const xgameruntime::Interface> interfaces() noexcept {
  static const xgameruntime::Interface kInterfaces[] = {
      {kProvider, kIid, &object},
      {kProvider, kIid2026, &object},
  };
  return kInterfaces;
}

}  // namespace larp::hle::storage
