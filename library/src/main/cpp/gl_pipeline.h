#pragma once

#include <GLES3/gl3.h>

#include <cstdint>
#include <span>
#include <vector>

#include "kitty_textures.h"

namespace ghostty_android {

class GlyphAtlas;
enum class AtlasFormat : uint8_t;

struct PremulRgba8 {
  uint8_t r, g, b, a;

  static PremulRgba8 from(GhosttyColorRgb color, float alpha = 1.0f);
  bool operator==(const PremulRgba8&) const = default;
};

static_assert(sizeof(PremulRgba8) == 4 && alignof(PremulRgba8) == 1);

struct CellBgInstance {
  int16_t col;
  int16_t row;
  int16_t span;
  int16_t pad;
  PremulRgba8 color;
};

struct GlyphInstance {
  int16_t col;
  int16_t row;
  // Bitmap top-left relative to the cell's top-left, in pixels.
  int16_t offsetX;
  int16_t offsetY;
  uint16_t atlasX;
  uint16_t atlasY;
  uint16_t width;
  uint16_t height;
  uint16_t layer;
  uint16_t pad;
  PremulRgba8 color;
};

struct FrameGeometry {
  int32_t surfaceWidth;
  int32_t surfaceHeight;
  // Top-left of the grid in the surface, after the viewport shift.
  int32_t originX;
  int32_t originY;
  int32_t cellWidth;
  int32_t cellHeight;
  int32_t columns;
  int32_t rows;
  // Whole pixels the grid is drawn shifted up by.
  int32_t scrollOffsetPx;
  float scale;
  PremulRgba8 clearColor;
};

static_assert(sizeof(CellBgInstance) == 12 && sizeof(GlyphInstance) == 24);

class GlPipeline {
 public:
  bool init();
  bool beginFrame(const FrameGeometry& geometry, std::span<const CellBgInstance> backgrounds,
                  const KittyTextures& images);
  void drawGlyphBatch(const FrameGeometry& geometry, AtlasFormat format, const GlyphAtlas& atlas,
                      std::span<const GlyphInstance> glyphs);
  void endFrame(const FrameGeometry& geometry, const KittyTextures& images);
  // The GL objects are already gone when `contextLost`.
  void release(bool contextLost);

 private:
  struct Program {
    GLuint id = 0;
    GLint origin = -1;
    GLint cell = -1;
    GLint scroll = -1;
    GLint scale = -1;
    GLint surface = -1;
    GLint atlasSize = -1;
    GLint rect = -1;
    GLint uv = -1;
  };

  void setCommonUniforms(const Program& program, const FrameGeometry& geometry);
  void drawImages(const std::vector<ImageQuad>& quads, const FrameGeometry& geometry);
  void uploadInstances(const void* data, size_t size);

  Program background_;
  Program coverage_;
  Program color_;
  Program image_;
  GLuint backgroundVao_ = 0;
  GLuint glyphVao_ = 0;
  GLuint imageVao_ = 0;
  GLuint buffers_[3] = {};
  uint32_t nextBuffer_ = 0;
  GLuint nearestSampler_ = 0;
  GLuint linearSampler_ = 0;
};

}  // namespace ghostty_android
