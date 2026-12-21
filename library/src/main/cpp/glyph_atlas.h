#pragma once

#include <GLES3/gl3.h>
#include <jni.h>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <unordered_map>
#include <variant>
#include <vector>

#include "glyph_cache.h"
#include "sprite_gen.h"

namespace ghostty_android {

enum class AtlasFormat : uint8_t {
  // GL_R8 coverage.
  Coverage,
  // GL_RGBA8, premultiplied alpha.
  Color,
};

struct AtlasRegion {
  uint16_t layer;
  uint16_t x;
  uint16_t y;
  uint16_t width;
  uint16_t height;
};

// GL_TEXTURE_2D_ARRAY of square layers packed with shelves and a 1 px
// transparent gutter. Grows by doubling its layer count up to maxLayers, then
// recycles the least recently used layer. Render thread with the context
// current.
class GlyphAtlas {
 public:
  GlyphAtlas(AtlasFormat format, int32_t layerSize, int32_t maxLayers);
  GlyphAtlas(const GlyphAtlas&) = delete;
  GlyphAtlas& operator=(const GlyphAtlas&) = delete;

  // Never recycles a layer used in `epoch`. A recycled layer is reported in
  // `recycled` so the regions on it can be forgotten.
  std::optional<AtlasRegion> allocate(int32_t width, int32_t height, uint64_t epoch,
                                      std::optional<uint16_t>& recycled);
  // `pixels` has width * height texels of the region, `rowLengthPx` texels per row.
  void upload(const AtlasRegion& region, const uint8_t* pixels, int32_t rowLengthPx);
  void markUsed(uint16_t layer, uint64_t epoch) { layers_[layer].lastUsed = epoch; }

  GLuint texture() const { return texture_; }
  int32_t layerSize() const { return layerSize_; }
  // Drops the texture and every region; the GL objects are already gone when
  // `contextLost`.
  void release(bool contextLost);

 private:
  struct Shelf {
    int32_t y;
    int32_t height;
    int32_t x;
  };
  struct Layer {
    std::vector<Shelf> shelves;
    int32_t top = 0;
    uint64_t lastUsed = 0;
  };

  std::optional<AtlasRegion> place(uint16_t layer, int32_t width, int32_t height);
  bool grow();

  AtlasFormat format_;
  int32_t layerSize_;
  int32_t maxLayers_;
  int32_t capacity_ = 0;
  GLuint texture_ = 0;
  std::vector<Layer> layers_;
  std::vector<uint8_t> scratch_;
};

enum class GlyphState : uint8_t {
  Missing,
  // Nothing to draw.
  Empty,
  Resident,
  // Rasterization failed; not retried until the font changes.
  Failed,
};

struct GlyphEntry {
  AtlasRegion region;
  // Bitmap top-left relative to the top-left of the glyph's first cell.
  int16_t left;
  int16_t top;
  bool color;
  GlyphState state;
};

// The glyphs of one font as atlas regions, addressed by stable indices that
// row caches keep across frames. Render thread with the context current.
class GlyphStore {
 public:
  GlyphStore();

  // Forgets every glyph; call when the font changes.
  void reset(const CellMetrics& metrics);
  const CellMetrics& metrics() const { return metrics_; }

  uint32_t text(const GlyphKey& key);
  uint32_t procedural(uint32_t codepoint, uint8_t cellSpan);
  uint32_t sprite(Sprite sprite, uint8_t cellSpan);

  const GlyphEntry& entry(uint32_t index) const { return entries_[index]; }

  void use(uint32_t index, uint64_t epoch) {
    GlyphEntry& e = entries_[index];
    if (e.state == GlyphState::Resident) {
      (e.color ? color_ : coverage_).markUsed(e.region.layer, epoch);
    } else if (e.state == GlyphState::Missing && !queued_[index]) {
      queued_[index] = true;
      missing_.push_back(index);
    }
  }
  bool hasMissing() const { return !missing_.empty(); }
  void resolve(JNIEnv* env, GlyphRasterizerBridge& bridge, uint64_t epoch);

  void finishFrame() { deferred_.clear(); }

  // Text keys of all printable ASCII in the four styles, for warming up.
  static std::vector<GlyphKey> asciiKeys();

  const GlyphAtlas& coverage() const { return coverage_; }
  const GlyphAtlas& color() const { return color_; }
  // Drops the atlases; glyphs become missing and are uploaded again on use.
  void releaseTextures(bool contextLost);

 private:
  struct TextOrigin {
    uint32_t keyIndex;
  };
  struct ProceduralOrigin {
    uint32_t codepoint;
    uint8_t cellSpan;
    bool operator==(const ProceduralOrigin&) const = default;
  };
  struct ProceduralHash {
    size_t operator()(const ProceduralOrigin& key) const {
      return std::hash<uint32_t>{}(key.codepoint) * 31 + key.cellSpan;
    }
  };
  struct SpriteOrigin {
    Sprite sprite;
    uint8_t cellSpan;
  };
  using Origin = std::variant<TextOrigin, ProceduralOrigin, SpriteOrigin>;

  uint32_t add(Origin origin);
  bool store(uint32_t index, int32_t width, int32_t height, int32_t left, int32_t top, bool color,
             const uint8_t* pixels, uint64_t epoch);
  void forgetLayer(bool color, uint16_t layer);

  CellMetrics metrics_{};
  GlyphAtlas coverage_;
  GlyphAtlas color_;
  std::vector<GlyphEntry> entries_;
  std::vector<Origin> origins_;
  std::vector<bool> queued_;
  std::vector<GlyphKey> textKeys_;
  std::unordered_map<GlyphKey, uint32_t, GlyphKeyHash> textIndex_;
  std::unordered_map<ProceduralOrigin, uint32_t, ProceduralHash> proceduralIndex_;
  std::array<std::array<std::optional<uint32_t>, 2>, kSpriteCount> spriteIndex_{};
  std::vector<uint32_t> missing_;
  std::unordered_map<uint32_t, std::shared_ptr<const GlyphBitmap>> deferred_;
};

}  // namespace ghostty_android
