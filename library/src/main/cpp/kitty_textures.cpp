#include "kitty_textures.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>
#include <utility>

namespace ghostty_android {
namespace {

// The ES 3.0 minimum, used when the query fails.
constexpr GLint kMinMaxTextureSize = 2048;

uint32_t bytesPerPixel(GhosttyKittyImageFormat format) {
  switch (format) {
    case GHOSTTY_KITTY_IMAGE_FORMAT_RGB:
      return 3;
    case GHOSTTY_KITTY_IMAGE_FORMAT_RGBA:
      return 4;
    case GHOSTTY_KITTY_IMAGE_FORMAT_GRAY_ALPHA:
      return 2;
    case GHOSTTY_KITTY_IMAGE_FORMAT_GRAY:
      return 1;
    default:
      // PNG is decoded to RGBA before storage and never reported.
      return 0;
  }
}

inline void writeRgba(const uint8_t* src, GhosttyKittyImageFormat format, uint8_t* dst) {
  switch (format) {
    case GHOSTTY_KITTY_IMAGE_FORMAT_RGB:
      dst[0] = src[0];
      dst[1] = src[1];
      dst[2] = src[2];
      dst[3] = 255;
      break;
    case GHOSTTY_KITTY_IMAGE_FORMAT_RGBA:
      std::memcpy(dst, src, 4);
      break;
    case GHOSTTY_KITTY_IMAGE_FORMAT_GRAY_ALPHA:
      dst[0] = dst[1] = dst[2] = src[0];
      dst[3] = src[1];
      break;
    case GHOSTTY_KITTY_IMAGE_FORMAT_GRAY:
      dst[0] = dst[1] = dst[2] = src[0];
      dst[3] = 255;
      break;
    default:
      break;
  }
}

// Converts width x height pixels of `format` to straight-alpha RGBA8 of
// dstWidth x dstHeight, taking the nearest source pixel when the sizes differ.
void convertToRgba(const uint8_t* src, uint32_t width, uint32_t height,
                   GhosttyKittyImageFormat format, uint8_t* dst, uint32_t dstWidth,
                   uint32_t dstHeight) {
  const uint32_t bpp = bytesPerPixel(format);
  if (dstWidth == width && dstHeight == height) {
    // Per-format loops so the compiler can vectorize the common case.
    const size_t count = size_t(width) * height;
    switch (format) {
      case GHOSTTY_KITTY_IMAGE_FORMAT_RGB:
        for (size_t i = 0; i < count; ++i) {
          dst[i * 4 + 0] = src[i * 3 + 0];
          dst[i * 4 + 1] = src[i * 3 + 1];
          dst[i * 4 + 2] = src[i * 3 + 2];
          dst[i * 4 + 3] = 255;
        }
        return;
      case GHOSTTY_KITTY_IMAGE_FORMAT_RGBA:
        std::memcpy(dst, src, count * 4);
        return;
      case GHOSTTY_KITTY_IMAGE_FORMAT_GRAY_ALPHA:
        for (size_t i = 0; i < count; ++i) {
          const uint8_t gray = src[i * 2];
          dst[i * 4 + 0] = gray;
          dst[i * 4 + 1] = gray;
          dst[i * 4 + 2] = gray;
          dst[i * 4 + 3] = src[i * 2 + 1];
        }
        return;
      case GHOSTTY_KITTY_IMAGE_FORMAT_GRAY:
        for (size_t i = 0; i < count; ++i) {
          const uint8_t gray = src[i];
          dst[i * 4 + 0] = gray;
          dst[i * 4 + 1] = gray;
          dst[i * 4 + 2] = gray;
          dst[i * 4 + 3] = 255;
        }
        return;
      default:
        return;
    }
  }
  for (uint32_t y = 0; y < dstHeight; ++y) {
    const auto sy = uint32_t((uint64_t(y) * 2 + 1) * height / (uint64_t(dstHeight) * 2));
    const uint8_t* row = src + size_t(sy) * width * bpp;
    for (uint32_t x = 0; x < dstWidth; ++x, dst += 4) {
      const auto sx = uint32_t((uint64_t(x) * 2 + 1) * width / (uint64_t(dstWidth) * 2));
      writeRgba(row + size_t(sx) * bpp, format, dst);
    }
  }
}

}  // namespace

uint8_t* PixelBuffer::reserve(size_t size) {
  if (size > capacity) {
    data.reset(new (std::nothrow) uint8_t[size]);
    capacity = data ? size : 0;
  }
  return data.get();
}

void KittyPixelBatch::append(KittyImageRequest request, uint32_t width, uint32_t height,
                             GhosttyKittyImageFormat format, GhosttyString pixels) {
  const uint32_t bpp = bytesPerPixel(format);
  const uint64_t count = uint64_t(width) * height;
  if (bpp == 0 || count == 0 || count > std::numeric_limits<uint64_t>::max() / 4 ||
      count * bpp != pixels.len) return;

  if (count_ == images_.size()) images_.emplace_back();
  StagedImage& image = images_[count_];
  uint8_t* copy = image.pixels.reserve(pixels.len);
  if (!copy) return;
  std::memcpy(copy, pixels.ptr, pixels.len);
  image.imageId = request.imageId;
  image.generation = request.generation;
  image.width = width;
  image.height = height;
  image.format = format;
  ++count_;
}

KittyTextures::KittyTextures() {
  if (ghostty_render_state_image_iterator_new(nullptr, &iterator_) != GHOSTTY_SUCCESS) {
    iterator_ = nullptr;
  }
}

KittyTextures::~KittyTextures() { ghostty_render_state_image_iterator_free(iterator_); }

bool KittyTextures::syncPlacements(GhosttyRenderState state, int32_t cellWidth, int32_t cellHeight,
                                   std::vector<KittyImageRequest>& missing) {
  missing.clear();
  uint64_t generation = 0;
  if (ghostty_render_state_get(state, GHOSTTY_RENDER_STATE_DATA_IMAGE_PLACEMENTS_GENERATION,
                               &generation) != GHOSTTY_SUCCESS) {
    generation = 0;
  }
  if (!haveList_ || generation != listGeneration_ || state != listState_ ||
      cellWidth != listCellWidth_ || cellHeight != listCellHeight_) {
    haveList_ = true;
    listState_ = state;
    listGeneration_ = generation;
    listCellWidth_ = cellWidth;
    listCellHeight_ = cellHeight;
    rebuild(state, cellWidth, cellHeight, missing);
    return true;
  }
  return false;
}

void KittyTextures::rebuild(GhosttyRenderState state, int32_t cellWidth, int32_t cellHeight,
                            std::vector<KittyImageRequest>& missing) {
  placements_.clear();
  ++listEpoch_;
  if (iterator_ == nullptr || cellWidth <= 0 || cellHeight <= 0) return;
  if (ghostty_render_state_get(state, GHOSTTY_RENDER_STATE_DATA_IMAGE_ITERATOR, &iterator_) !=
      GHOSTTY_SUCCESS) {
    return;
  }

  static constexpr GhosttyRenderStateImageData kKeys[] = {
      GHOSTTY_RENDER_STATE_IMAGE_DATA_PROTOCOL,
      GHOSTTY_RENDER_STATE_IMAGE_DATA_IMAGE_ID,
      GHOSTTY_RENDER_STATE_IMAGE_DATA_IMAGE_GENERATION,
      GHOSTTY_RENDER_STATE_IMAGE_DATA_LAYER,
      GHOSTTY_RENDER_STATE_IMAGE_DATA_Z,
      GHOSTTY_RENDER_STATE_IMAGE_DATA_VIEWPORT_COL,
      GHOSTTY_RENDER_STATE_IMAGE_DATA_VIEWPORT_ROW,
      GHOSTTY_RENDER_STATE_IMAGE_DATA_CELL_OFFSET_X,
      GHOSTTY_RENDER_STATE_IMAGE_DATA_CELL_OFFSET_Y,
      GHOSTTY_RENDER_STATE_IMAGE_DATA_PIXEL_WIDTH,
      GHOSTTY_RENDER_STATE_IMAGE_DATA_PIXEL_HEIGHT,
      GHOSTTY_RENDER_STATE_IMAGE_DATA_SOURCE_X,
      GHOSTTY_RENDER_STATE_IMAGE_DATA_SOURCE_Y,
      GHOSTTY_RENDER_STATE_IMAGE_DATA_SOURCE_WIDTH,
      GHOSTTY_RENDER_STATE_IMAGE_DATA_SOURCE_HEIGHT,
  };
  constexpr size_t kKeyCount = sizeof(kKeys) / sizeof(kKeys[0]);

  uint32_t order = 0;
  while (ghostty_render_state_image_iterator_next(iterator_)) {
    GhosttyImageProtocol protocol{};
    GhosttyImageLayer layer{};
    uint32_t imageId = 0, offsetX = 0, offsetY = 0, width = 0, height = 0;
    uint32_t sourceX = 0, sourceY = 0, sourceWidth = 0, sourceHeight = 0;
    uint64_t generation = 0;
    int32_t z = 0, col = 0, row = 0;
    void* values[] = {
        &protocol, &imageId, &generation, &layer,   &z,       &col,         &row,
        &offsetX,  &offsetY, &width,      &height,  &sourceX, &sourceY,     &sourceWidth,
        &sourceHeight,
    };
    static_assert(sizeof(values) / sizeof(values[0]) == kKeyCount);
    if (ghostty_render_state_image_get_multi(iterator_, kKeyCount, kKeys, values, nullptr) !=
        GHOSTTY_SUCCESS) {
      continue;
    }
    if (protocol != GHOSTTY_IMAGE_PROTOCOL_KITTY) continue;
    if (layer != GHOSTTY_IMAGE_LAYER_BELOW_BACKGROUND &&
        layer != GHOSTTY_IMAGE_LAYER_BELOW_TEXT &&
        layer != GHOSTTY_IMAGE_LAYER_ABOVE_TEXT) {
      continue;
    }
    if (width == 0 || height == 0 || sourceWidth == 0 || sourceHeight == 0) continue;

    placements_.push_back(Placement{
        .imageId = imageId,
        .generation = generation,
        .layer = uint32_t(layer),
        .z = z,
        .order = order++,
        .x = float(int64_t(col) * cellWidth + offsetX),
        .y = float(int64_t(row) * cellHeight + offsetY),
        .width = float(width),
        .height = float(height),
        .sourceX = sourceX,
        .sourceY = sourceY,
        .sourceWidth = sourceWidth,
        .sourceHeight = sourceHeight,
    });

    // One update reports one generation per image, so the first placement of
    // an image decides.
    Texture& texture = textures_[imageId];
    if (texture.listEpoch == listEpoch_) continue;
    texture.listEpoch = listEpoch_;
    texture.wantedGeneration = generation;
    if (texture.generation != generation) missing.push_back({imageId, generation});
  }

  // Iteration order is not drawing order.
  std::sort(placements_.begin(), placements_.end(), [](const Placement& a, const Placement& b) {
    if (a.layer != b.layer) return a.layer < b.layer;
    if (a.z != b.z) return a.z < b.z;
    return a.order < b.order;
  });
}

void KittyTextures::upload(KittyPixelBatch& batch, bool keepBuffers) {
  if (!batch.items().empty()) {
    if (maxTextureSize_ <= 0) {
      glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTextureSize_);
      maxTextureSize_ = std::max(maxTextureSize_, kMinMaxTextureSize);
    }
    GLint alignment = 4, rowLength = 0, skipPixels = 0, skipRows = 0;
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
    glGetIntegerv(GL_UNPACK_ROW_LENGTH, &rowLength);
    glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &skipPixels);
    glGetIntegerv(GL_UNPACK_SKIP_ROWS, &skipRows);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);

    for (const StagedImage& staged : batch.items()) uploadStaged(staged);

    glPixelStorei(GL_UNPACK_ALIGNMENT, alignment);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, rowLength);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, skipPixels);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, skipRows);
  }
  if (!keepBuffers) {
    batch.releaseMemory();
    converted_ = {};
  }
  refreshLists();
}

