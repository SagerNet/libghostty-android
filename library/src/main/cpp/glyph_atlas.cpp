#include "glyph_atlas.h"

#include <algorithm>
#include <cstring>

namespace ghostty_android {

namespace {

constexpr int32_t kGutter = 1;
constexpr int32_t kShelfRounding = 4;

int32_t bytesPerTexel(AtlasFormat format) { return format == AtlasFormat::Color ? 4 : 1; }

GLenum internalFormat(AtlasFormat format) {
  return format == AtlasFormat::Color ? GL_RGBA8 : GL_R8;
}

GLenum pixelFormat(AtlasFormat format) { return format == AtlasFormat::Color ? GL_RGBA : GL_RED; }

}  // namespace

GlyphAtlas::GlyphAtlas(AtlasFormat format, int32_t layerSize, int32_t maxLayers)
    : format_(format), layerSize_(layerSize), maxLayers_(maxLayers) {}

std::optional<AtlasRegion> GlyphAtlas::place(uint16_t layerIndex, int32_t width, int32_t height) {
  Layer& layer = layers_[layerIndex];
  const int32_t blockWidth = width + 2 * kGutter;
  const int32_t blockHeight = height + 2 * kGutter;
  Shelf* best = nullptr;
  for (Shelf& shelf : layer.shelves) {
    if (shelf.height < blockHeight || shelf.x + blockWidth > layerSize_) continue;
    // Keep tall shelves for tall glyphs.
    if (shelf.height > blockHeight * 2) continue;
    if (best == nullptr || shelf.height < best->height) best = &shelf;
  }
  if (best == nullptr) {
    const int32_t shelfHeight =
        std::min(layerSize_, (blockHeight + kShelfRounding - 1) / kShelfRounding * kShelfRounding);
    if (layer.top + shelfHeight > layerSize_) return std::nullopt;
    layer.shelves.push_back({layer.top, shelfHeight, 0});
    layer.top += shelfHeight;
    best = &layer.shelves.back();
  }
  AtlasRegion region{layerIndex, static_cast<uint16_t>(best->x + kGutter),
                     static_cast<uint16_t>(best->y + kGutter), static_cast<uint16_t>(width),
                     static_cast<uint16_t>(height)};
  best->x += blockWidth;
  return region;
}

bool GlyphAtlas::grow() {
  if (capacity_ >= maxLayers_) return false;
  const int32_t capacity = capacity_ == 0 ? 1 : std::min(capacity_ * 2, maxLayers_);
  GLuint texture = 0;
  glGenTextures(1, &texture);
  glBindTexture(GL_TEXTURE_2D_ARRAY, texture);
  glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, 0);
  glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, internalFormat(format_), layerSize_, layerSize_, capacity,
               0, pixelFormat(format_), GL_UNSIGNED_BYTE, nullptr);
  if (texture_ != 0) {
    GLuint framebuffer = 0;
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
    for (int32_t layer = 0; layer < capacity_; ++layer) {
      glFramebufferTextureLayer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, texture_, 0, layer);
      glCopyTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, layer, 0, 0, layerSize_, layerSize_);
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &framebuffer);
    glDeleteTextures(1, &texture_);
  }
  texture_ = texture;
  capacity_ = capacity;
  return true;
}

std::optional<AtlasRegion> GlyphAtlas::allocate(int32_t width, int32_t height, uint64_t frame,
                                                std::optional<uint16_t>& recycled) {
  recycled.reset();
  if (width + 2 * kGutter > layerSize_ || height + 2 * kGutter > layerSize_) return std::nullopt;
  for (size_t i = 0; i < layers_.size(); ++i) {
    if (auto region = place(static_cast<uint16_t>(i), width, height)) {
      layers_[i].lastUsed = frame;
      return region;
    }
  }
  if (static_cast<int32_t>(layers_.size()) < capacity_ || grow()) {
    layers_.emplace_back();
  } else {
    auto oldest = layers_.end();
    for (auto it = layers_.begin(); it != layers_.end(); ++it) {
      if (it->lastUsed < frame && (oldest == layers_.end() || it->lastUsed < oldest->lastUsed)) {
        oldest = it;
      }
    }
    if (oldest == layers_.end()) return std::nullopt;
    *oldest = Layer{};
    recycled = static_cast<uint16_t>(oldest - layers_.begin());
  }
  const auto index = recycled ? *recycled : static_cast<uint16_t>(layers_.size() - 1);
  auto region = place(index, width, height);
  layers_[index].lastUsed = frame;
  return region;
}

void GlyphAtlas::upload(const AtlasRegion& region, const uint8_t* pixels, int32_t rowLengthPx) {
  const int32_t bpp = bytesPerTexel(format_);
  const int32_t blockWidth = region.width + 2 * kGutter;
  const int32_t blockHeight = region.height + 2 * kGutter;
  scratch_.assign(static_cast<size_t>(blockWidth) * blockHeight * bpp, 0);
  for (int32_t y = 0; y < region.height; ++y) {
    std::memcpy(&scratch_[((y + kGutter) * blockWidth + kGutter) * bpp],
                pixels + static_cast<size_t>(y) * rowLengthPx * bpp,
                static_cast<size_t>(region.width) * bpp);
  }
  glBindTexture(GL_TEXTURE_2D_ARRAY, texture_);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, region.x - kGutter, region.y - kGutter, region.layer,
                  blockWidth, blockHeight, 1, pixelFormat(format_), GL_UNSIGNED_BYTE,
                  scratch_.data());
}

void GlyphAtlas::release(bool contextLost) {
  if (texture_ != 0 && !contextLost) glDeleteTextures(1, &texture_);
  texture_ = 0;
  capacity_ = 0;
  layers_.clear();
  scratch_ = {};
}

