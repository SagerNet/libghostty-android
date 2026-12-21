#pragma once

#include <GLES3/gl3.h>
#include <ghostty/vt.h>

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "render_bridge.h"

namespace ghostty_android {

struct ImageQuad {
  // GL_TEXTURE_2D, GL_RGBA8 with straight (not premultiplied) alpha and only
  // level 0. Texture parameters are GL_LINEAR / GL_CLAMP_TO_EDGE so it is
  // complete without a sampler object; filtering is the caller's sampler.
  GLuint texture;
  // Destination in pixels relative to the top-left of viewport row 0; may
  // extend past the grid on any side.
  float x, y, width, height;
  // Normalized source rectangle.
  float u0, v0, u1, v1;
};

class KittyTextures {
 public:
  KittyTextures();
  // Makes no GL calls: call release first, or GL textures leak.
  ~KittyTextures();
  KittyTextures(const KittyTextures&) = delete;
  KittyTextures& operator=(const KittyTextures&) = delete;

  bool syncPlacements(GhosttyRenderState state, int32_t cellWidth, int32_t cellHeight,
                      std::vector<KittyImageRequest>& missing);
  void upload(KittyPixelBatch& batch, bool keepBuffers);
  uint64_t revision() const { return listEpoch_; }

  const std::vector<ImageQuad>& belowBackground() const { return belowBackground_; }
  const std::vector<ImageQuad>& belowText() const { return belowText_; }
  const std::vector<ImageQuad>& aboveText() const { return aboveText_; }

  void release(bool contextLost);

 private:
  struct Placement {
    uint32_t imageId;
    uint64_t generation;
    uint32_t layer;
    int32_t z;
    uint32_t order;
    float x, y, width, height;
    uint32_t sourceX, sourceY, sourceWidth, sourceHeight;
  };

  struct Texture {
    GLuint name = 0;
    // Generation of the pixels in `name`; 0 when it has none.
    uint64_t generation = 0;
    // Size of the source image, for normalizing source rectangles.
    uint32_t imageWidth = 0;
    uint32_t imageHeight = 0;
    // Size of level 0; smaller than the image when it exceeded
    // GL_MAX_TEXTURE_SIZE.
    uint32_t width = 0;
    uint32_t height = 0;
    // The rebuild that last listed this image, and the generation it wants.
    uint64_t listEpoch = 0;
    uint64_t wantedGeneration = 0;
  };

  void rebuild(GhosttyRenderState state, int32_t cellWidth, int32_t cellHeight,
               std::vector<KittyImageRequest>& missing);
  void uploadStaged(const StagedImage& staged);
  void refreshLists();

  GhosttyRenderStateImageIterator iterator_ = nullptr;

  // What the current lists were built from.
  bool haveList_ = false;
  GhosttyRenderState listState_ = nullptr;
  uint64_t listGeneration_ = 0;
  int32_t listCellWidth_ = 0;
  int32_t listCellHeight_ = 0;
  uint64_t listEpoch_ = 0;
  std::vector<Placement> placements_;
  std::unordered_map<uint32_t, Texture> textures_;
  PixelBuffer converted_;
  GLint maxTextureSize_ = 0;

  std::vector<ImageQuad> belowBackground_;
  std::vector<ImageQuad> belowText_;
  std::vector<ImageQuad> aboveText_;
};

}  // namespace ghostty_android