void KittyTextures::uploadStaged(const StagedImage& staged) {
  auto found = textures_.find(staged.imageId);
  if (found == textures_.end()) return;
  Texture& texture = found->second;
  // Off the current list, or a generation the list no longer wants.
  if (texture.listEpoch != listEpoch_ || texture.wantedGeneration != staged.generation) return;

  uint32_t width = staged.width;
  uint32_t height = staged.height;
  const auto maxSize = uint32_t(maxTextureSize_);
  if (width > maxSize || height > maxSize) {
    // Too large for one texture: scale down to fit, keeping the aspect ratio.
    const double scale = std::min(double(maxSize) / width, double(maxSize) / height);
    width = std::clamp(uint32_t(width * scale), 1u, maxSize);
    height = std::clamp(uint32_t(height * scale), 1u, maxSize);
  }

  const uint8_t* pixels = staged.pixels.data.get();
  if (staged.format != GHOSTTY_KITTY_IMAGE_FORMAT_RGBA || width != staged.width ||
      height != staged.height) {
    uint8_t* rgba = converted_.reserve(size_t(width) * height * 4);
    if (rgba == nullptr) return;
    convertToRgba(pixels, staged.width, staged.height, staged.format, rgba, width, height);
    pixels = rgba;
  }

  if (texture.name == 0) {
    glGenTextures(1, &texture.name);
    if (texture.name == 0) return;
    glBindTexture(GL_TEXTURE_2D, texture.name);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    texture.width = 0;
    texture.height = 0;
  } else {
    glBindTexture(GL_TEXTURE_2D, texture.name);
  }
  if (texture.width == width && texture.height == height) {
    // Same storage, e.g. the next animation frame.
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, GLsizei(width), GLsizei(height), GL_RGBA,
                    GL_UNSIGNED_BYTE, pixels);
  } else {
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, GLsizei(width), GLsizei(height), 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, pixels);
  }
  texture.generation = staged.generation;
  texture.imageWidth = staged.width;
  texture.imageHeight = staged.height;
  texture.width = width;
  texture.height = height;
}

