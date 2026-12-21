#pragma once

#include <EGL/egl.h>
#include <android/choreographer.h>
#include <android/looper.h>
#include <android/native_window.h>
#include <jni.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "gl_pipeline.h"
#include "glyph_atlas.h"
#include "glyph_cache.h"
#include "kitty_textures.h"
#include "render_bridge.h"
#include "thread_annotations.h"

namespace ghostty_android {

class NativeSession;

struct NativeWindowDeleter {
  void operator()(ANativeWindow* window) const { ANativeWindow_release(window); }
};
using UniqueNativeWindow = std::unique_ptr<ANativeWindow, NativeWindowDeleter>;

class NativeRenderer final {
 public:
  static NativeRenderer* create() REQUIRES(uiThread);
  void destroy() REQUIRES(uiThread);

  void setSession(std::shared_ptr<NativeSession> session) REQUIRES(uiThread);
  void setSurface(JNIEnv* env, jobject surface) REQUIRES(uiThread);
  void setFont(std::unique_ptr<GlyphRasterizerBridge> font, int32_t leftPx, int32_t topPx,
               float pinchScale) REQUIRES(uiThread);
  void setPadding(int32_t leftPx, int32_t topPx) REQUIRES(uiThread);
  void setVisible(bool visible) REQUIRES(uiThread);
  void setFocused(bool focused) REQUIRES(uiThread);
  void setPreedit(std::string utf8, int32_t cursor) REQUIRES(uiThread);
  void setViewportShift(int32_t px) REQUIRES(uiThread);

  void scrollBy(float deltaPx) REQUIRES(uiThread);
  void fling(float velocityPxPerSecond) REQUIRES(uiThread);
  void releaseScroll() REQUIRES(uiThread);
  void stopScroll() REQUIRES(uiThread);
  uint64_t scrollState() const { return publishedScrollState_.load(std::memory_order_relaxed); }

  void setPinchScale(float scale) REQUIRES(uiThread);
  void setFrameRatePolicy(bool interacting, float maxFrameRate) REQUIRES(uiThread);
  void requestFrame();

  static void trimMemory(int32_t level);

 private:
  struct Pending {
    std::optional<std::shared_ptr<NativeSession>> session;
    std::optional<UniqueNativeWindow> window;
    std::unique_ptr<GlyphRasterizerBridge> font;
    int32_t paddingLeft = 0;
    int32_t paddingTop = 0;
    bool visible = true;
    bool focused = false;
    std::string preedit;
    int32_t preeditCursor = 0;
    int32_t viewportShift = 0;
    float pinchScale = 1.0f;
    bool interacting = false;
    float maxFrameRate = 120.0f;
    std::vector<ViewportScroller::Event> scrollEvents;
    bool trim = false;
    bool stopping = false;
    uint64_t serial = 0;
    bool changed = false;
  };

  struct CachedGlyph {
    int16_t col;
    uint8_t span;
    uint8_t ligature;
    uint32_t glyph;
    uint32_t fallback;
    PremulRgba8 color;
  };
  struct GlyphDraw {
    uint32_t index;
    int16_t col;
    int16_t row;
    PremulRgba8 color;
    uint8_t slice;
    uint8_t slices;
  };
  struct CachedBackground {
    int16_t col;
    int16_t span;
    PremulRgba8 color;
  };
  struct CachedRow {
    uint64_t contentHash = 0;
    uint64_t decorationHash = 0;
    uint32_t epoch = 0;
    bool reusableByHash = false;
    std::vector<CachedBackground> backgrounds;
    std::vector<CachedGlyph> glyphs;
    std::vector<CachedGlyph> fallbacks;
    std::vector<CachedGlyph> decorations;
  };
  struct RowIdHash {
    size_t operator()(const GhosttyRenderStateRowId& id) const {
      return static_cast<size_t>(id.bits[0] * 0x9E3779B97F4A7C15ull ^ id.bits[1]);
    }
  };
  struct RowIdEqual {
    bool operator()(const GhosttyRenderStateRowId& a, const GhosttyRenderStateRowId& b) const {
      return a.bits[0] == b.bits[0] && a.bits[1] == b.bits[1];
    }
  };
  struct FrameRow {
    int32_t viewportY;
    const CachedRow* row;
  };
  struct CursorState {
    bool present = false;
    uint16_t col = 0;
    uint16_t row = 0;
    uint8_t span = 1;
    bool passwordInput = false;
    bool visible = false;
    bool blinking = false;
    GhosttyCursorStyle style = GHOSTTY_CURSOR_STYLE_BLOCK;
    PremulRgba8 color{};
    PremulRgba8 textColor{};
  };
  struct FrameKey {
    int32_t surfaceWidth, surfaceHeight, originX, originY, scrollOffset;
    float scale;
    uint64_t overlayHash;
    uint64_t imagesRevision;
    bool operator==(const FrameKey&) const = default;
  };
  struct PreeditCell {
    int16_t col;
    int16_t row;
    uint8_t width;
    uint32_t glyph;
  };

