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
class FrameAccess;

// One per GhosttyTerminalView. Owns a render thread (ALooper + AChoreographer)
// and an EGL context that outlives surfaces. The main-thread setters record
// state for the render thread and return immediately, except setSession,
// setSurface and destroy, which return once the render thread no longer uses
// the previous session or window.
class NativeRenderer final : public FrameListener {
 public:
  static NativeRenderer* create() REQUIRES(uiThread);
  void destroy() REQUIRES(uiThread);

  // nullptr detaches.
  void setSession(NativeSession* session) REQUIRES(uiThread);
  // A null surface detaches the window.
  void setSurface(JNIEnv* env, jobject surface, int32_t widthPx, int32_t heightPx)
      REQUIRES(uiThread);
  // `rasterizer` is a GlyphRasterizer. Ends any pinch preview.
  void setFont(JNIEnv* env, jobject rasterizer) REQUIRES(uiThread);
  // Grid origin inside the surface.
  void setPadding(int32_t leftPx, int32_t topPx) REQUIRES(uiThread);
  void setVisible(bool visible) REQUIRES(uiThread);
  void setFocused(bool focused) REQUIRES(uiThread);
  // Drawn at the cursor; empty clears it. `cursor` counts code points.
  void setPreedit(std::string utf8, int32_t cursor) REQUIRES(uiThread);
  // Moves the whole grid up by `px` (IME animation follow).
  void setViewportShift(int32_t px) REQUIRES(uiThread);

  // Smooth scrolling; positive deltas move content up (towards newer output).
  void scrollBy(float deltaPx) REQUIRES(uiThread);
  void fling(float velocityPxPerSecond) REQUIRES(uiThread);
  // Finger lifted without fling: settle to a row boundary.
  void releaseScroll() REQUIRES(uiThread);
  // Touch down: stop any fling or settle animation where it is.
  void stopScroll() REQUIRES(uiThread);
  // Whole pixels the grid is currently drawn shifted up by, in [0, cellHeight);
  // lock-free.
  float scrollOffsetPx() const { return publishedScrollOffset_.load(std::memory_order_relaxed); }

  // Live pinch preview scale around the grid's top-left; 1 ends the preview.
  void setPinchScale(float scale) REQUIRES(uiThread);
  void setFrameRatePolicy(bool interacting, float maxFrameRate) REQUIRES(uiThread);
  // Any thread.
  void requestFrame();

  void onTerminalChanged() override;

  // Any thread.
  static void trimMemory(int32_t level);

 private:
  enum class ScrollEventKind : uint8_t { Drag, Fling, Release, Stop };
  struct ScrollEvent {
    ScrollEventKind kind;
    float value;
  };

  // Written by the main thread under stateMutex_, applied by the render thread.
  struct Pending {
    NativeSession* session = nullptr;
    // An acquired reference, consumed by the render thread.
    ANativeWindow* window = nullptr;
    bool windowChanged = false;
    int32_t surfaceWidth = 0;
    int32_t surfaceHeight = 0;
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
    std::vector<ScrollEvent> scrollEvents;
    bool trim = false;
    bool stopping = false;
    // Incremented by each change the main thread waits for.
    uint64_t serial = 0;
    // Set whenever anything above changed.
    bool changed = false;
  };

  // Cached instances of one row, positioned relative to the row.
  struct CachedGlyph {
    int16_t col;
    // Columns covered by the glyph's cell box (ligature runs cover several).
    uint8_t span;
    // For a ligature run: the run length; 0 otherwise.
    uint8_t ligature;
    uint32_t glyph;
    // For a ligature run: index of its per-column glyphs in CachedRow::fallbacks.
    uint32_t fallback;
    uint32_t color;
  };
  struct CachedBackground {
    int16_t col;
    int16_t span;
    uint32_t color;
  };
  struct CachedRow {
    uint64_t contentHash = 0;
    uint64_t decorationHash = 0;
    uint32_t epoch = 0;
    bool reusableByHash = false;
    std::vector<CachedBackground> backgrounds;
    std::vector<CachedGlyph> glyphs;
    std::vector<CachedGlyph> fallbacks;
    // Decorations (underline, strikethrough, overline) drawn after the glyphs.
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
    uint32_t color = 0;
    uint32_t textColor = 0;
  };
  // Everything the drawn frame depends on besides the render state rows.
  struct FrameKey {
    int32_t surfaceWidth, surfaceHeight, originX, originY, scrollOffset;
    float scale;
    uint64_t overlayHash;
    uint64_t imagesHash;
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
  void applyPending() REQUIRES(renderThread_) EXCLUDES(stateMutex_);
  void applyScrollEvent(const ScrollEvent& event) REQUIRES(renderThread_);
  void setWindow(ANativeWindow* window) REQUIRES(renderThread_);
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