void KittyTextures::refreshLists() {
  // Textures of images no longer on the list.
  std::vector<GLuint> doomed;
  for (auto it = textures_.begin(); it != textures_.end();) {
    if (it->second.listEpoch == listEpoch_) {
      ++it;
      continue;
    }
    if (it->second.name != 0) doomed.push_back(it->second.name);
    it = textures_.erase(it);
  }
  if (!doomed.empty()) glDeleteTextures(GLsizei(doomed.size()), doomed.data());

  belowBackground_.clear();
  belowText_.clear();
  aboveText_.clear();
  for (const Placement& placement : placements_) {
    auto found = textures_.find(placement.imageId);
    if (found == textures_.end()) continue;
    const Texture& texture = found->second;
    if (texture.name == 0 || texture.generation != placement.generation) continue;

    const float imageWidth = float(texture.imageWidth);
    const float imageHeight = float(texture.imageHeight);
    const uint64_t right =
        std::min<uint64_t>(uint64_t(placement.sourceX) + placement.sourceWidth, texture.imageWidth);
    const uint64_t bottom = std::min<uint64_t>(uint64_t(placement.sourceY) + placement.sourceHeight,
                                               texture.imageHeight);
    const ImageQuad quad{
        .texture = texture.name,
        .x = placement.x,
        .y = placement.y,
        .width = placement.width,
        .height = placement.height,
        .u0 = std::min(float(placement.sourceX) / imageWidth, 1.0f),
        .v0 = std::min(float(placement.sourceY) / imageHeight, 1.0f),
        .u1 = float(right) / imageWidth,
        .v1 = float(bottom) / imageHeight,
    };
    switch (placement.layer) {
      case GHOSTTY_IMAGE_LAYER_BELOW_BACKGROUND:
        belowBackground_.push_back(quad);
        break;
      case GHOSTTY_IMAGE_LAYER_BELOW_TEXT:
        belowText_.push_back(quad);
        break;
      default:
        aboveText_.push_back(quad);
        break;
    }
  }
}

void KittyTextures::release(bool contextLost) {
  if (!contextLost) {
    std::vector<GLuint> names;
    names.reserve(textures_.size());
    for (const auto& entry : textures_) {
      if (entry.second.name != 0) names.push_back(entry.second.name);
    }
    if (!names.empty()) glDeleteTextures(GLsizei(names.size()), names.data());
  }
  textures_.clear();
  placements_.clear();
  converted_ = {};
  belowBackground_.clear();
  belowText_.clear();
  aboveText_.clear();
  haveList_ = false;
  listState_ = nullptr;
  maxTextureSize_ = 0;
}

}  // namespace ghostty_android
