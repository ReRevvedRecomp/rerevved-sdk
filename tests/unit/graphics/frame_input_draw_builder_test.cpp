#include <catch2/catch_test_macros.hpp>

#include <array>
#include <bit>

#include <rex/graphics/pipeline/shader/shader.h>

#include "graphics/d3d12/frame_input_draw_builder.h"

namespace {
using namespace rex::graphics;
using namespace rex::graphics::d3d12;
}  // namespace

TEST_CASE("frame input draw view copies the analyzed shader identity", "[graphics][frame_input]") {
  const std::array<uint32_t, 3> vertex_words = {0x11111111, 0x22222222, 0x33333333};
  const std::array<uint32_t, 5> pixel_words = {1, 2, 3, 4, 5};
  Shader vertex(xenos::ShaderType::kVertex, 0xAAAA0001, vertex_words.data(), vertex_words.size(),
                std::endian::native);
  Shader pixel(xenos::ShaderType::kPixel, 0xBBBB0002, pixel_words.data(), pixel_words.size(),
               std::endian::native);

  diagnostic::DrawCaptureFrameInputDrawView draw;
  FrameInputDrawBuilder::PopulateShaderViews(&vertex, &pixel, draw);
  REQUIRE(draw.vertex_shader.present);
  REQUIRE(draw.pixel_shader.present);
  CHECK(draw.vertex_shader.hash == 0xAAAA0001);
  CHECK(draw.pixel_shader.hash == 0xBBBB0002);
  CHECK(draw.vertex_shader.hash == vertex.ucode_data_hash());
  CHECK(draw.pixel_shader.hash == pixel.ucode_data_hash());
  CHECK(draw.vertex_shader.words.size() == vertex_words.size());
  CHECK(draw.pixel_shader.words.size() == pixel_words.size());
  CHECK(draw.vertex_shader.words.size() == vertex.ucode_dword_count());
  CHECK(draw.pixel_shader.words.size() == pixel.ucode_dword_count());
  CHECK(draw.vertex_shader.words.data() == vertex.ucode_dwords());
  CHECK(draw.pixel_shader.words.data() == pixel.ucode_dwords());
  CHECK(draw.vertex_shader.words[2] == 0x33333333);
  CHECK(draw.pixel_shader.words[4] == 5);

  FrameInputDrawBuilder::PopulateShaderViews(nullptr, &pixel, draw);
  CHECK_FALSE(draw.vertex_shader.present);
  CHECK(draw.vertex_shader.words.empty());
  CHECK(draw.pixel_shader.present);
}
