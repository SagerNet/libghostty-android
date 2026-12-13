#include "glyph_cache.h"

#include <android/bitmap.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <string_view>

#include "jni_util.h"

namespace ghostty_android {

namespace {

constexpr const char* kGlyphRasterizerClass = "io/github/sagernet/libghostty/GlyphRasterizer";

// Mirrors the KEY_* layout of GlyphRasterizer.onNativeRasterize.
enum KeyField : size_t {
  kKeyStart,
  kKeyEnd,
  kKeyStyle,
  kKeyCellSpan,
  kKeyX,
  kKeyY,
  kKeyWidth,
  kKeyHeight,
  kKeyLeft,
  kKeyTop,
  kKeyStride,
};

// Mirrors GlyphRasterizer.onNativeMetrics.
enum MetricsField : size_t {
  kMetricsFontKey,
  kMetricsCellWidth,
  kMetricsCellHeight,
  kMetricsBaseline,
  kMetricsUnderlinePosition,
  kMetricsUnderlineThickness,
  kMetricsStrikethroughPosition,
  kMetricsStrikethroughThickness,
  kMetricsCapHeight,
  kMetricsCount,
};

jmethodID gMetrics;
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

// `slot` is the top-left of the scratch region a key was drawn into. A
// ligature's run is compared with its characters drawn one by one to the
// right of it.
std::shared_ptr<const GlyphBitmap> crop(const uint8_t* slot, uint32_t stride, const jint* fields) {
  const int32_t width = fields[kKeyWidth];
  const int32_t height = fields[kKeyHeight];
  auto bitmap = std::make_shared<GlyphBitmap>();
  if (fields[kKeyStyle] & kGlyphLigature) {
    bool joined = false;
    for (int32_t y = 0; y < height && !joined; ++y) {
      const uint8_t* row = slot + static_cast<size_t>(y) * stride;
      joined = std::memcmp(row, row + static_cast<size_t>(width) * 4, static_cast<size_t>(width) * 4) != 0;
    }
    if (!joined) return bitmap;
  }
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
  bitmap->left = fields[kKeyLeft] + minX;
  bitmap->top = fields[kKeyTop] + minY;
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
  return GlyphKeyHash{}(key.glyph) * 31 + std::hash<int64_t>{}(key.fontKey);
}

GlyphBitmapCache& GlyphBitmapCache::shared() {
  static auto* cache = new GlyphBitmapCache();
  return *cache;
}

std::shared_ptr<const GlyphBitmap> GlyphBitmapCache::find(int64_t fontKey, const GlyphKey& key) {
  MutexLock lock(mutex_);
  auto it = index_.find(Key{fontKey, key});
  if (it == index_.end()) return nullptr;
  entries_.splice(entries_.begin(), entries_, it->second);
  return it->second->bitmap;
}

void GlyphBitmapCache::insert(int64_t fontKey, const GlyphKey& key,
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

GlyphRasterizerBridge::GlyphRasterizerBridge(JNIEnv* env, jobject rasterizer)
    : rasterizer_(env->NewGlobalRef(rasterizer)) {
  ScopedLocalRef metrics(env, env->CallObjectMethod(rasterizer, gMetrics));
  jint values[kMetricsCount];
  env->GetIntArrayRegion(static_cast<jintArray>(metrics.get()), 0, kMetricsCount, values);
  fontKey_ = values[kMetricsFontKey];
  metrics_.cellWidth = values[kMetricsCellWidth];
  metrics_.cellHeight = values[kMetricsCellHeight];
  metrics_.baseline = values[kMetricsBaseline];
  metrics_.underlinePosition = values[kMetricsUnderlinePosition];
  metrics_.underlineThickness = values[kMetricsUnderlineThickness];
  metrics_.strikethroughPosition = values[kMetricsStrikethroughPosition];
  metrics_.strikethroughThickness = values[kMetricsStrikethroughThickness];
  metrics_.overlinePosition = 0;
  metrics_.overlineThickness = metrics_.underlineThickness;
  metrics_.boxThickness = metrics_.underlineThickness;
  metrics_.cursorThickness = 1;
  metrics_.cursorHeight = metrics_.cellHeight;
  metrics_.capHeight = std::bit_cast<float>(values[kMetricsCapHeight]);
  ScopedLocalRef worker(env, env->CallObjectMethod(rasterizer, gNewWorker));
  worker_ = env->NewGlobalRef(worker.get());
}

GlyphRasterizerBridge::~GlyphRasterizerBridge() {
  JNIEnv* env = currentEnv();
  env->DeleteGlobalRef(rasterizer_);
  env->DeleteGlobalRef(worker_);
  if (textArray_ != nullptr) env->DeleteGlobalRef(textArray_);
  if (fieldArray_ != nullptr) env->DeleteGlobalRef(fieldArray_);
}

void GlyphRasterizerBridge::rasterize(JNIEnv* env, std::span<const GlyphKey> keys,
                                      std::vector<std::shared_ptr<const GlyphBitmap>>& out) {
  GlyphBitmapCache& cache = GlyphBitmapCache::shared();
  out.assign(keys.size(), nullptr);
  misses_.clear();
  text_.clear();
  fields_.clear();
  for (size_t i = 0; i < keys.size(); ++i) {
    out[i] = cache.find(fontKey_, keys[i]);
    if (out[i] != nullptr) continue;
    misses_.push_back(i);
    const auto start = static_cast<jint>(text_.size());
    appendUtf16(text_, keys[i].text);
    fields_.insert(fields_.end(), {start, static_cast<jint>(text_.size()), keys[i].style,
                                   keys[i].cellSpan, 0, 0, 0, 0, 0, 0});
  }
  if (misses_.empty()) return;

  const auto textLength = static_cast<jsize>(text_.size());
  if (textArray_ == nullptr || env->GetArrayLength(textArray_) < textLength) {
    if (textArray_ != nullptr) env->DeleteGlobalRef(textArray_);
    ScopedLocalRef array(env, env->NewCharArray(std::max<jsize>(textLength * 2, 1024)));
    textArray_ = static_cast<jcharArray>(env->NewGlobalRef(array.get()));
  }
  const auto fieldCount = static_cast<jsize>(fields_.size());
  if (fieldArray_ == nullptr || env->GetArrayLength(fieldArray_) < fieldCount) {
    if (fieldArray_ != nullptr) env->DeleteGlobalRef(fieldArray_);
    ScopedLocalRef array(env, env->NewIntArray(std::max<jsize>(fieldCount * 2, 1024)));
    fieldArray_ = static_cast<jintArray>(env->NewGlobalRef(array.get()));
  }
  env->SetCharArrayRegion(textArray_, 0, textLength, reinterpret_cast<const jchar*>(text_.data()));
  env->SetIntArrayRegion(fieldArray_, 0, fieldCount, fields_.data());

  const size_t count = misses_.size();
  size_t from = 0;
  while (from < count) {
    ScopedLocalRef bitmap(env, env->CallObjectMethod(rasterizer_, gRasterize, worker_, textArray_,
                                                     fieldArray_, static_cast<jint>(from),
                                                     static_cast<jint>(count)));
    if (clearException(env, "GlyphRasterizer.onNativeRasterize")) return;
    env->GetIntArrayRegion(fieldArray_, static_cast<jsize>(from * kKeyStride),
                           static_cast<jsize>((count - from) * kKeyStride),
                           fields_.data() + from * kKeyStride);
    from = extract(env, bitmap.get(), keys, from, out);
  }
}

size_t GlyphRasterizerBridge::extract(JNIEnv* env, jobject bitmap, std::span<const GlyphKey> keys,
                                      size_t from,
                                      std::vector<std::shared_ptr<const GlyphBitmap>>& out) {
  const size_t count = misses_.size();
  AndroidBitmapInfo info;
  void* pixels = nullptr;
  if (AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS ||
      AndroidBitmap_lockPixels(env, bitmap, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS) {
    return count;
  }
  GlyphBitmapCache& cache = GlyphBitmapCache::shared();
  size_t i = from;
  for (; i < count; ++i) {
    const jint* fields = &fields_[i * kKeyStride];
    if (fields[kKeyWidth] < 0) break;
    std::shared_ptr<const GlyphBitmap> glyph;
    if (fields[kKeyWidth] == 0) {
      glyph = std::make_shared<GlyphBitmap>();
    } else {
      const auto* slot = static_cast<const uint8_t*>(pixels) +
                         static_cast<size_t>(fields[kKeyY]) * info.stride +
                         static_cast<size_t>(fields[kKeyX]) * 4;
      glyph = crop(slot, info.stride, fields);
    }
    const GlyphKey& key = keys[misses_[i]];
    cache.insert(fontKey_, key, glyph);
    out[misses_[i]] = std::move(glyph);
  }
  AndroidBitmap_unlockPixels(env, bitmap);
  return i;
}

bool registerGlyphRasterizer(JNIEnv* env) {
  jclass rasterizer = env->FindClass(kGlyphRasterizerClass);
  if (rasterizer == nullptr) return false;
  gMetrics = env->GetMethodID(rasterizer, "onNativeMetrics", "()[I");
  gNewWorker = env->GetMethodID(rasterizer, "onNativeNewWorker", "()Ljava/lang/Object;");
  gRasterize = env->GetMethodID(rasterizer, "onNativeRasterize",
                                "(Ljava/lang/Object;[C[III)Landroid/graphics/Bitmap;");
  env->DeleteLocalRef(rasterizer);
  return gMetrics != nullptr && gNewWorker != nullptr && gRasterize != nullptr;
}

}  // namespace ghostty_android
