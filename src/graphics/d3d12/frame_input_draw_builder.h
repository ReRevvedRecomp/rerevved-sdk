#pragma once

#include <rex/graphics/draw_capture_mailbox.h>
#include <rex/graphics/pipeline/shader/shader.h>

namespace rex::graphics::d3d12 {

class FrameInputDrawBuilder final {
 public:
  // Copies the analyzed guest shader identity into the borrowed draw view.
  // The span points into the caller-owned Shader and is valid only for the
  // synchronous observer callback.
  static void PopulateShaderViews(const Shader* vertex_shader, const Shader* pixel_shader,
                                  diagnostic::DrawCaptureFrameInputDrawView& draw);
};

}  // namespace rex::graphics::d3d12
