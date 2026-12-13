#pragma once

#include <jni.h>

#include <cstdint>
#include <list>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "sprite_gen.h"
#include "thread_annotations.h"

namespace ghostty_android {

enum GlyphStyle : uint8_t {
  kGlyphBold = 1 << 0,
  kGlyphItalic = 1 << 1,
  // `text` is a run of 2 to 4 ASCII operator characters, one per cell. The
  // bitmap is the run drawn as one string when the font joins it into a
  // ligature, and empty when it does not.
  kGlyphLigature = 1 << 2,
};

struct GlyphKey {
  // Grapheme cluster, or the ligature run; UTF-8.
  std::string text;
  uint8_t style;
  // Cells the glyph is drawn into: 1, 2 for wide characters, the run length
  // for kGlyphLigature.
  uint8_t cellSpan;

  bool operator==(const GlyphKey&) const = default;
};

struct GlyphKeyHash {
  size_t operator()(const GlyphKey& key) const;
};

// The inked part of a glyph; empty (width or height 0) when nothing is drawn.
struct GlyphBitmap {
  int32_t width;
  int32_t height;
  // Top-left of the bitmap relative to the top-left of the key's first cell;
  // may be negative or extend past the cells.
  int32_t left;
  int32_t top;
  // Premultiplied RGBA when true, coverage bytes otherwise; rows tightly packed.
  bool color;
  std::vector<uint8_t> pixels;
};

// Process-wide bitmaps shared by every renderer, keyed by the font identity of
// a GlyphRasterizer and bounded by bytes, least recently used first out. Any
// thread; its mutex is never held while calling into Java or GL.
class GlyphBitmapCache {
 public:
  static GlyphBitmapCache& shared();

  std::shared_ptr<const GlyphBitmap> find(int64_t fontKey, const GlyphKey& key) EXCLUDES(mutex_);
  void insert(int64_t fontKey, const GlyphKey& key, std::shared_ptr<const GlyphBitmap> bitmap)
      EXCLUDES(mutex_);
  void trim(size_t maxBytes) EXCLUDES(mutex_);

  static constexpr size_t kMaxBytes = 16 * 1024 * 1024;
  static constexpr size_t kTrimmedBytes = 4 * 1024 * 1024;

 private:
  struct Key {
    int64_t fontKey;
    GlyphKey glyph;

    bool operator==(const Key&) const = default;
  };
  struct KeyHash {
    size_t operator()(const Key& key) const;
  };
  struct Entry {
    Key key;
    std::shared_ptr<const GlyphBitmap> bitmap;
    size_t bytes;
  };

  void evict(size_t maxBytes) REQUIRES(mutex_);

  Mutex mutex_;
  std::list<Entry> entries_ GUARDED_BY(mutex_);
  std::unordered_map<Key, std::list<Entry>::iterator, KeyHash> index_ GUARDED_BY(mutex_);
  size_t bytes_ GUARDED_BY(mutex_) = 0;
};

// Native side of one GlyphRasterizer. Created on the main thread, used and
// destroyed on a render thread.
class GlyphRasterizerBridge {
 public:
  GlyphRasterizerBridge(JNIEnv* env, jobject rasterizer);
  ~GlyphRasterizerBridge();
  GlyphRasterizerBridge(const GlyphRasterizerBridge&) = delete;
  GlyphRasterizerBridge& operator=(const GlyphRasterizerBridge&) = delete;

  int64_t fontKey() const { return fontKey_; }
  const CellMetrics& metrics() const { return metrics_; }

  // Fills `out` parallel to `keys` from GlyphBitmapCache, rasterizing all
  // misses with one call into Java and inserting them. A batch larger than the
  // rasterizer's scratch bitmap takes further calls. An entry is null when
  // rasterization failed. No locks may be held by the caller.
  void rasterize(JNIEnv* env, std::span<const GlyphKey> keys,
                 std::vector<std::shared_ptr<const GlyphBitmap>>& out);

 private:
  size_t extract(JNIEnv* env, jobject bitmap, std::span<const GlyphKey> keys, size_t from,
                 std::vector<std::shared_ptr<const GlyphBitmap>>& out);

  jobject rasterizer_ = nullptr;
  jobject worker_ = nullptr;
  jcharArray textArray_ = nullptr;
  jintArray fieldArray_ = nullptr;
  int64_t fontKey_ = 0;
  CellMetrics metrics_{};
  std::u16string text_;
  std::vector<jint> fields_;
  std::vector<size_t> misses_;
};

// Caches the GlyphRasterizer method ids; called from JNI_OnLoad.
bool registerGlyphRasterizer(JNIEnv* env);

}  // namespace ghostty_android
