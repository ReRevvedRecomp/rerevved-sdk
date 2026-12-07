#include "frame_input_draw_builder.h"

#include <span>

namespace rex::graphics::d3d12 {

void FrameInputDrawBuilder::PopulateShaderViews(const Shader* vertex_shader,
                                                const Shader* pixel_shader,
                                                diagnostic::DrawCaptureFrameInputDrawView& draw) {
  auto populate = [](const Shader* shader, diagnostic::DrawCaptureFrameInputShaderView& view) {
    view = {};
    if (!shader) {
      return;
    }
    view.present = true;
    view.hash = shader->ucode_data_hash();
    view.words = std::span<const uint32_t>(shader->ucode_dwords(), shader->ucode_dword_count());
  };
  populate(vertex_shader, draw.vertex_shader);
  populate(pixel_shader, draw.pixel_shader);
}

}  // namespace rex::graphics::d3d12