  NativeRenderer() = default;
  ~NativeRenderer();

  void renderLoop();
  bool initEgl() REQUIRES(renderThread_);
  void releaseEgl() REQUIRES(renderThread_);
  void handleContextLost() REQUIRES(renderThread_);
  bool makeCurrent() REQUIRES(renderThread_);
  void submitScroll(ViewportScroller::Event event) REQUIRES(uiThread) EXCLUDES(stateMutex_);
  void publishScrollState() REQUIRES(renderThread_) EXCLUDES(stateMutex_);
  void applyPending() REQUIRES(renderThread_) EXCLUDES(stateMutex_);
  void setWindow(UniqueNativeWindow window) REQUIRES(renderThread_);
  void setFontBridge(std::unique_ptr<GlyphRasterizerBridge> font) REQUIRES(renderThread_);
  void trim() REQUIRES(renderThread_);
  void wake();

  bool canRender() const REQUIRES(renderThread_);
  bool wantsFrame(int64_t nowNs) const REQUIRES(renderThread_);
  int32_t pollTimeoutMs(int64_t nowNs) const REQUIRES(renderThread_);
  void scheduleFrame(int64_t nowNs) REQUIRES(renderThread_);
  static void onFrameCallback64(int64_t frameTimeNanos, void* data);
  static void onFrameCallback(long frameTimeNanos, void* data);
  void onVsync(int64_t frameTimeNs) REQUIRES(renderThread_);
  void renderFrame(int64_t nowNs) REQUIRES(renderThread_);
  void updateFrameRate() REQUIRES(renderThread_);

  void buildRows(GhosttyRenderState state, GhosttyRenderStateDirty dirty) REQUIRES(renderThread_);
  void buildRow(CachedRow& row, int32_t viewportY,
                std::optional<std::pair<uint16_t, uint16_t>> selection) REQUIRES(renderThread_);
  void assemble(bool blinkVisible) REQUIRES(renderThread_);
  void layoutPreedit() REQUIRES(renderThread_);
  void markGlyphs() REQUIRES(renderThread_);
  void emitRow(const CachedRow& row, int32_t viewportY) REQUIRES(renderThread_);
  void queueGlyph(uint32_t index, int16_t col, int16_t row, PremulRgba8 color,
                  uint8_t slice = 0, uint8_t slices = 1) REQUIRES(renderThread_);
  void drawGlyphs(const FrameGeometry& geometry, AtlasFormat format,
                  std::span<const GlyphDraw> draws) REQUIRES(renderThread_);
  struct CursorDraw {
    bool block = false;
    std::optional<Sprite> sprite;
  };
  CursorDraw cursorDraw(bool blinkVisible) const REQUIRES(renderThread_);
  bool cursorBlinkVisible(int64_t nowNs) const REQUIRES(renderThread_);
  bool hiddenByPreedit(int32_t col, int32_t row) const REQUIRES(renderThread_);
  uint64_t overlayHash(bool blinkVisible) const REQUIRES(renderThread_);

  ThreadRole renderThread_;
  std::thread thread_;
  ALooper* looper_ = nullptr;

  Mutex stateMutex_;
  std::condition_variable_any stateChanged_;
  Pending pending_ GUARDED_BY(stateMutex_);
  uint64_t appliedSerial_ GUARDED_BY(stateMutex_) = 0;
  bool started_ GUARDED_BY(stateMutex_) = false;
  std::shared_ptr<NativeSession> uiSession_ GUARDED_BY(uiThread);
  ANativeWindow* uiWindow_ GUARDED_BY(uiThread) = nullptr;

  std::shared_ptr<FrameSignal> frameSignal_;
  std::atomic<bool> frameRequested_{false};
  std::atomic<uint64_t> publishedScrollState_{0};
  uint64_t publishedRowOffset_ GUARDED_BY(renderThread_) = 0;

  std::shared_ptr<NativeSession> session_ GUARDED_BY(renderThread_);
  UniqueNativeWindow window_ GUARDED_BY(renderThread_);
  int32_t surfaceWidth_ GUARDED_BY(renderThread_) = 0;
  int32_t surfaceHeight_ GUARDED_BY(renderThread_) = 0;
  std::unique_ptr<GlyphRasterizerBridge> font_ GUARDED_BY(renderThread_);
  int32_t paddingLeft_ GUARDED_BY(renderThread_) = 0;
  int32_t paddingTop_ GUARDED_BY(renderThread_) = 0;
  bool visible_ GUARDED_BY(renderThread_) = true;
  bool focused_ GUARDED_BY(renderThread_) = false;
  std::string preedit_ GUARDED_BY(renderThread_);
  int32_t preeditCursor_ GUARDED_BY(renderThread_) = 0;
  int32_t viewportShift_ GUARDED_BY(renderThread_) = 0;
  float pinchScale_ GUARDED_BY(renderThread_) = 1.0f;
  bool interacting_ GUARDED_BY(renderThread_) = false;
  float maxFrameRate_ GUARDED_BY(renderThread_) = 120.0f;
  float appliedFrameRate_ GUARDED_BY(renderThread_) = 0.0f;
  bool stopping_ GUARDED_BY(renderThread_) = false;

