#include "gl_pipeline.h"

#include <android/log.h>

#include <algorithm>
#include <cstddef>

#include "glyph_atlas.h"
#include "jni_util.h"

namespace ghostty_android {

namespace {

constexpr const char* kVertexCommon = R"(#version 300 es
precision highp float;
precision highp int;
uniform vec2 uOrigin;
uniform vec2 uCell;
uniform float uScroll;
uniform float uScale;
uniform vec2 uSurface;
vec2 corner() { return vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1)); }
vec4 toClip(vec2 gridPx) {
  vec2 p = uOrigin + (gridPx - vec2(0.0, uScroll)) * uScale;
  return vec4(p.x / uSurface.x * 2.0 - 1.0, 1.0 - p.y / uSurface.y * 2.0, 0.0, 1.0);
}
)";

constexpr const char* kBackgroundVertex = R"(
layout(location = 0) in ivec4 aCell;
layout(location = 1) in vec4 aColor;
out vec4 vColor;
void main() {
  vec2 size = vec2(float(aCell.z) * uCell.x, uCell.y);
  gl_Position = toClip(vec2(aCell.xy) * uCell + corner() * size);
  vColor = aColor;
}
)";

constexpr const char* kBackgroundFragment = R"(#version 300 es
precision mediump float;
in vec4 vColor;
out vec4 fragColor;
void main() { fragColor = vColor; }
)";

constexpr const char* kGlyphVertex = R"(
layout(location = 0) in ivec4 aPos;
layout(location = 1) in uvec4 aAtlas;
layout(location = 2) in uvec2 aLayer;
layout(location = 3) in vec4 aColor;
uniform vec2 uAtlasSize;
out highp vec3 vUv;
out vec4 vColor;
void main() {
  vec2 size = vec2(aAtlas.zw);
  vec2 c = corner();
  gl_Position = toClip(vec2(aPos.xy) * uCell + vec2(aPos.zw) + c * size);
  vUv = vec3((vec2(aAtlas.xy) + c * size) / uAtlasSize, float(aLayer.x));
  vColor = aColor;
}
)";

constexpr const char* kCoverageFragment = R"(#version 300 es
precision mediump float;
precision mediump sampler2DArray;
uniform sampler2DArray uAtlas;
in highp vec3 vUv;
in vec4 vColor;
out vec4 fragColor;
void main() { fragColor = vColor * texture(uAtlas, vUv).r; }
)";

constexpr const char* kColorFragment = R"(#version 300 es
precision mediump float;
precision mediump sampler2DArray;
uniform sampler2DArray uAtlas;
in highp vec3 vUv;
in vec4 vColor;
out vec4 fragColor;
void main() { fragColor = texture(uAtlas, vUv) * vColor.a; }
)";

constexpr const char* kImageVertex = R"(
uniform vec4 uRect;
uniform vec4 uUv;
out highp vec2 vUv;
void main() {
  vec2 c = corner();
  gl_Position = toClip(uRect.xy + c * uRect.zw);
  vUv = mix(uUv.xy, uUv.zw, c);
}
)";

constexpr const char* kImageFragment = R"(#version 300 es
precision mediump float;
uniform sampler2D uImage;
in highp vec2 vUv;
out vec4 fragColor;
void main() {
  vec4 t = texture(uImage, vUv);
  fragColor = vec4(t.rgb * t.a, t.a);
}
)";

GLuint compile(GLenum type, const char* const* sources, GLsizei count) {
  GLuint shader = glCreateShader(type);
  glShaderSource(shader, count, sources, nullptr);
  glCompileShader(shader);
  GLint ok = GL_FALSE;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
  if (ok == GL_TRUE) return shader;
  char log[1024] = {};
  glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
  __android_log_print(ANDROID_LOG_ERROR, kLogTag, "shader compile failed: %s", log);
  glDeleteShader(shader);
  return 0;
}