GlyphStore::GlyphStore()
    : coverage_(AtlasFormat::Coverage, 1024, 16), color_(AtlasFormat::Color, 1024, 8) {}

void GlyphStore::reset(const CellMetrics& metrics) {
  metrics_ = metrics;
  coverage_.release(false);
  color_.release(false);
  entries_.clear();
  origins_.clear();
  queued_.clear();
  textKeys_.clear();
  textIndex_.clear();
  otherIndex_.clear();
  missing_.clear();
}

uint32_t GlyphStore::add(Origin origin) {
  const auto index = static_cast<uint32_t>(entries_.size());
  entries_.push_back({{}, 0, 0, false, GlyphState::Missing});
  origins_.push_back(origin);
  queued_.push_back(false);
  return index;
}

uint32_t GlyphStore::text(const GlyphKey& key) {
  if (auto it = textIndex_.find(key); it != textIndex_.end()) return it->second;
  const uint32_t index =
      add({Source::Text, key.cellSpan, static_cast<uint32_t>(textKeys_.size())});
  textKeys_.push_back(key);
  textIndex_.emplace(key, index);
  return index;
}

uint32_t GlyphStore::procedural(uint32_t codepoint, uint8_t cellSpan) {
  const uint64_t key = (uint64_t{1} << 40) | (uint64_t{cellSpan} << 32) | codepoint;
  if (auto it = otherIndex_.find(key); it != otherIndex_.end()) return it->second;
  const uint32_t index = add({Source::Procedural, cellSpan, codepoint});
  otherIndex_.emplace(key, index);
  return index;
}

uint32_t GlyphStore::sprite(Sprite sprite, uint8_t cellSpan) {
  const auto value = static_cast<uint32_t>(sprite);
  const uint64_t key = (uint64_t{2} << 40) | (uint64_t{cellSpan} << 32) | value;
  if (auto it = otherIndex_.find(key); it != otherIndex_.end()) return it->second;
  const uint32_t index = add({Source::Sprite, cellSpan, value});
  otherIndex_.emplace(key, index);
  return index;
}

void GlyphStore::forgetLayer(bool color, uint16_t layer) {
  for (GlyphEntry& e : entries_) {
    if (e.state == GlyphState::Resident && e.color == color && e.region.layer == layer) {
      e.state = GlyphState::Missing;
    }
  }
}

void GlyphStore::store(uint32_t index, int32_t width, int32_t height, int32_t left, int32_t top,
                       bool color, const uint8_t* pixels, uint64_t frame) {
  GlyphEntry& e = entries_[index];
  if (width <= 0 || height <= 0) {
    e.state = GlyphState::Empty;
    return;
  }
  GlyphAtlas& atlas = color ? color_ : coverage_;
  if (width + 2 > atlas.layerSize() || height + 2 > atlas.layerSize()) {
    e.state = GlyphState::Failed;
    return;
  }
  std::optional<uint16_t> recycled;
  auto region = atlas.allocate(width, height, frame, recycled);
  if (recycled) forgetLayer(color, *recycled);
  // Every layer holds glyphs of this frame; retried next frame.
  if (!region) return;
  atlas.upload(*region, pixels, width);
  GlyphEntry& stored = entries_[index];
  stored.region = *region;
  stored.left = static_cast<int16_t>(left);
  stored.top = static_cast<int16_t>(top);
  stored.color = color;
  stored.state = GlyphState::Resident;
}

void GlyphStore::resolve(JNIEnv* env, GlyphRasterizerBridge& bridge, uint64_t frame) {
  std::vector<GlyphKey> keys;
  std::vector<uint32_t> textEntries;
  const std::vector<uint32_t> missing = std::move(missing_);
  missing_.clear();
  for (uint32_t index : missing) {
    queued_[index] = false;
    const Origin origin = origins_[index];
    if (origin.source == Source::Text) {
      keys.push_back(textKeys_[origin.value]);
      textEntries.push_back(index);
      continue;
    }
    const SpriteBitmap bitmap =
        origin.source == Source::Procedural
            ? drawCodepoint(origin.value, origin.cellSpan, metrics_)
            : drawSprite(static_cast<Sprite>(origin.value), origin.cellSpan, metrics_);
    store(index, bitmap.width, bitmap.height, bitmap.left, bitmap.top, false,
          bitmap.pixels.data(), frame);
  }
  if (keys.empty()) return;
  std::vector<std::shared_ptr<const GlyphBitmap>> bitmaps;
  bridge.rasterize(env, keys, bitmaps);
  for (size_t i = 0; i < textEntries.size(); ++i) {
    const GlyphBitmap* bitmap = i < bitmaps.size() ? bitmaps[i].get() : nullptr;
    if (bitmap == nullptr) {
      entries_[textEntries[i]].state = GlyphState::Failed;
      continue;
    }
    store(textEntries[i], bitmap->width, bitmap->height, bitmap->left, bitmap->top, bitmap->color,
          bitmap->pixels.data(), frame);
  }
}

std::vector<GlyphKey> GlyphStore::asciiKeys() {
  std::vector<GlyphKey> keys;
  keys.reserve(4 * 94);
  for (uint8_t style = 0; style < 4; ++style) {
    for (char c = 0x21; c < 0x7F; ++c) keys.push_back({std::string(1, c), style, 1});
  }
  return keys;
}

void GlyphStore::releaseTextures(bool contextLost) {
  coverage_.release(contextLost);
  color_.release(contextLost);
  for (GlyphEntry& e : entries_) {
    if (e.state == GlyphState::Resident) e.state = GlyphState::Missing;
  }
}

}  // namespace ghostty_android