  EGLDisplay display_ GUARDED_BY(renderThread_) = EGL_NO_DISPLAY;
  EGLConfig config_ GUARDED_BY(renderThread_) = nullptr;
  EGLContext context_ GUARDED_BY(renderThread_) = EGL_NO_CONTEXT;
  EGLSurface pbuffer_ GUARDED_BY(renderThread_) = EGL_NO_SURFACE;
  EGLSurface surface_ GUARDED_BY(renderThread_) = EGL_NO_SURFACE;
  bool glReady_ GUARDED_BY(renderThread_) = false;

  AChoreographer* choreographer_ GUARDED_BY(renderThread_) = nullptr;
  bool frameCallbackPending_ GUARDED_BY(renderThread_) = false;
  int64_t fallbackFrameDueNs_ GUARDED_BY(renderThread_) = 0;
  int64_t lastFrameNs_ GUARDED_BY(renderThread_) = 0;
  bool needsDraw_ GUARDED_BY(renderThread_) = true;
  bool hasPresented_ GUARDED_BY(renderThread_) = false;
  std::optional<FrameKey> presentedKey_ GUARDED_BY(renderThread_);
  uint64_t atlasEpoch_ GUARDED_BY(renderThread_) = 0;

  ViewportScroller scroller_ GUARDED_BY(renderThread_);
  std::optional<int64_t> holdDeadlineNs_ GUARDED_BY(renderThread_);
  std::optional<int64_t> animationDueNs_ GUARDED_BY(renderThread_);

  int64_t blinkEpochNs_ GUARDED_BY(renderThread_) = 0;
  bool cursorBlinks_ GUARDED_BY(renderThread_) = false;
  bool presentedBlinkVisible_ GUARDED_BY(renderThread_) = true;

  GlyphStore glyphs_ GUARDED_BY(renderThread_);
  GlPipeline pipeline_ GUARDED_BY(renderThread_);
  KittyTextures kitty_ GUARDED_BY(renderThread_);
  std::vector<KittyImageRequest> kittyRequests_ GUARDED_BY(renderThread_);
  KittyPixelBatch kittyBatch_ GUARDED_BY(renderThread_);
  std::vector<CellBgInstance> backgrounds_ GUARDED_BY(renderThread_);
  std::vector<GlyphDraw> coverageDraws_ GUARDED_BY(renderThread_);
  std::vector<GlyphDraw> colorDraws_ GUARDED_BY(renderThread_);
  std::vector<GlyphInstance> glyphBatch_ GUARDED_BY(renderThread_);
  GhosttyRenderStateRowIterator rowIterator_ GUARDED_BY(renderThread_) = nullptr;
  GhosttyRenderStateRowCells rowCells_ GUARDED_BY(renderThread_) = nullptr;
  std::unordered_map<GhosttyRenderStateRowId, CachedRow, RowIdHash, RowIdEqual> rowCache_
      GUARDED_BY(renderThread_);
  std::unordered_map<GhosttyRenderStateRowId, CachedRow, RowIdHash, RowIdEqual> nextRowCache_
      GUARDED_BY(renderThread_);
  std::vector<FrameRow> frameRows_ GUARDED_BY(renderThread_);
  std::vector<SearchHighlight> highlights_ GUARDED_BY(renderThread_);
  SelectionColors selectionColors_ GUARDED_BY(renderThread_);
  GhosttyRenderStateColors colors_ GUARDED_BY(renderThread_){};
  uint32_t cacheEpoch_ GUARDED_BY(renderThread_) = 1;
  uint64_t colorsHash_ GUARDED_BY(renderThread_) = 0;
  CursorState cursor_ GUARDED_BY(renderThread_);
  bool blockCursor_ GUARDED_BY(renderThread_) = false;
  uint16_t columns_ GUARDED_BY(renderThread_) = 0;
  uint16_t rows_ GUARDED_BY(renderThread_) = 0;
  std::vector<PreeditCell> preeditCells_ GUARDED_BY(renderThread_);
  std::optional<std::pair<int16_t, int16_t>> preeditCaret_ GUARDED_BY(renderThread_);
  std::vector<uint8_t> utf8_ GUARDED_BY(renderThread_);
};

}
