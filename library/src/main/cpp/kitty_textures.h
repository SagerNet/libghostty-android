#pragma once

#include <GLES3/gl3.h>
#include <ghostty/vt.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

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

// GL textures of Kitty images keyed by (image id, image generation), and the
// draw lists of the visible placements per layer, sorted by z. Render thread
// only. A frame calls, in order: tick with the terminal held, collect with the
// render state held, readPixels (only when collect asked) with the terminal
// held again, then upload with no lock held.
class KittyTextures {
 public:
  KittyTextures();
  // Makes no GL calls: call release first, or GL textures leak.
  ~KittyTextures();
  KittyTextures(const KittyTextures&) = delete;
  KittyTextures& operator=(const KittyTextures&) = delete;

  // Terminal held, before the render state update. Advances animations;
  // returns the CLOCK_MONOTONIC time in nanoseconds the next animation frame
  // is due, never earlier than 8 ms after `nowNs`. nullopt when nothing plays.
  std::optional<int64_t> tick(GhosttyTerminal terminal, int64_t nowNs);

  // Render state held, after the update completed. Rebuilds the draw lists
  // when the placements generation, the render state handle or the cell size
  // changed; otherwise returns at once. The cell size must be the one the
  // terminal was resized with. Returns true when an image on the lists has
  // no pixels for its generation yet.
  bool collect(GhosttyRenderState state, int32_t cellWidth, int32_t cellHeight);

  // Terminal held, render state not held. Copies the pixels collect asked for;
  // images deleted or replaced since are skipped and stay off the lists until
  // the next rebuild.
  void readPixels(GhosttyTerminal terminal);

  // GL context current, no GL_PIXEL_UNPACK_BUFFER bound. Uploads copied
  // pixels, deletes textures no longer on the lists and refreshes the lists.
  // Changes the GL_TEXTURE_2D binding of the active texture unit when it
  // uploads; the unpack pixel store state is restored.
  void upload();

  // Valid from upload until the next upload or release.
  const std::vector<ImageQuad>& belowBackground() const { return belowBackground_; }
  const std::vector<ImageQuad>& belowText() const { return belowText_; }
  const std::vector<ImageQuad>& aboveText() const { return aboveText_; }

  // GL context current, or lost when `contextLost`. Drops every texture; the
  // next collect rebuilds the lists and asks for all pixels again.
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

  struct PixelRequest {
    uint32_t imageId;
    uint64_t generation;
  };

  // Uninitialized growable byte storage.
  struct PixelBuffer {
    std::unique_ptr<uint8_t[]> data;
    size_t capacity = 0;
    // nullptr when the allocation fails.
    uint8_t* reserve(size_t size);
  };

  struct StagedImage {
    uint32_t imageId = 0;
    uint64_t generation = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    GhosttyKittyImageFormat format = GHOSTTY_KITTY_IMAGE_FORMAT_RGBA;
    PixelBuffer pixels;
  };

  void rebuild(GhosttyRenderState state, int32_t cellWidth, int32_t cellHeight);
  void uploadStaged(StagedImage& staged);
  void refreshLists();
  void freeBuffers();

  GhosttyRenderStateImageIterator iterator_ = nullptr;

  // What the current lists were built from.
  bool haveList_ = false;
  GhosttyRenderState listState_ = nullptr;
  uint64_t listGeneration_ = 0;
  int32_t listCellWidth_ = 0;
  int32_t listCellHeight_ = 0;
  uint64_t listEpoch_ = 0;
  // The lists need refreshing in the next upload.
  bool listsDirty_ = false;

  std::vector<Placement> placements_;
  std::unordered_map<uint32_t, Texture> textures_;
  std::vector<PixelRequest> requests_;
  // staged_[0, stagedCount_) wait for upload; the rest keep their buffers.
  std::vector<StagedImage> staged_;
  size_t stagedCount_ = 0;
  PixelBuffer converted_;
  bool buffersHeld_ = false;
  // The last tick found a playing animation; staging buffers are kept.
  bool animating_ = false;
  GLint maxTextureSize_ = 0;

  std::vector<ImageQuad> belowBackground_;
  std::vector<ImageQuad> belowText_;
  std::vector<ImageQuad> aboveText_;
};

}  // namespace ghostty_android
