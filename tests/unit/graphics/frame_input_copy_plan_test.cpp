#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstring>
#include <limits>
#include <span>
#include <vector>

#include <rex/graphics/draw_capture_mailbox.h>
#include <rex/graphics/shared_memory.h>
#include <rex/graphics/util/draw.h>

#include "graphics/d3d12/frame_input_copy_plan.h"
#include "test_memory.h"

namespace {
using namespace rex::graphics;
using diagnostic::DrawCaptureFrameInputCopyView;

class TestSharedMemory final : public SharedMemory {
 public:
  explicit TestSharedMemory(rex::memory::Memory& memory) : SharedMemory(memory) {
    InitializeCommon();
  }

 private:
  bool UploadRanges(const std::vector<std::pair<uint32_t, uint32_t>>&) override { return false; }
};

struct ResolveFixture {
  rex::memory::Memory& memory = rex::testing::GetTestMemory();
  TestSharedMemory shared{memory};
  RegisterFile registers;
  d3d12::FrameInputCopyGeometry geometry;
  rex::memory::BaseHeap* heap = nullptr;
  uint32_t guest_address = 0;
  uint32_t address = 0;

  ResolveFixture() {
    heap = const_cast<rex::memory::BaseHeap*>(memory.LookupHeap(0xA0000000));
    REQUIRE(heap);
    const uint32_t page = uint32_t(rex::memory::page_size());
    REQUIRE(heap->Alloc(
        page, page, rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit,
        rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite, false, &guest_address));
    address = guest_address & 0x1FFFFFFF;
    const std::array<float, 6> vertices{0, 0, 64, 0, 0, 32};
    std::memcpy(memory.TranslatePhysical(address), vertices.data(), sizeof(vertices));
    xenos::xe_gpu_vertex_fetch_t fetch{};
    fetch.type = xenos::FetchConstantType::kVertex;
    fetch.address = address / 4;
    fetch.size = 6;
    std::memcpy(&registers.values[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0], &fetch, sizeof(fetch));
    registers[XE_GPU_REG_RB_SURFACE_INFO] = 64;
    registers[XE_GPU_REG_PA_SC_WINDOW_SCISSOR_BR] = 64 | (32 << 16);
    registers[XE_GPU_REG_PA_SC_SCREEN_SCISSOR_BR] = 8192 | (8192 << 16);
    registers[XE_GPU_REG_RB_COPY_DEST_INFO] = uint32_t(xenos::ColorFormat::k_8_8_8_8) << 7;
    registers[XE_GPU_REG_RB_COPY_DEST_PITCH] = 64 | (32 << 16);
    registers[XE_GPU_REG_RB_COPY_DEST_BASE] = 0x100000;
  }
  ~ResolveFixture() { CHECK(heap->Release(guest_address, nullptr)); }
  static bool Read(void* context, uint32_t address, std::span<uint8_t> output) noexcept {
    auto& fixture = *static_cast<ResolveFixture*>(context);
    address &= 0x1FFFFFFF;
    auto* physical = fixture.memory.GetPhysicalHeap();
    if (address > SharedMemory::kBufferSize || output.empty() ||
        output.size() > SharedMemory::kBufferSize - address ||
        fixture.shared.IsRangeWrittenByGpu(address, uint32_t(output.size())) || !physical ||
        physical->QueryRangeAccess(address, address + uint32_t(output.size()) - 1) ==
            rex::memory::PageAccess::kNoAccess) {
      return false;
    }
    std::memcpy(output.data(), fixture.memory.TranslatePhysical(address), output.size());
    return true;
  }
  DrawCaptureFrameInputCopyView Plan() {
    DrawCaptureFrameInputCopyView copy;
    copy.source_geometry.memory = {this, &Read};
    d3d12::PrepareFrameInputCopyPlan(copy, registers, memory, 1, 1, false, geometry);
    return copy;
  }
};

}  // namespace

TEST_CASE("copy plan keeps the resolve rectangle for clear-only formats",
          "[graphics][frame_input]") {
  ResolveFixture fixture;
  fixture.registers[XE_GPU_REG_RB_COPY_CONTROL] = 1 << 8;
  fixture.registers[XE_GPU_REG_RB_COPY_DEST_INFO] = uint32_t(xenos::TextureFormat::k_1_REVERSE)
                                                    << 7;
  draw_util::ResolveInfo original;
  REQUIRE(
      draw_util::GetResolveInfo(fixture.registers, fixture.memory, 1, 1, false, false, original));
  REQUIRE(original.copy_dest_extent_length == 0);
  DrawCaptureFrameInputCopyView issued;
  issued.original_succeeded = true;
  issued.source_geometry.memory = {&fixture, &ResolveFixture::Read};
  d3d12::PrepareFrameInputCopyPlan(issued, fixture.registers, fixture.memory, 1, 1, false,
                                   fixture.geometry);
  CHECK_FALSE(issued.cpu_data_complete);
  CHECK(issued.source_rect_present);
  CHECK(issued.source_x == original.coordinate_info.edram_offset_x_div_8 * 8);
  CHECK(issued.source_y == original.coordinate_info.edram_offset_y_div_8 * 8);
  CHECK(issued.source_width == original.coordinate_info.width_div_8 * 8);
  CHECK(issued.source_height == original.height_div_8 * 8);
  CHECK(issued.planned_length == 0);
  CHECK(issued.original_succeeded);
  CHECK(issued.written_address == 0);
  CHECK(issued.written_length == 0);
}

TEST_CASE("copy plan keeps the resolve rectangle for degenerate geometry",
          "[graphics][frame_input]") {
  ResolveFixture fixture;
  SECTION("nonaligned degenerate vertices expand to a legacy rectangle") {
    const std::array<float, 6> vertices{1, 0, 1, 0, 1, 32};
    std::memcpy(fixture.memory.TranslatePhysical(fixture.address), vertices.data(),
                sizeof(vertices));
  }
  SECTION("nonaligned empty scissor expands to a legacy rectangle") {
    fixture.registers[XE_GPU_REG_PA_SC_WINDOW_SCISSOR_TL] = 1;
    fixture.registers[XE_GPU_REG_PA_SC_WINDOW_SCISSOR_BR] = 1 | (32 << 16);
  }
  SECTION("legacy fixed-point conversion tolerates a nonfinite coordinate") {
    *fixture.memory.TranslatePhysical<float*>(fixture.address) =
        std::numeric_limits<float>::quiet_NaN();
  }
  SECTION("legacy source selection treats selector five as depth") {
    fixture.registers[XE_GPU_REG_RB_COPY_CONTROL] = 5;
  }
  CHECK_FALSE(fixture.Plan().cpu_data_complete);
  draw_util::ResolveInfo original;
  REQUIRE(
      draw_util::GetResolveInfo(fixture.registers, fixture.memory, 1, 1, false, false, original));
  DrawCaptureFrameInputCopyView issued;
  issued.source_geometry.memory = {&fixture, &ResolveFixture::Read};
  d3d12::PrepareFrameInputCopyPlan(issued, fixture.registers, fixture.memory, 1, 1, false,
                                   fixture.geometry);
  CHECK_FALSE(issued.cpu_data_complete);
  CHECK(issued.source_rect_present);
  CHECK(issued.source_x == original.coordinate_info.edram_offset_x_div_8 * 8);
  CHECK(issued.source_y == original.coordinate_info.edram_offset_y_div_8 * 8);
  CHECK(issued.source_width == original.coordinate_info.width_div_8 * 8);
  CHECK(issued.source_height == original.height_div_8 * 8);
}
