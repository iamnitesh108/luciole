#include "ui/controls/sunburst_program.h"

#include <algorithm>
#include <array>
#include <stdexcept>

namespace {
  constexpr char kVertexShaderSource[] = R"(
precision highp float;

attribute vec2 a_position;
uniform vec2 u_surface_size;
uniform vec2 u_quad_size;
uniform mat3 u_transform;
varying vec2 v_local;

vec2 to_ndc(vec2 pixel_pos) {
    vec2 normalized = pixel_pos / u_surface_size;
    return vec2(normalized.x * 2.0 - 1.0, 1.0 - normalized.y * 2.0);
}

void main() {
    vec2 local = a_position * u_quad_size;
    vec3 pixel = u_transform * vec3(local, 1.0);
    v_local = local;
    gl_Position = vec4(to_ndc(pixel.xy), 0.0, 1.0);
}
)";

  // Signed distance to an annular sector measured clockwise from 12 o'clock (y-down coordinates).
  constexpr char kFragmentShaderSource[] = R"(
precision highp float;

uniform vec2 u_center;
uniform vec2 u_radii;
uniform vec2 u_angles;
uniform vec4 u_fill;
uniform vec4 u_border;
uniform float u_border_width;
uniform float u_aa;
varying vec2 v_local;

const float TWO_PI = 6.28318530718;

void main() {
    vec2 p = v_local - u_center;
    float r = length(p);
    float innerR = u_radii.x;
    float outerR = u_radii.y;
    float radialDist = max(r - outerR, innerR - r);

    float sectorDist = radialDist;
    float startA = u_angles.x;
    float sweepA = u_angles.y;

    if (sweepA < TWO_PI - 0.0005) {
        float midA = startA + sweepA * 0.5;
        float halfA = sweepA * 0.5;
        // Rotate p so the sector bisector aligns with the +y-up (0, -1) axis.
        // Clockwise angle from (0, -1) is atan(p.x, -p.y).
        float c = cos(midA);
        float s = sin(midA);
        vec2 q = vec2(p.x * c + p.y * s, -p.x * s + p.y * c);
        // Now bisector is (0, -1); fold x >= 0 by symmetry.
        q.x = abs(q.x);
        // Unit direction of the half-angle boundary ray from (0, -1) rotated clockwise by halfA:
        // rayDir = (sin(halfA), -cos(halfA)), outward normal = (cos(halfA), sin(halfA)).
        vec2 n = vec2(cos(halfA), sin(halfA));
        float planeDist = dot(q, n);
        // Outward normal n = (cos(halfA), sin(halfA)): dot(q, n) < 0 inside the sector,
        // > 0 outside (including the complement wedge when halfA > PI/2).
        sectorDist = max(radialDist, planeDist);
    }

    float outerCov = 1.0 - smoothstep(-u_aa, u_aa, sectorDist);
    if (outerCov <= 0.0) {
        discard;
    }

    float bw = max(u_border_width, 0.0);
    float innerCov = bw > 0.0 ? (1.0 - smoothstep(-u_aa, u_aa, sectorDist + bw)) : outerCov;
    float borderCov = clamp(outerCov - innerCov, 0.0, 1.0);

    float fillA = innerCov * u_fill.a;
    float borderA = borderCov * u_border.a;
    float alpha = fillA + borderA;
    if (alpha <= 0.0) {
        discard;
    }
    vec3 rgb = u_fill.rgb * fillA + u_border.rgb * borderA;
    gl_FragColor = vec4(rgb, alpha);
}
)";
} // namespace

