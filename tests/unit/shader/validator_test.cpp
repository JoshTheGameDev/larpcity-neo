// Validator::load releases the DLL when the module has no DxcCreateInstance
// or creating the validator fails (tests/unit/shader/fake_dxc.cpp).
#include <filesystem>
#include <string>
#include <string_view>

#include "check.h"
#include "larp/shader/emit/validator.h"

#ifdef _WIN32
#include <windows.h>

namespace em = larp::shader::emit;

namespace {
std::wstring wide_path(const char* path) {
  return std::filesystem::path(path).make_preferred().wstring();
}
}  // namespace

TEST(validator_load_missing_factory_releases_module) {
  const std::wstring path = wide_path(LARP_FAKE_DLL_PATH);
  REQUIRE(GetModuleHandleW(path.c_str()) == nullptr);
  const auto validator = em::Validator::load(std::wstring_view(path));
  REQUIRE(!validator);
  CHECK(validator.error().find("lacks DxcCreateInstance") != std::string::npos);
  CHECK(GetModuleHandleW(path.c_str()) == nullptr);
}

TEST(validator_load_failed_create_releases_module) {
  const std::wstring path = wide_path(LARP_FAKE_DXC_PATH);
  REQUIRE(GetModuleHandleW(path.c_str()) == nullptr);
  const auto validator = em::Validator::load(std::wstring_view(path));
  REQUIRE(!validator);
  CHECK(validator.error().find("DxcCreateInstance(validator) failed") != std::string::npos);
  CHECK(GetModuleHandleW(path.c_str()) == nullptr);
}
#endif
