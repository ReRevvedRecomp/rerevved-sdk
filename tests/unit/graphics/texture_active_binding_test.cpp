#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstring>
#include <vector>

#include <rex/graphics/pipeline/texture/cache.h>
#include "test_memory.h"

namespace {
using namespace rex::graphics;

class TestSharedMemory final : public SharedMemory {
 public:
  explicit TestSharedMemory(rex::memory::Memory& memory) : SharedMemory(memory) {
    InitializeCommon();
  }

 private:
  bool UploadRanges(const std::vector<std::pair<uint32_t, uint32_t>>&) override { return false; }
};

class TestTextureCache final : public TextureCache {
 public:
  TestTextureCache(const RegisterFile& registers, SharedMemory& memory)
      : TextureCache(registers, memory, 1, 1) {}
  uint32_t host_swizzle = xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA;

 private:
  uint32_t GetHostFormatSwizzle(TextureKey) const override { return host_swizzle; }
  uint32_t GetMaxHostTextureWidthHeight(xenos::DataDimension) const override { return 8192; }
  uint32_t GetMaxHostTextureDepthOrArraySize(xenos::DataDimension) const override { return 2048; }
  std::unique_ptr<Texture> CreateTexture(TextureKey) override { return nullptr; }
  bool LoadTextureDataFromResidentMemoryImpl(Texture&, bool, bool) override { return false; }
};

xenos::xe_gpu_texture_fetch_t MakeFetch(bool tiled) {
  xenos::xe_gpu_texture_fetch_t fetch{};
  fetch.type = xenos::FetchConstantType::kTexture;
  fetch.dimension = xenos::DataDimension::k2DOrStacked;
  fetch.size_2d.width = 63;
  fetch.size_2d.height = 31;
  fetch.pitch = 2;
  fetch.base_address = 16;
  fetch.format = xenos::TextureFormat::k_8_8_8_8;
  fetch.tiled = tiled;
  fetch.swizzle = xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA;
  return fetch;
}

void BindFetch(RegisterFile& registers, TestTextureCache& cache,
               const xenos::xe_gpu_texture_fetch_t& fetch) {
  std::memcpy(&registers.values[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0], &fetch, sizeof(fetch));
  cache.TextureFetchConstantWritten(0);
  cache.RequestTextures(1);
}
}  // namespace

TEST_CASE("active texture signs and host swizzle follow tiled and linear fetches",
          "[graphics][texture]") {
  auto& memory = rex::testing::GetTestMemory();
  TestSharedMemory shared(memory);
  RegisterFile registers;
  TestTextureCache cache(registers, shared);
  for (const bool tiled : {false, true}) {
    for (const uint32_t host_swizzle : {uint32_t(xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA),
                                        uint32_t(XE_GPU_MAKE_TEXTURE_SWIZZLE(B, G, 0, 1))}) {
      cache.host_swizzle = host_swizzle;
      for (const auto sign : {xenos::TextureSign::kUnsigned, xenos::TextureSign::kSigned,
                              xenos::TextureSign::kUnsignedBiased}) {
        auto fetch = MakeFetch(tiled);
        fetch.sign_x = fetch.sign_y = fetch.sign_z = fetch.sign_w = sign;
        BindFetch(registers, cache, fetch);
        // Identity guest swizzle: each sign fills its own two bits (sign * 0x55)
        // and the host swizzle is the host format swizzle unchanged.
        CHECK(cache.GetActiveTextureSwizzledSigns(0) == uint8_t(uint32_t(sign) * 0x55));
        CHECK(cache.GetActiveTextureHostSwizzle(0) == host_swizzle);
        cache.ClearCache();
      }
    }
  }
}

TEST_CASE("active texture signs and host swizzle follow the guest swizzle with mixed signs",
          "[graphics][texture]") {
  auto& memory = rex::testing::GetTestMemory();
  TestSharedMemory shared(memory);
  RegisterFile registers;
  TestTextureCache cache(registers, shared);
  for (const bool tiled : {false, true}) {
    auto fetch = MakeFetch(tiled);
    fetch.sign_x = xenos::TextureSign::kSigned;
    fetch.sign_y = xenos::TextureSign::kUnsigned;
    fetch.sign_z = xenos::TextureSign::kUnsignedBiased;
    fetch.sign_w = xenos::TextureSign::kSigned;
    // Result: Z, X, W, constant 1. The constant is unsigned because the sampled
    // signs mix signed and not signed.
    fetch.swizzle = XE_GPU_MAKE_TEXTURE_SWIZZLE(B, R, A, 1);

    // Bits 0-1 Z biased (2), 2-3 X signed (1), 4-5 W signed (1), 6-7 constant (0).
    constexpr uint8_t kExpectedSigns = 2 | (1 << 2) | (1 << 4);
    {
      cache.host_swizzle = xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA;
      BindFetch(registers, cache, fetch);
      CHECK(cache.GetActiveTextureSwizzledSigns(0) == kExpectedSigns);
      // Host components 2, 0, 3 and constant 5 (one), three bits each.
      CHECK(cache.GetActiveTextureHostSwizzle(0) == uint32_t(2 | (0 << 3) | (3 << 6) | (5 << 9)));
      cache.ClearCache();
    }
    {
      // A BGRA host format reads guest B from host component R and guest R
      // from host component B.
      cache.host_swizzle = XE_GPU_MAKE_TEXTURE_SWIZZLE(B, G, R, A);
      BindFetch(registers, cache, fetch);
      CHECK(cache.GetActiveTextureSwizzledSigns(0) == kExpectedSigns);
      CHECK(cache.GetActiveTextureHostSwizzle(0) == uint32_t(0 | (2 << 3) | (3 << 6) | (5 << 9)));
      cache.ClearCache();
    }
  }
}