bool link(GLuint& out, const char* vertexBody, const char* fragment) {
  const char* vertexSources[] = {kVertexCommon, vertexBody};
  GLuint vertex = compile(GL_VERTEX_SHADER, vertexSources, 2);
  GLuint frag = compile(GL_FRAGMENT_SHADER, &fragment, 1);
  if (vertex == 0 || frag == 0) {
    if (vertex != 0) glDeleteShader(vertex);
    if (frag != 0) glDeleteShader(frag);
    return false;
  }
  GLuint program = glCreateProgram();
  glAttachShader(program, vertex);
  glAttachShader(program, frag);
  glLinkProgram(program);
  glDeleteShader(vertex);
  glDeleteShader(frag);
  GLint ok = GL_FALSE;
  glGetProgramiv(program, GL_LINK_STATUS, &ok);
  if (ok != GL_TRUE) {
    char log[1024] = {};
    glGetProgramInfoLog(program, sizeof(log), nullptr, log);
    __android_log_print(ANDROID_LOG_ERROR, kLogTag, "program link failed: %s", log);
    glDeleteProgram(program);
    return false;
  }
  out = program;
  return true;
}

void unpackColor(uint32_t rgba, float out[4]) {
  for (int i = 0; i < 4; ++i) out[i] = static_cast<float>((rgba >> (8 * i)) & 0xFF) / 255.0f;
}

}  // namespace

bool GlPipeline::init() {
  struct Spec {
    Program* program;
    const char* vertex;
    const char* fragment;
  };
  const Spec specs[] = {
      {&background_, kBackgroundVertex, kBackgroundFragment},
      {&coverage_, kGlyphVertex, kCoverageFragment},
      {&color_, kGlyphVertex, kColorFragment},
      {&image_, kImageVertex, kImageFragment},
  };
  for (const Spec& spec : specs) {
    if (!link(spec.program->id, spec.vertex, spec.fragment)) {
      release(false);
      return false;
    }
    Program& p = *spec.program;
    p.origin = glGetUniformLocation(p.id, "uOrigin");
    p.cell = glGetUniformLocation(p.id, "uCell");
    p.scroll = glGetUniformLocation(p.id, "uScroll");
    p.scale = glGetUniformLocation(p.id, "uScale");
    p.surface = glGetUniformLocation(p.id, "uSurface");
    p.atlasSize = glGetUniformLocation(p.id, "uAtlasSize");
    p.rect = glGetUniformLocation(p.id, "uRect");
    p.uv = glGetUniformLocation(p.id, "uUv");
    glUseProgram(p.id);
    // Samplers of every program read texture unit 0.
    GLint sampler = glGetUniformLocation(p.id, spec.program == &image_ ? "uImage" : "uAtlas");
    if (sampler >= 0) glUniform1i(sampler, 0);
  }
  glGenVertexArrays(1, &backgroundVao_);
  glGenVertexArrays(1, &glyphVao_);
  glGenVertexArrays(1, &imageVao_);
  glGenBuffers(3, buffers_);

  glBindVertexArray(backgroundVao_);
  glEnableVertexAttribArray(0);
  glEnableVertexAttribArray(1);
  glVertexAttribDivisor(0, 1);
  glVertexAttribDivisor(1, 1);
  glBindVertexArray(glyphVao_);
  for (GLuint i = 0; i < 4; ++i) {
    glEnableVertexAttribArray(i);
    glVertexAttribDivisor(i, 1);
  }
  glBindVertexArray(0);

  glGenSamplers(1, &nearestSampler_);
  glGenSamplers(1, &linearSampler_);
  for (GLuint sampler : {nearestSampler_, linearSampler_}) {
    const GLint filter = sampler == nearestSampler_ ? GL_NEAREST : GL_LINEAR;
    glSamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER, filter);
    glSamplerParameteri(sampler, GL_TEXTURE_MAG_FILTER, filter);
    glSamplerParameteri(sampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(sampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  }
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_DITHER);
  glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
  return true;
}