  float takeScrollDelta(int64_t nowNs) REQUIRES(renderThread_);
  void applyScroll(FrameAccess& access, float deltaPx) REQUIRES(renderThread_);
  void cancelScrollAnimation() REQUIRES(renderThread_);
  bool scrollAnimating() const REQUIRES(renderThread_);
  bool evaluateHolds(FrameAccess& access, int64_t nowNs) REQUIRES(renderThread_);

  void buildRows(GhosttyRenderState state, GhosttyRenderStateDirty dirty) REQUIRES(renderThread_);
  void buildRow(CachedRow& row, int32_t viewportY,
                std::optional<std::pair<uint16_t, uint16_t>> selection) REQUIRES(renderThread_);
  void assemble(bool blinkVisible) REQUIRES(renderThread_);
  void layoutPreedit() REQUIRES(renderThread_);
  void markGlyphs() REQUIRES(renderThread_);
  void emitRow(const CachedRow& row, int32_t viewportY) REQUIRES(renderThread_);
  void emitGlyph(const CachedGlyph& glyph, int32_t viewportY, uint32_t color)
      REQUIRES(renderThread_);
  void emitInstance(const GlyphEntry& entry, int32_t col, int32_t row, int32_t offsetX,
                    int32_t atlasOffsetX, int32_t width, uint32_t color) REQUIRES(renderThread_);
  struct CursorDraw {
    // A filled block: a background under the text, which takes cursor_.textColor.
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
  NativeSession* uiSession_ GUARDED_BY(uiThread) = nullptr;

  std::atomic<bool> terminalChanged_{false};
  std::atomic<bool> frameRequested_{false};
  std::atomic<float> publishedScrollOffset_{0};

  // Render thread state.
  NativeSession* session_ GUARDED_BY(renderThread_) = nullptr;
  bool sessionPrepared_ GUARDED_BY(renderThread_) = false;
  ANativeWindow* window_ GUARDED_BY(renderThread_) = nullptr;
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
  // Without AChoreographer: CLOCK_MONOTONIC time the emulated vsync is due.
  int64_t fallbackFrameDueNs_ GUARDED_BY(renderThread_) = 0;
  int64_t lastFrameNs_ GUARDED_BY(renderThread_) = 0;
  // A frame must be drawn even if the terminal did not change.
  bool needsDraw_ GUARDED_BY(renderThread_) = true;
  bool hasPresented_ GUARDED_BY(renderThread_) = false;
  std::optional<FrameKey> presentedKey_ GUARDED_BY(renderThread_);
  uint64_t frame_ GUARDED_BY(renderThread_) = 0;

  // Smooth scrolling.
  float scrollOffset_ GUARDED_BY(renderThread_) = 0;
  float dragDelta_ GUARDED_BY(renderThread_) = 0;
  float flingVelocity_ GUARDED_BY(renderThread_) = 0;
  int64_t flingLastNs_ GUARDED_BY(renderThread_) = 0;
  bool settling_ GUARDED_BY(renderThread_) = false;
  bool settlePending_ GUARDED_BY(renderThread_) = false;
  int64_t settleStartNs_ GUARDED_BY(renderThread_) = 0;
  float settleDistance_ GUARDED_BY(renderThread_) = 0;
  float settleApplied_ GUARDED_BY(renderThread_) = 0;
  struct ViewportEpoch {
    GhosttyTerminalScreen screen;
    uint64_t offset;
    uint64_t jumpGeneration;
    uint16_t columns;
    uint16_t rows;
    int32_t cellHeight;
    bool operator==(const ViewportEpoch&) const = default;
  };
  std::optional<ViewportEpoch> viewportEpoch_ GUARDED_BY(renderThread_);

  // Frame holds.
  int64_t promptHoldStartNs_ GUARDED_BY(renderThread_) = 0;
  int64_t promptGraceStartNs_ GUARDED_BY(renderThread_) = 0;
  uint64_t promptGeneration_ GUARDED_BY(renderThread_) = 0;
  int64_t holdDeadlineNs_ GUARDED_BY(renderThread_) = 0;
  std::optional<int64_t> animationDueNs_ GUARDED_BY(renderThread_);

  // Cursor blink: visible during the first half of each period since this time.
  int64_t blinkEpochNs_ GUARDED_BY(renderThread_) = 0;
  bool cursorBlinks_ GUARDED_BY(renderThread_) = false;
  bool presentedBlinkVisible_ GUARDED_BY(renderThread_) = true;

  // Frame content.
  GlyphStore glyphs_ GUARDED_BY(renderThread_);
  GlPipeline pipeline_ GUARDED_BY(renderThread_);
  KittyTextures kitty_ GUARDED_BY(renderThread_);
  FrameBatches batches_ GUARDED_BY(renderThread_);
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
  // Scratch for building rows.
  std::vector<uint32_t> codepoints_ GUARDED_BY(renderThread_);
  std::vector<uint8_t> utf8_ GUARDED_BY(renderThread_);
};

}  // namespace ghostty_android
