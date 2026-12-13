#pragma once

#include <GLES3/gl3.h>

#include <cstdint>
#include <vector>

#include "kitty_textures.h"

namespace ghostty_android {

class GlyphAtlas;

// Instance positions are in cells of the grid, rows as viewport rows (the
// overscan row below the viewport is `rows`); the vertex shader applies the
// grid origin, the sub-row scroll offset and the pinch scale.
struct CellBgInstance {
  int16_t col;
  int16_t row;
  int16_t span;
  int16_t pad;
  // Premultiplied RGBA8, R in the lowest byte.
  uint32_t color;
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
  // Premultiplied RGBA8 tint, R in the lowest byte; color glyphs use its alpha.
  uint32_t color;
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
  // Premultiplied RGBA8, R in the lowest byte.
  uint32_t clearColor;
};

struct FrameBatches {
  std::vector<CellBgInstance> backgrounds;
  std::vector<GlyphInstance> coverageGlyphs;
  std::vector<GlyphInstance> colorGlyphs;

  void clear() {
    backgrounds.clear();
    coverageGlyphs.clear();
    colorGlyphs.clear();
  }
};

// Shader programs, vertex arrays and triple-buffered streaming instance
// buffers; draws a frame into framebuffer 0: clear, Kitty below background,
// cell backgrounds, Kitty below text, coverage glyphs, color glyphs, Kitty
// above text. Render thread with the context current.
class GlPipeline {
 public:
  bool init();
  void draw(const FrameGeometry& geometry, const FrameBatches& batches,
            const KittyTextures& images, const GlyphAtlas& coverage, const GlyphAtlas& color);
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
  void drawGlyphs(const Program& program, const std::vector<GlyphInstance>& glyphs, size_t offset,
                  const GlyphAtlas& atlas, const FrameGeometry& geometry);

  Program background_;
  Program coverage_;
  Program color_;
  Program image_;
  GLuint backgroundVao_ = 0;
  GLuint glyphVao_ = 0;
  GLuint imageVao_ = 0;
  GLuint buffers_[3] = {};
  size_t bufferSizes_[3] = {};
  uint32_t nextBuffer_ = 0;
  GLuint nearestSampler_ = 0;
  GLuint linearSampler_ = 0;
};

}  // namespace ghostty_android
