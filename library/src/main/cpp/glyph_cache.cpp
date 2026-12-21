#include "glyph_cache.h"

#include <android/bitmap.h>

#include <algorithm>
#include <cstring>
#include <string_view>

#include "jni_util.h"

namespace ghostty_android {

namespace {

constexpr const char* kGlyphRasterizerClass = "io/github/sagernet/libghostty/GlyphRasterizer";

jmethodID gNewWorker;
jmethodID gRasterize;

void appendUtf16(std::u16string& out, std::string_view utf8) {
  const auto* p = reinterpret_cast<const uint8_t*>(utf8.data());
  const auto* end = p + utf8.size();
  while (p < end) {
    const uint8_t lead = *p;
    uint32_t cp;
    size_t extra;
    uint32_t min;
    if (lead < 0x80) {
      cp = lead;
      extra = 0;
      min = 0;
    } else if ((lead & 0xE0) == 0xC0) {
      cp = lead & 0x1F;
      extra = 1;
      min = 0x80;
    } else if ((lead & 0xF0) == 0xE0) {
      cp = lead & 0x0F;
      extra = 2;
      min = 0x800;
    } else if ((lead & 0xF8) == 0xF0) {
      cp = lead & 0x07;
      extra = 3;
      min = 0x10000;
    } else {
      out.push_back(u'�');
      p++;
      continue;
    }
    bool valid = static_cast<size_t>(end - p) > extra;
    for (size_t i = 1; valid && i <= extra; i++) {
      valid = (p[i] & 0xC0) == 0x80;
      cp = (cp << 6) | (p[i] & 0x3F);
    }
    if (!valid || cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
      out.push_back(u'�');
      p++;
      continue;
    }
    if (cp < 0x10000) {
      out.push_back(static_cast<char16_t>(cp));
    } else {
      cp -= 0x10000;
      out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
      out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
    }
    p += extra + 1;
  }
}

std::shared_ptr<const GlyphBitmap> crop(const uint8_t* slot, uint32_t stride, int32_t width,
                                         int32_t height, int32_t left, int32_t top) {
  auto bitmap = std::make_shared<GlyphBitmap>();
  int32_t minX = width, minY = height, maxX = -1, maxY = -1;
  bool color = false;
  for (int32_t y = 0; y < height; ++y) {
    const uint8_t* row = slot + static_cast<size_t>(y) * stride;
    for (int32_t x = 0; x < width; ++x) {
      const uint8_t* p = row + x * 4;
      const uint8_t a = p[3];
      if (a == 0) continue;
      color |= p[0] != a || p[1] != a || p[2] != a;
      minX = std::min(minX, x);
      maxX = std::max(maxX, x);
      minY = std::min(minY, y);
      maxY = std::max(maxY, y);
    }
  }
  if (maxX < 0) return bitmap;
  bitmap->width = maxX - minX + 1;
  bitmap->height = maxY - minY + 1;
  bitmap->left = left + minX;
  bitmap->top = top + minY;
  bitmap->color = color;
  const size_t bpp = color ? 4 : 1;
  bitmap->pixels.resize(static_cast<size_t>(bitmap->width) * bitmap->height * bpp);
  uint8_t* out = bitmap->pixels.data();
  for (int32_t y = minY; y <= maxY; ++y) {
    const uint8_t* row = slot + static_cast<size_t>(y) * stride + static_cast<size_t>(minX) * 4;
    if (color) {
      std::memcpy(out, row, static_cast<size_t>(bitmap->width) * 4);
      out += static_cast<size_t>(bitmap->width) * 4;
    } else {
      for (int32_t x = 0; x < bitmap->width; ++x) *out++ = row[x * 4 + 3];
    }
  }
  return bitmap;
}

}  // namespace

size_t GlyphKeyHash::operator()(const GlyphKey& key) const {
  return std::hash<std::string>{}(key.text) * 31 + ((size_t{key.style} << 8) | key.cellSpan);
}

size_t GlyphBitmapCache::KeyHash::operator()(const Key& key) const {
  return GlyphKeyHash{}(key.glyph) * 31 + std::hash<int32_t>{}(key.fontKey);
}

GlyphBitmapCache& GlyphBitmapCache::shared() {
  static auto* cache = new GlyphBitmapCache();
  return *cache;
}

std::shared_ptr<const GlyphBitmap> GlyphBitmapCache::find(int32_t fontKey, const GlyphKey& key) {
  MutexLock lock(mutex_);
  auto it = index_.find(Key{fontKey, key});
  if (it == index_.end()) return nullptr;
  entries_.splice(entries_.begin(), entries_, it->second);
  return it->second->bitmap;
}

void GlyphBitmapCache::insert(int32_t fontKey, const GlyphKey& key,
                              std::shared_ptr<const GlyphBitmap> bitmap) {
  const size_t bytes = sizeof(Entry) + key.text.size() + bitmap->pixels.size();
  MutexLock lock(mutex_);
  Key cacheKey{fontKey, key};
  if (auto it = index_.find(cacheKey); it != index_.end()) {
    bytes_ -= it->second->bytes;
    entries_.erase(it->second);
    index_.erase(it);
  }
  entries_.push_front({cacheKey, std::move(bitmap), bytes});
  index_.emplace(std::move(cacheKey), entries_.begin());
  bytes_ += bytes;
  evict(kMaxBytes);
}

void GlyphBitmapCache::trim(size_t maxBytes) {
  MutexLock lock(mutex_);
  evict(maxBytes);
}

void GlyphBitmapCache::evict(size_t maxBytes) {
  while (bytes_ > maxBytes && !entries_.empty()) {
    const Entry& oldest = entries_.back();
    bytes_ -= oldest.bytes;
    index_.erase(oldest.key);
    entries_.pop_back();
  }
}

GlyphRasterizerBridge::GlyphRasterizerBridge(JNIEnv* env, jobject rasterizer, int32_t fontKey,
                                               const CellMetrics& metrics)
    : rasterizer_(env->NewGlobalRef(rasterizer)), fontKey_(fontKey), metrics_(metrics) {
  ScopedLocalRef worker(env, env->CallObjectMethod(rasterizer, gNewWorker));
  worker_ = env->NewGlobalRef(worker.get());
}

GlyphRasterizerBridge::~GlyphRasterizerBridge() {
  JNIEnv* env = currentEnv();
  env->DeleteGlobalRef(rasterizer_);
  env->DeleteGlobalRef(worker_);
  env->DeleteGlobalRef(textArray_);
  env->DeleteGlobalRef(endsArray_);
  env->DeleteGlobalRef(stylesArray_);
  env->DeleteGlobalRef(spansArray_);
}

void GlyphRasterizerBridge::rasterize(JNIEnv* env, std::span<const GlyphKey> keys,
                                      std::vector<std::shared_ptr<const GlyphBitmap>>& out) {
  GlyphBitmapCache& cache = GlyphBitmapCache::shared();
  out.resize(keys.size());
  misses_.clear();
  text_.clear();
  ends_.clear();
  styles_.clear();
  spans_.clear();
  for (size_t i = 0; i < keys.size(); ++i) {
    out[i] = cache.find(fontKey_, keys[i]);
    if (out[i]) continue;
    misses_.push_back(i);
    appendUtf16(text_, keys[i].text);
    ends_.push_back(static_cast<jint>(text_.size()));
    styles_.push_back(static_cast<jbyte>(keys[i].style));
    spans_.push_back(static_cast<jbyte>(keys[i].cellSpan));
  }
  if (misses_.empty() || !env) return;

  const auto textLength = static_cast<jsize>(text_.size());
  if (!textArray_ || env->GetArrayLength(textArray_) < textLength) {
    env->DeleteGlobalRef(textArray_);
    ScopedLocalRef array(env, env->NewCharArray(std::max<jsize>(textLength * 2, 1024)));
    textArray_ = static_cast<jcharArray>(env->NewGlobalRef(array.get()));
  }
  const auto count = static_cast<jsize>(misses_.size());
  if (!endsArray_ || env->GetArrayLength(endsArray_) < count) {
    env->DeleteGlobalRef(endsArray_);
    env->DeleteGlobalRef(stylesArray_);
    env->DeleteGlobalRef(spansArray_);
    const jsize capacity = std::max<jsize>(count * 2, 256);
    ScopedLocalRef ends(env, env->NewIntArray(capacity));
    ScopedLocalRef styles(env, env->NewByteArray(capacity));
    ScopedLocalRef spans(env, env->NewByteArray(capacity));
    endsArray_ = static_cast<jintArray>(env->NewGlobalRef(ends.get()));
    stylesArray_ = static_cast<jbyteArray>(env->NewGlobalRef(styles.get()));
    spansArray_ = static_cast<jbyteArray>(env->NewGlobalRef(spans.get()));
  }
  env->SetCharArrayRegion(textArray_, 0, textLength, reinterpret_cast<const jchar*>(text_.data()));
  env->SetIntArrayRegion(endsArray_, 0, count, ends_.data());
  env->SetByteArrayRegion(stylesArray_, 0, count, styles_.data());
  env->SetByteArrayRegion(spansArray_, 0, count, spans_.data());
  Batch batch{*this, keys, out};
  env->CallVoidMethod(rasterizer_, gRasterize, worker_, textArray_, endsArray_, stylesArray_,
                      spansArray_, count, reinterpret_cast<jlong>(&batch));
  clearException(env, "GlyphRasterizer.onNativeRasterize");
}

jboolean commitGlyphBatch(JNIEnv* env, jclass, jlong context, jobject bitmap, jint from, jint end,
                          jintArray xs, jintArray ys, jintArray widths, jintArray heights,
                          jintArray lefts, jintArray tops) {
  auto& batch = *reinterpret_cast<GlyphRasterizerBridge::Batch*>(context);
  auto& bridge = batch.bridge;
  const jsize count = end - from;
  const auto read = [&](jintArray array, std::vector<jint>& values) {
    values.resize(count);
    env->GetIntArrayRegion(array, 0, count, values.data());
  };
  read(xs, bridge.xs_);
  read(ys, bridge.ys_);
  read(widths, bridge.widths_);
  read(heights, bridge.heights_);
  read(lefts, bridge.lefts_);
  read(tops, bridge.tops_);

  AndroidBitmapInfo info;
  void* pixels = nullptr;
  if (AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS ||
      AndroidBitmap_lockPixels(env, bitmap, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS) {
    return JNI_FALSE;
  }
  GlyphBitmapCache& cache = GlyphBitmapCache::shared();
  for (jsize i = 0; i < count; ++i) {
    std::shared_ptr<const GlyphBitmap> glyph;
    if (bridge.widths_[i] == 0) {
      glyph = std::make_shared<GlyphBitmap>();
    } else {
      const auto* slot = static_cast<const uint8_t*>(pixels) +
                         static_cast<size_t>(bridge.ys_[i]) * info.stride +
                         static_cast<size_t>(bridge.xs_[i]) * 4;
      glyph = crop(slot, info.stride, bridge.widths_[i], bridge.heights_[i],
                   bridge.lefts_[i], bridge.tops_[i]);
    }
    const size_t index = bridge.misses_[from + i];
    cache.insert(bridge.fontKey_, batch.keys[index], glyph);
    batch.out[index] = std::move(glyph);
  }
  AndroidBitmap_unlockPixels(env, bitmap);
  return JNI_TRUE;
}

bool registerGlyphRasterizer(JNIEnv* env) {
  jclass rasterizer = env->FindClass(kGlyphRasterizerClass);
  if (rasterizer == nullptr) return false;
  gNewWorker = env->GetMethodID(rasterizer, "onNativeNewWorker", "()Ljava/lang/Object;");
  gRasterize = env->GetMethodID(rasterizer, "onNativeRasterize", "(Ljava/lang/Object;[C[I[B[BIJ)V");
  env->DeleteLocalRef(rasterizer);
  return gNewWorker != nullptr && gRasterize != nullptr;
}

}