void luciole::SunburstProgram::ensureInitialized() {
  if (m_program.isValid()) {
    return;
  }

  m_program.create(kVertexShaderSource, kFragmentShaderSource);
  m_positionLocation = glGetAttribLocation(m_program.id(), "a_position");
  m_surfaceSizeLocation = glGetUniformLocation(m_program.id(), "u_surface_size");
  m_quadSizeLocation = glGetUniformLocation(m_program.id(), "u_quad_size");
  m_centerLocation = glGetUniformLocation(m_program.id(), "u_center");
  m_radiiLocation = glGetUniformLocation(m_program.id(), "u_radii");
  m_anglesLocation = glGetUniformLocation(m_program.id(), "u_angles");
  m_fillLocation = glGetUniformLocation(m_program.id(), "u_fill");
  m_borderLocation = glGetUniformLocation(m_program.id(), "u_border");
  m_borderWidthLocation = glGetUniformLocation(m_program.id(), "u_border_width");
  m_aaLocation = glGetUniformLocation(m_program.id(), "u_aa");
  m_transformLocation = glGetUniformLocation(m_program.id(), "u_transform");

  if (m_positionLocation < 0
      || m_surfaceSizeLocation < 0
      || m_quadSizeLocation < 0
      || m_centerLocation < 0
      || m_radiiLocation < 0
      || m_anglesLocation < 0
      || m_fillLocation < 0
      || m_borderLocation < 0
      || m_borderWidthLocation < 0
      || m_aaLocation < 0
      || m_transformLocation < 0) {
    throw std::runtime_error("failed to query sunburst shader locations");
  }
}

void luciole::SunburstProgram::destroy() {
  m_program.destroy();
  m_positionLocation = -1;
  m_surfaceSizeLocation = -1;
  m_quadSizeLocation = -1;
  m_centerLocation = -1;
  m_radiiLocation = -1;
  m_anglesLocation = -1;
  m_fillLocation = -1;
  m_borderLocation = -1;
  m_borderWidthLocation = -1;
  m_aaLocation = -1;
  m_transformLocation = -1;
}

void luciole::SunburstProgram::abandon() noexcept { m_program.abandon(); }

void luciole::SunburstProgram::draw(
    float surfaceWidth, float surfaceHeight, float width, float height, float centerX, float centerY, float pixelScale,
    float opacity, std::span<const SunburstSectorDraw> sectors, const Mat3& transform
) const {
  if (!m_program.isValid() || width <= 0.0F || height <= 0.0F || sectors.empty() || opacity <= 0.0F) {
    return;
  }

  const std::array<GLfloat, 12> vertices = {
      0.0F, 0.0F, 1.0F, 0.0F, 0.0F, 1.0F, 0.0F, 1.0F, 1.0F, 0.0F, 1.0F, 1.0F,
  };
  const float aa = 0.65F / std::max(pixelScale, 0.01F);

  glUseProgram(m_program.id());
  glUniform2f(m_surfaceSizeLocation, surfaceWidth, surfaceHeight);
  glUniform2f(m_quadSizeLocation, width, height);
  glUniform2f(m_centerLocation, centerX, centerY);
  glUniform1f(m_aaLocation, aa);
  glUniformMatrix3fv(m_transformLocation, 1, GL_FALSE, transform.m.data());

  const auto posAttr = static_cast<GLuint>(m_positionLocation);
  glVertexAttribPointer(posAttr, 2, GL_FLOAT, GL_FALSE, 0, vertices.data());
  glEnableVertexAttribArray(posAttr);

  for (const auto& sector : sectors) {
    if (sector.outerRadius <= sector.innerRadius || sector.sweepAngle <= 0.0F) {
      continue;
    }
    glUniform2f(m_radiiLocation, sector.innerRadius, sector.outerRadius);
    glUniform2f(m_anglesLocation, sector.startAngle, sector.sweepAngle);
    glUniform4f(m_fillLocation, sector.fill.r, sector.fill.g, sector.fill.b, sector.fill.a * opacity);
    glUniform4f(m_borderLocation, sector.border.r, sector.border.g, sector.border.b, sector.border.a * opacity);
    glUniform1f(m_borderWidthLocation, sector.borderWidth);
    glDrawArrays(GL_TRIANGLES, 0, 6);
  }

  glDisableVertexAttribArray(posAttr);
}
