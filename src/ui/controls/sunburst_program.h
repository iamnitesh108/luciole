#pragma once

#include "render/backend/render_extension.h"
#include "render/core/color.h"
#include "render/core/mat3.h"
#include "render/core/shader_program.h"

#include <span>

namespace luciole {
  struct SunburstSectorDraw {
    float startAngle = 0.0F;
    float sweepAngle = 0.0F;
    float innerRadius = 0.0F;
    float outerRadius = 0.0F;
    Color fill;
    Color border;
    float borderWidth = 1.0F;
  };

  // GLES2-compatible RenderExtension drawing antialiased annular sectors for the Disk Usage sunburst chart.
  class SunburstProgram final : public RenderExtension {
  public:
    void ensureInitialized();
    void destroy() override;
    void abandon() noexcept override;

    void draw(
        float surfaceWidth, float surfaceHeight, float width, float height, float centerX, float centerY,
        float pixelScale, float opacity, std::span<const SunburstSectorDraw> sectors,
        const Mat3& transform = Mat3::identity()
    ) const;

  private:
    ShaderProgram m_program;
    GLint m_positionLocation = -1;
    GLint m_surfaceSizeLocation = -1;
    GLint m_quadSizeLocation = -1;
    GLint m_centerLocation = -1;
    GLint m_radiiLocation = -1;
    GLint m_anglesLocation = -1;
    GLint m_fillLocation = -1;
    GLint m_borderLocation = -1;
    GLint m_borderWidthLocation = -1;
    GLint m_aaLocation = -1;
    GLint m_transformLocation = -1;
  };
} // namespace luciole