void GlPipeline::setCommonUniforms(const Program& program, const FrameGeometry& geometry) {
  glUseProgram(program.id);
  glUniform2f(program.origin, static_cast<float>(geometry.originX),
              static_cast<float>(geometry.originY));
  glUniform2f(program.cell, static_cast<float>(geometry.cellWidth),
              static_cast<float>(geometry.cellHeight));
  glUniform1f(program.scroll, static_cast<float>(geometry.scrollOffsetPx));
  glUniform1f(program.scale, geometry.scale);
  glUniform2f(program.surface, static_cast<float>(geometry.surfaceWidth),
              static_cast<float>(geometry.surfaceHeight));
}

void GlPipeline::drawImages(const std::vector<ImageQuad>& quads, const FrameGeometry& geometry) {
  if (quads.empty()) return;
  setCommonUniforms(image_, geometry);
  glBindVertexArray(imageVao_);
  glBindSampler(0, linearSampler_);
  for (const ImageQuad& quad : quads) {
    glBindTexture(GL_TEXTURE_2D, quad.texture);
    glUniform4f(image_.rect, quad.x, quad.y, quad.width, quad.height);
    glUniform4f(image_.uv, quad.u0, quad.v0, quad.u1, quad.v1);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  }
}

void GlPipeline::drawGlyphs(const Program& program, const std::vector<GlyphInstance>& glyphs,
                            size_t offset, const GlyphAtlas& atlas,
                            const FrameGeometry& geometry) {
  if (glyphs.empty() || atlas.texture() == 0) return;
  setCommonUniforms(program, geometry);
  const auto size = static_cast<float>(atlas.layerSize());
  glUniform2f(program.atlasSize, size, size);
  glBindTexture(GL_TEXTURE_2D_ARRAY, atlas.texture());
  glBindSampler(0, geometry.scale == 1.0f ? nearestSampler_ : linearSampler_);
  glBindVertexArray(glyphVao_);
  constexpr GLsizei stride = sizeof(GlyphInstance);
  const auto base = static_cast<uintptr_t>(offset);
  glVertexAttribIPointer(0, 4, GL_SHORT, stride,
                         reinterpret_cast<const void*>(base + offsetof(GlyphInstance, col)));
  glVertexAttribIPointer(1, 4, GL_UNSIGNED_SHORT, stride,
                         reinterpret_cast<const void*>(base + offsetof(GlyphInstance, atlasX)));
  glVertexAttribIPointer(2, 2, GL_UNSIGNED_SHORT, stride,
                         reinterpret_cast<const void*>(base + offsetof(GlyphInstance, layer)));
  glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride,
                        reinterpret_cast<const void*>(base + offsetof(GlyphInstance, color)));
  glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, static_cast<GLsizei>(glyphs.size()));
}

void GlPipeline::draw(const FrameGeometry& geometry, const FrameBatches& batches,
                      const KittyTextures& images, const GlyphAtlas& coverage,
                      const GlyphAtlas& color) {
  glViewport(0, 0, geometry.surfaceWidth, geometry.surfaceHeight);
  glDisable(GL_SCISSOR_TEST);
  float clear[4];
  unpackColor(geometry.clearColor, clear);
  glClearColor(clear[0], clear[1], clear[2], clear[3]);
  glClear(GL_COLOR_BUFFER_BIT);

  const float gridWidth = static_cast<float>(geometry.columns * geometry.cellWidth) * geometry.scale;
  const float gridHeight = static_cast<float>(geometry.rows * geometry.cellHeight) * geometry.scale;
  const int32_t scissorTop = std::max(0, geometry.originY);
  const int32_t scissorBottom =
      std::min(geometry.surfaceHeight, geometry.originY + static_cast<int32_t>(gridHeight));
  const int32_t scissorLeft = std::max(0, geometry.originX);
  const int32_t scissorRight =
      std::min(geometry.surfaceWidth, geometry.originX + static_cast<int32_t>(gridWidth));
  if (scissorBottom <= scissorTop || scissorRight <= scissorLeft) return;
  glEnable(GL_SCISSOR_TEST);
  glScissor(scissorLeft, geometry.surfaceHeight - scissorBottom, scissorRight - scissorLeft,
            scissorBottom - scissorTop);
  glEnable(GL_BLEND);
  glActiveTexture(GL_TEXTURE0);

  const size_t backgroundBytes = batches.backgrounds.size() * sizeof(CellBgInstance);
  const size_t coverageBytes = batches.coverageGlyphs.size() * sizeof(GlyphInstance);
  const size_t colorBytes = batches.colorGlyphs.size() * sizeof(GlyphInstance);
  const size_t total = backgroundBytes + coverageBytes + colorBytes;
  if (total > 0) {
    const uint32_t slot = nextBuffer_;
    nextBuffer_ = (nextBuffer_ + 1) % 3;
    glBindBuffer(GL_ARRAY_BUFFER, buffers_[slot]);
    bufferSizes_[slot] = std::max(bufferSizes_[slot], total);
    // Orphan the previous contents so the GPU may still read them.
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(bufferSizes_[slot]), nullptr,
                 GL_STREAM_DRAW);
    if (backgroundBytes > 0) {
      glBufferSubData(GL_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(backgroundBytes),
                      batches.backgrounds.data());
    }
    if (coverageBytes > 0) {
      glBufferSubData(GL_ARRAY_BUFFER, static_cast<GLintptr>(backgroundBytes),
                      static_cast<GLsizeiptr>(coverageBytes), batches.coverageGlyphs.data());
    }
    if (colorBytes > 0) {
      glBufferSubData(GL_ARRAY_BUFFER, static_cast<GLintptr>(backgroundBytes + coverageBytes),
                      static_cast<GLsizeiptr>(colorBytes), batches.colorGlyphs.data());
    }
  }

  drawImages(images.belowBackground(), geometry);

  if (!batches.backgrounds.empty()) {
    setCommonUniforms(background_, geometry);
    glBindVertexArray(backgroundVao_);
    constexpr GLsizei stride = sizeof(CellBgInstance);
    glVertexAttribIPointer(0, 4, GL_SHORT, stride,
                           reinterpret_cast<const void*>(offsetof(CellBgInstance, col)));
    glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride,
                          reinterpret_cast<const void*>(offsetof(CellBgInstance, color)));
    glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4,
                          static_cast<GLsizei>(batches.backgrounds.size()));
  }

  drawImages(images.belowText(), geometry);
  drawGlyphs(coverage_, batches.coverageGlyphs, backgroundBytes, coverage, geometry);
  drawGlyphs(color_, batches.colorGlyphs, backgroundBytes + coverageBytes, color, geometry);
  drawImages(images.aboveText(), geometry);

  glBindVertexArray(0);
  glBindSampler(0, 0);
}

void GlPipeline::release(bool contextLost) {
  if (!contextLost) {
    for (Program* p : {&background_, &coverage_, &color_, &image_}) {
      if (p->id != 0) glDeleteProgram(p->id);
    }
    GLuint vaos[] = {backgroundVao_, glyphVao_, imageVao_};
    glDeleteVertexArrays(3, vaos);
    glDeleteBuffers(3, buffers_);
    GLuint samplers[] = {nearestSampler_, linearSampler_};
    glDeleteSamplers(2, samplers);
  }
  background_ = {};
  coverage_ = {};
  color_ = {};
  image_ = {};
  backgroundVao_ = glyphVao_ = imageVao_ = 0;
  for (int i = 0; i < 3; ++i) {
    buffers_[i] = 0;
    bufferSizes_[i] = 0;
  }
  nearestSampler_ = linearSampler_ = 0;
}

}  // namespace ghostty_android
