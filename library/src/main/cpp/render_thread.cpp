#include "render_thread.h"

#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <android/log.h>
#include <android/native_window_jni.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
#include <utility>

#include "android_compat.h"
#include "jni_util.h"
#include "session_native.h"
#include "sprite_gen.h"

namespace ghostty_android {

namespace {

constexpr int64_t kNsPerMs = 1'000'000;
constexpr int64_t kNsPerSecond = 1'000'000'000;
constexpr int64_t kBlinkIntervalNs = 600 * kNsPerMs;
constexpr int64_t kSyncHoldTimeoutNs = 1000 * kNsPerMs;
constexpr int64_t kPromptHoldTimeoutNs = 500 * kNsPerMs;
constexpr int64_t kPromptInputGraceNs = 50 * kNsPerMs;
constexpr int64_t kSettleDurationNs = 120 * kNsPerMs;
// Frames for terminal output alone are capped at 60 per second.
constexpr int64_t kOutputFrameIntervalNs = 14 * kNsPerMs;
constexpr int64_t kFallbackFrameIntervalNs = 16'666'667;
// Exponential fling decay per second.
constexpr float kFlingDecay = 2.0f;
constexpr float kFaintAlpha = 0.5f;
// Kitty graphics placeholder; covered by its image placement.
constexpr uint32_t kKittyPlaceholder = 0x10EEEE;
constexpr GhosttyColorRgb kSearchBackground{0xFF, 0xE0, 0x82};
constexpr GhosttyColorRgb kSearchSelectedBackground{0xF2, 0xA5, 0x7E};
constexpr GhosttyColorRgb kSearchForeground{0x00, 0x00, 0x00};
constexpr int kTrimMemoryUiHidden = 20;

Mutex gRegistryMutex;
std::vector<NativeRenderer*> gRenderers GUARDED_BY(gRegistryMutex);

int64_t monotonicNs() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * kNsPerSecond + ts.tv_nsec;
}

uint64_t mix(uint64_t hash, uint64_t value) {
  hash ^= value + 0x9E3779B97F4A7C15ull + (hash << 6) + (hash >> 2);
  return hash;
}

uint32_t pack(GhosttyColorRgb c, float alpha = 1.0f) {
  const auto scale = [alpha](uint8_t v) {
    return static_cast<uint32_t>(std::lround(static_cast<float>(v) * alpha));
  };
  const auto a = static_cast<uint32_t>(std::lround(alpha * 255.0f));
  return scale(c.r) | (scale(c.g) << 8) | (scale(c.b) << 16) | (a << 24);
}

GhosttyColorRgb rgb(uint32_t value) {
  return {static_cast<uint8_t>(value >> 16), static_cast<uint8_t>(value >> 8),
          static_cast<uint8_t>(value)};
}

bool operator==(GhosttyColorRgb a, GhosttyColorRgb b) {
  return a.r == b.r && a.g == b.g && a.b == b.b;
}

bool isLigatureOperator(uint32_t cp) {
  switch (cp) {
    case '=': case '!': case '<': case '>': case '-': case '+': case '*':
    case '/': case '&': case '|': case ':': case ';': case '~': case '?':
      return true;
    default:
      return false;
  }
}

void appendUtf8(std::string& out, uint32_t cp) {
  if (cp < 0x80) {
    out.push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

std::vector<uint32_t> decodeUtf8(const std::string& text) {
  std::vector<uint32_t> out;
  for (size_t i = 0; i < text.size();) {
    const auto c = static_cast<uint8_t>(text[i]);
    const size_t length = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    if (i + length > text.size()) break;
    uint32_t cp = length == 1 ? c : c & (0xFF >> (length + 1));
    for (size_t k = 1; k < length; ++k) cp = (cp << 6) | (static_cast<uint8_t>(text[i + k]) & 0x3F);
    out.push_back(cp);
    i += length;
  }
  return out;
}

Sprite underlineSprite(int underline) {
  switch (underline) {
    case GHOSTTY_SGR_UNDERLINE_DOUBLE: return Sprite::UnderlineDouble;
    case GHOSTTY_SGR_UNDERLINE_CURLY: return Sprite::UnderlineCurly;
    case GHOSTTY_SGR_UNDERLINE_DOTTED: return Sprite::UnderlineDotted;
    case GHOSTTY_SGR_UNDERLINE_DASHED: return Sprite::UnderlineDashed;
    default: return Sprite::UnderlineSingle;
  }
}

}  // namespace

NativeRenderer* NativeRenderer::create() {
  auto* renderer = new NativeRenderer();
  renderer->thread_ = std::thread([renderer] { renderer->renderLoop(); });
  renderer->stateMutex_.lock();
  while (!renderer->started_) renderer->stateChanged_.wait(renderer->stateMutex_);
  renderer->stateMutex_.unlock();
  MutexLock lock(gRegistryMutex);
  gRenderers.push_back(renderer);
  return renderer;
}

NativeRenderer::~NativeRenderer() = default;

void NativeRenderer::destroy() {
  {
    MutexLock lock(gRegistryMutex);
    std::erase(gRenderers, this);
  }
  setSession(nullptr);
  {
    MutexLock lock(stateMutex_);
    pending_.stopping = true;
    pending_.changed = true;
  }
  wake();
  thread_.join();
  delete this;
}

void NativeRenderer::wake() { ALooper_wake(looper_); }

void NativeRenderer::setSession(NativeSession* session) {
  if (session == uiSession_) return;
  if (uiSession_ != nullptr) uiSession_->setFrameListener(nullptr);
  uiSession_ = session;
  uint64_t serial;
  {
    MutexLock lock(stateMutex_);
    pending_.session = session;
    pending_.changed = true;
    serial = ++pending_.serial;
  }
  wake();
  stateMutex_.lock();
  while (appliedSerial_ < serial) stateChanged_.wait(stateMutex_);
  stateMutex_.unlock();
  if (session != nullptr) session->setFrameListener(this);
}

void NativeRenderer::setSurface(JNIEnv* env, jobject surface, int32_t widthPx, int32_t heightPx) {
  ANativeWindow* window = surface != nullptr ? ANativeWindow_fromSurface(env, surface) : nullptr;
  uint64_t serial;
  {
    MutexLock lock(stateMutex_);
    if (pending_.window != nullptr) ANativeWindow_release(pending_.window);
    pending_.window = window;
    pending_.windowChanged = true;
    pending_.surfaceWidth = widthPx;
    pending_.surfaceHeight = heightPx;
    pending_.changed = true;
    serial = ++pending_.serial;
  }
  wake();
  stateMutex_.lock();
  while (appliedSerial_ < serial) stateChanged_.wait(stateMutex_);
  stateMutex_.unlock();
}

void NativeRenderer::setFont(JNIEnv* env, jobject rasterizer) {
  auto font = std::make_unique<GlyphRasterizerBridge>(env, rasterizer);
  {
    MutexLock lock(stateMutex_);
    pending_.font = std::move(font);
    pending_.pinchScale = 1.0f;
    pending_.changed = true;
  }
  wake();
}

void NativeRenderer::setPadding(int32_t leftPx, int32_t topPx) {
  {
    MutexLock lock(stateMutex_);
    pending_.paddingLeft = leftPx;
    pending_.paddingTop = topPx;
    pending_.changed = true;
  }
  wake();
}

void NativeRenderer::setVisible(bool visible) {
  {
    MutexLock lock(stateMutex_);
    pending_.visible = visible;
    pending_.changed = true;
  }
  wake();
}

void NativeRenderer::setFocused(bool focused) {
  {
    MutexLock lock(stateMutex_);
    pending_.focused = focused;
    pending_.changed = true;
  }
  wake();
}

void NativeRenderer::setPreedit(std::string utf8, int32_t cursor) {
  {
    MutexLock lock(stateMutex_);
    pending_.preedit = std::move(utf8);
    pending_.preeditCursor = cursor;
    pending_.changed = true;
  }
  wake();
}

void NativeRenderer::setViewportShift(int32_t px) {
  {
    MutexLock lock(stateMutex_);
    pending_.viewportShift = px;
    pending_.changed = true;
  }
  wake();
}

void NativeRenderer::scrollBy(float deltaPx) {
  {
    MutexLock lock(stateMutex_);
    pending_.scrollEvents.push_back({ScrollEventKind::Drag, deltaPx});
    pending_.changed = true;
  }
  wake();
}

void NativeRenderer::fling(float velocityPxPerSecond) {
  {
    MutexLock lock(stateMutex_);
    pending_.scrollEvents.push_back({ScrollEventKind::Fling, velocityPxPerSecond});
    pending_.changed = true;
  }
  wake();
}

void NativeRenderer::releaseScroll() {
  {
    MutexLock lock(stateMutex_);
    pending_.scrollEvents.push_back({ScrollEventKind::Release, 0});
    pending_.changed = true;
  }
  wake();
}

void NativeRenderer::stopScroll() {
  {
    MutexLock lock(stateMutex_);
    pending_.scrollEvents.push_back({ScrollEventKind::Stop, 0});
    pending_.changed = true;
  }
  wake();
}

void NativeRenderer::setPinchScale(float scale) {
  {
    MutexLock lock(stateMutex_);
    pending_.pinchScale = scale;
    pending_.changed = true;
  }
  wake();
}

void NativeRenderer::setFrameRatePolicy(bool interacting, float maxFrameRate) {
  {
    MutexLock lock(stateMutex_);
    pending_.interacting = interacting;
    pending_.maxFrameRate = maxFrameRate;
    pending_.changed = true;
  }
  wake();
}

void NativeRenderer::requestFrame() {
  frameRequested_.store(true, std::memory_order_relaxed);
  wake();
}

void NativeRenderer::onTerminalChanged() {
  if (!terminalChanged_.exchange(true, std::memory_order_acq_rel)) wake();
}

void NativeRenderer::trimMemory(int32_t level) {
  if (level < kTrimMemoryUiHidden) return;
  GlyphBitmapCache::shared().trim(GlyphBitmapCache::kTrimmedBytes);
  MutexLock registry(gRegistryMutex);
  for (NativeRenderer* renderer : gRenderers) {
    {
      MutexLock lock(renderer->stateMutex_);
      renderer->pending_.trim = true;
      renderer->pending_.changed = true;
    }
    renderer->wake();
  }
}

// Render thread.

void NativeRenderer::renderLoop() {
  renderThread_.assertCurrent();
  looper_ = ALooper_prepare(0);
  const AndroidCompat& compat = AndroidCompat::get();
  if (compat.choreographerGetInstance != nullptr &&
      (compat.choreographerPostFrameCallback64 != nullptr ||
       compat.choreographerPostFrameCallback != nullptr)) {
    choreographer_ = compat.choreographerGetInstance();
  }
  if (!initEgl()) __android_log_print(ANDROID_LOG_ERROR, kLogTag, "EGL initialization failed");
  {
    MutexLock lock(stateMutex_);
    started_ = true;
  }
  stateChanged_.notify_all();

  while (!stopping_) {
    ALooper_pollOnce(pollTimeoutMs(monotonicNs()), nullptr, nullptr, nullptr);
    applyPending();
    if (stopping_) break;
    const int64_t now = monotonicNs();
    if (choreographer_ == nullptr && fallbackFrameDueNs_ != 0 && now >= fallbackFrameDueNs_) {
      fallbackFrameDueNs_ = 0;
      onVsync(now);
    }
    if (wantsFrame(now)) scheduleFrame(now);
  }

  setWindow(nullptr);
  releaseEgl();
  // Acknowledges a pending setSession / setSurface issued alongside destroy.
  {
    MutexLock lock(stateMutex_);
    if (pending_.window != nullptr) ANativeWindow_release(std::exchange(pending_.window, nullptr));
    appliedSerial_ = pending_.serial;
  }
  stateChanged_.notify_all();
}

bool NativeRenderer::initEgl() {
  display_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  if (display_ == EGL_NO_DISPLAY || !eglInitialize(display_, nullptr, nullptr)) return false;
  const EGLint attributes[] = {
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR,
      EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
      EGL_DEPTH_SIZE, 0, EGL_STENCIL_SIZE, 0,
      EGL_NONE,
  };
  EGLConfig configs[32];
  EGLint count = 0;
  if (!eglChooseConfig(display_, attributes, configs, 32, &count) || count == 0) return false;
  config_ = configs[0];
  for (EGLint i = 0; i < count; ++i) {
    EGLint r = 0, g = 0, b = 0, a = 0, depth = 0;
    eglGetConfigAttrib(display_, configs[i], EGL_RED_SIZE, &r);
    eglGetConfigAttrib(display_, configs[i], EGL_GREEN_SIZE, &g);
    eglGetConfigAttrib(display_, configs[i], EGL_BLUE_SIZE, &b);
    eglGetConfigAttrib(display_, configs[i], EGL_ALPHA_SIZE, &a);
    eglGetConfigAttrib(display_, configs[i], EGL_DEPTH_SIZE, &depth);
    if (r == 8 && g == 8 && b == 8 && a == 8 && depth == 0) {
      config_ = configs[i];
      break;
    }
  }
  const EGLint contextAttributes[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
  context_ = eglCreateContext(display_, config_, EGL_NO_CONTEXT, contextAttributes);
  if (context_ == EGL_NO_CONTEXT) return false;
  const EGLint pbufferAttributes[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
  pbuffer_ = eglCreatePbufferSurface(display_, config_, pbufferAttributes);
  if (!makeCurrent()) return false;
  glReady_ = pipeline_.init();
  if (rowIterator_ == nullptr) ghostty_render_state_row_iterator_new(nullptr, &rowIterator_);
  if (rowCells_ == nullptr) ghostty_render_state_row_cells_new(nullptr, &rowCells_);
  return glReady_;
}

bool NativeRenderer::makeCurrent() {
  EGLSurface target = surface_ != EGL_NO_SURFACE ? surface_ : pbuffer_;
  return eglMakeCurrent(display_, target, target, context_) == EGL_TRUE;
}

void NativeRenderer::releaseEgl() {
  if (display_ == EGL_NO_DISPLAY) return;
  if (glReady_ && makeCurrent()) {
    glyphs_.releaseTextures(false);
    kitty_.release(false);
    pipeline_.release(false);
  }
  glReady_ = false;
  eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  if (pbuffer_ != EGL_NO_SURFACE) eglDestroySurface(display_, pbuffer_);
  if (context_ != EGL_NO_CONTEXT) eglDestroyContext(display_, context_);
  pbuffer_ = EGL_NO_SURFACE;
  context_ = EGL_NO_CONTEXT;
  eglTerminate(display_);
  display_ = EGL_NO_DISPLAY;
  ghostty_render_state_row_iterator_free(rowIterator_);
  ghostty_render_state_row_cells_free(rowCells_);
  rowIterator_ = nullptr;
  rowCells_ = nullptr;
}

void NativeRenderer::handleContextLost() {
  glyphs_.releaseTextures(true);
  kitty_.release(true);
  pipeline_.release(true);
  glReady_ = false;
  eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  if (surface_ != EGL_NO_SURFACE) eglDestroySurface(display_, surface_);
  if (pbuffer_ != EGL_NO_SURFACE) eglDestroySurface(display_, pbuffer_);
  if (context_ != EGL_NO_CONTEXT) eglDestroyContext(display_, context_);
  surface_ = pbuffer_ = EGL_NO_SURFACE;
  context_ = EGL_NO_CONTEXT;
  const EGLint contextAttributes[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
  context_ = eglCreateContext(display_, config_, EGL_NO_CONTEXT, contextAttributes);
  const EGLint pbufferAttributes[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
  pbuffer_ = eglCreatePbufferSurface(display_, config_, pbufferAttributes);
  if (window_ != nullptr) surface_ = eglCreateWindowSurface(display_, config_, window_, nullptr);
  glReady_ = context_ != EGL_NO_CONTEXT && makeCurrent() && pipeline_.init();
  needsDraw_ = true;
}

void NativeRenderer::setWindow(ANativeWindow* window) {
  if (window != nullptr && window == window_) {
    ANativeWindow_release(window);
    return;
  }
  if (surface_ != EGL_NO_SURFACE) {
    eglMakeCurrent(display_, pbuffer_, pbuffer_, context_);
    eglDestroySurface(display_, surface_);
    surface_ = EGL_NO_SURFACE;
  }
  if (window_ != nullptr) ANativeWindow_release(window_);
  window_ = window;
  appliedFrameRate_ = 0;
  hasPresented_ = false;
  if (window_ == nullptr || display_ == EGL_NO_DISPLAY) return;
  EGLint format = 0;
  eglGetConfigAttrib(display_, config_, EGL_NATIVE_VISUAL_ID, &format);
  ANativeWindow_setBuffersGeometry(window_, 0, 0, format);
  surface_ = eglCreateWindowSurface(display_, config_, window_, nullptr);
  if (surface_ == EGL_NO_SURFACE) {
    __android_log_print(ANDROID_LOG_ERROR, kLogTag, "eglCreateWindowSurface failed: 0x%x",
                        eglGetError());
  }
  makeCurrent();
}

void NativeRenderer::setFontBridge(std::unique_ptr<GlyphRasterizerBridge> font) {
  font_ = std::move(font);
  glyphs_.reset(font_->metrics());
  rowCache_.clear();
  ++cacheEpoch_;
  if (!glReady_) return;
  // One rasterizer call warms up all of printable ASCII.
  ++frame_;
  for (const GlyphKey& key : GlyphStore::asciiKeys()) glyphs_.use(glyphs_.text(key), frame_);
  if (JNIEnv* env = currentEnv()) glyphs_.resolve(env, *font_, frame_);
}

void NativeRenderer::applyPending() {
  std::optional<NativeSession*> session;
  std::optional<ANativeWindow*> window;
  std::unique_ptr<GlyphRasterizerBridge> font;
  std::vector<ScrollEvent> scrollEvents;
  bool trimRequested = false;
  uint64_t serial;
  {
    MutexLock lock(stateMutex_);
    serial = pending_.serial;
    if (!pending_.changed) return;
    pending_.changed = false;
    if (pending_.session != session_) session = pending_.session;
    if (std::exchange(pending_.windowChanged, false)) {
      window = std::exchange(pending_.window, nullptr);
    }
    font = std::move(pending_.font);
    scrollEvents.swap(pending_.scrollEvents);
    trimRequested = std::exchange(pending_.trim, false);
    paddingLeft_ = pending_.paddingLeft;
    paddingTop_ = pending_.paddingTop;
    visible_ = pending_.visible;
    if (focused_ != pending_.focused) blinkEpochNs_ = monotonicNs();
    focused_ = pending_.focused;
    preedit_ = pending_.preedit;
    preeditCursor_ = pending_.preeditCursor;
    viewportShift_ = pending_.viewportShift;
    pinchScale_ = pending_.pinchScale;
    interacting_ = pending_.interacting;
    maxFrameRate_ = pending_.maxFrameRate;
    stopping_ = pending_.stopping;
  }
  needsDraw_ = true;
  if (session) {
    session_ = *session;
    sessionPrepared_ = false;
    hasPresented_ = false;
    rowCache_.clear();
    ++cacheEpoch_;
    viewportEpoch_.reset();
    cancelScrollAnimation();
    scrollOffset_ = 0;
    dragDelta_ = 0;
    promptHoldStartNs_ = 0;
    promptGraceStartNs_ = 0;
    holdDeadlineNs_ = 0;
    animationDueNs_.reset();
    if (glReady_) kitty_.release(false);
  }
  if (window && !stopping_) {
    // A size change on the same window keeps the window; the surface size is
    // queried from EGL each frame.
    setWindow(*window);
  } else if (window && *window != nullptr) {
    ANativeWindow_release(*window);
  }
  if (font && !stopping_) setFontBridge(std::move(font));
  for (const ScrollEvent& event : scrollEvents) applyScrollEvent(event);
  if (trimRequested) trim();
  {
    MutexLock lock(stateMutex_);
    appliedSerial_ = serial;
  }
  stateChanged_.notify_all();
}

void NativeRenderer::applyScrollEvent(const ScrollEvent& event) {
  switch (event.kind) {
    case ScrollEventKind::Drag:
      settling_ = false;
      settlePending_ = false;
      flingVelocity_ = 0;
      dragDelta_ += event.value;
      break;
    case ScrollEventKind::Fling:
      settling_ = false;
      settlePending_ = false;
      flingVelocity_ = event.value;
      flingLastNs_ = 0;
      break;
    case ScrollEventKind::Release:
      if (flingVelocity_ == 0) settlePending_ = true;
      break;
    case ScrollEventKind::Stop:
      cancelScrollAnimation();
      break;
  }
}

void NativeRenderer::cancelScrollAnimation() {
  flingVelocity_ = 0;
  settling_ = false;
  settlePending_ = false;
}

bool NativeRenderer::scrollAnimating() const {
  return flingVelocity_ != 0 || settling_ || settlePending_ || dragDelta_ != 0;
}

void NativeRenderer::trim() {
  if (window_ != nullptr || !glReady_) return;
  glyphs_.releaseTextures(false);
  kitty_.release(false);
}

bool NativeRenderer::canRender() const {
  return glReady_ && visible_ && surface_ != EGL_NO_SURFACE;
}

bool NativeRenderer::cursorBlinkVisible(int64_t nowNs) const {
  if (!cursorBlinks_) return true;
  return ((nowNs - blinkEpochNs_) / kBlinkIntervalNs) % 2 == 0;
}

bool NativeRenderer::wantsFrame(int64_t nowNs) const {
  if (!canRender()) return false;
  if (needsDraw_ || terminalChanged_.load(std::memory_order_relaxed) ||
      frameRequested_.load(std::memory_order_relaxed) || scrollAnimating()) {
    return true;
  }
  if (session_ == nullptr) return false;
  if (cursorBlinks_ && cursorBlinkVisible(nowNs) != presentedBlinkVisible_) return true;
  if (holdDeadlineNs_ != 0 && nowNs >= holdDeadlineNs_) return true;
  return animationDueNs_ && nowNs >= *animationDueNs_;
}

int32_t NativeRenderer::pollTimeoutMs(int64_t nowNs) const {
  int64_t due = INT64_MAX;
  if (choreographer_ == nullptr && fallbackFrameDueNs_ != 0) due = fallbackFrameDueNs_;
  if (canRender() && session_ != nullptr) {
    if (cursorBlinks_) {
      const int64_t elapsed = nowNs - blinkEpochNs_;
      due = std::min(due, blinkEpochNs_ + (elapsed / kBlinkIntervalNs + 1) * kBlinkIntervalNs);
    }
    if (holdDeadlineNs_ != 0) due = std::min(due, holdDeadlineNs_);
    if (animationDueNs_) due = std::min(due, *animationDueNs_);
  }
  if (due == INT64_MAX) return -1;
  return static_cast<int32_t>(std::max<int64_t>(0, (due - nowNs + kNsPerMs - 1) / kNsPerMs));
}

void NativeRenderer::scheduleFrame(int64_t nowNs) {
  if (choreographer_ == nullptr) {
    if (fallbackFrameDueNs_ == 0) {
      fallbackFrameDueNs_ = std::max(nowNs, lastFrameNs_ + kFallbackFrameIntervalNs);
    }
    return;
  }
  if (frameCallbackPending_) return;
  frameCallbackPending_ = true;
  const AndroidCompat& compat = AndroidCompat::get();
  if (compat.choreographerPostFrameCallback64 != nullptr) {
    compat.choreographerPostFrameCallback64(choreographer_, &onFrameCallback64, this);
  } else {
    compat.choreographerPostFrameCallback(choreographer_, &onFrameCallback, this);
  }
}

void NativeRenderer::onFrameCallback64(int64_t frameTimeNanos, void* data) {
  auto* self = static_cast<NativeRenderer*>(data);
  self->renderThread_.assertCurrent();
  self->frameCallbackPending_ = false;
  self->onVsync(frameTimeNanos);
}

void NativeRenderer::onFrameCallback(long, void* data) {
  // `long` truncates the frame time on 32-bit ABIs.
  auto* self = static_cast<NativeRenderer*>(data);
  self->renderThread_.assertCurrent();
  self->frameCallbackPending_ = false;
  self->onVsync(monotonicNs());
}

void NativeRenderer::onVsync(int64_t frameTimeNs) {
  if (stopping_ || !wantsFrame(frameTimeNs)) return;
  const bool fast = interacting_ || scrollAnimating() || pinchScale_ != 1.0f;
  if (!fast && frameTimeNs - lastFrameNs_ < kOutputFrameIntervalNs) {
    scheduleFrame(frameTimeNs);
    return;
  }
  lastFrameNs_ = frameTimeNs;
  renderFrame(frameTimeNs);
  if (wantsFrame(frameTimeNs)) scheduleFrame(frameTimeNs);
}

void NativeRenderer::updateFrameRate() {
  const AndroidCompat& compat = AndroidCompat::get();
  if (compat.windowSetFrameRate == nullptr || window_ == nullptr) return;
  const bool fast = interacting_ || scrollAnimating() || pinchScale_ != 1.0f;
  // Never 0: some LTPO panels then drop to their lowest refresh rate.
  const float rate = fast ? std::max(60.0f, maxFrameRate_) : std::min(60.0f, maxFrameRate_);
  if (rate == appliedFrameRate_) return;
  appliedFrameRate_ = rate;
  compat.windowSetFrameRate(window_, rate, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT);
}

// Smooth scrolling.

float NativeRenderer::takeScrollDelta(int64_t nowNs) {
  float delta = std::exchange(dragDelta_, 0.0f);
  const auto cellHeight = static_cast<float>(glyphs_.metrics().cellHeight);
  if (flingVelocity_ != 0) {
    const float dt = flingLastNs_ == 0
                         ? 0.0f
                         : std::clamp(static_cast<float>(nowNs - flingLastNs_) / kNsPerSecond,
                                      0.0f, 0.05f);
    flingLastNs_ = nowNs;
    const float decay = std::exp(-kFlingDecay * dt);
    delta += flingVelocity_ * (1.0f - decay) / kFlingDecay;
    flingVelocity_ *= decay;
    if (std::fabs(flingVelocity_) < 1.5f * cellHeight) {
      flingVelocity_ = 0;
      settlePending_ = true;
    }
  }
  if (settling_) {
    const float t =
        std::min(1.0f, static_cast<float>(nowNs - settleStartNs_) / kSettleDurationNs);
    const float eased = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
    const float step = (t >= 1.0f ? settleDistance_ : eased * settleDistance_) - settleApplied_;
    settleApplied_ += step;
    delta += step;
    if (t >= 1.0f) settling_ = false;
  }
  return delta;
}

void NativeRenderer::applyScroll(FrameAccess& access, float deltaPx) {
  GhosttyTerminal terminal = access.terminal();
  const int32_t cellHeight = glyphs_.metrics().cellHeight;
  GhosttyTerminalScrollbar scrollbar{};
  GhosttyTerminalScreen screen = GHOSTTY_TERMINAL_SCREEN_PRIMARY;
  uint16_t columns = 0, rows = 0;
  ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_SCROLLBAR, &scrollbar);
  ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN, &screen);
  ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_COLS, &columns);
  ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_ROWS, &rows);
  ViewportEpoch epoch{screen, scrollbar.offset, access.viewportJumpGeneration(), columns, rows,
                      cellHeight};
  if (viewportEpoch_ && *viewportEpoch_ != epoch) {
    scrollOffset_ = 0;
    flingVelocity_ = 0;
    settling_ = false;
    settlePending_ = false;
  }
  if (cellHeight > 0 && deltaPx != 0) {
    const float total = scrollOffset_ + deltaPx;
    auto steps = static_cast<int64_t>(std::floor(total / static_cast<float>(cellHeight)));
    float offset = total - static_cast<float>(steps * cellHeight);
    if (static_cast<float>(cellHeight) - offset < 0.01f) {
      ++steps;
      offset = 0;
    }
    if (steps != 0) {
      access.scrollViewport(static_cast<int32_t>(steps));
      const uint64_t before = scrollbar.offset;
      ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_SCROLLBAR, &scrollbar);
      if (static_cast<int64_t>(scrollbar.offset) - static_cast<int64_t>(before) != steps) {
        // Hit the top of the scrollback or the bottom of the screen.
        offset = 0;
        flingVelocity_ = 0;
        settling_ = false;
        settlePending_ = false;
      }
    }
    scrollOffset_ = offset;
  }
  if (scrollbar.offset + scrollbar.len >= scrollbar.total) {
    // Nothing below the viewport to reveal.
    scrollOffset_ = 0;
    if (flingVelocity_ > 0) flingVelocity_ = 0;
    if (settling_ && settleDistance_ > 0) settling_ = false;
  }
  if (settlePending_ && flingVelocity_ == 0 && !settling_) {
    settlePending_ = false;
    if (scrollOffset_ != 0) {
      settling_ = true;
      settleStartNs_ = monotonicNs();
      settleApplied_ = 0;
      settleDistance_ = scrollOffset_ < static_cast<float>(cellHeight) / 2
                            ? -scrollOffset_
                            : static_cast<float>(cellHeight) - scrollOffset_;
    }
  }
  epoch.offset = scrollbar.offset;
  viewportEpoch_ = epoch;
}

// Frame holds: DEC 2026 synchronized output and the resize prompt redraw.
bool NativeRenderer::evaluateHolds(FrameAccess& access, int64_t nowNs) {
  bool hold = false;
  int64_t deadline = 0;
  const SyncHold sync = access.syncHold();
  if (sync.active) {
    if (nowNs - sync.startedNs >= kSyncHoldTimeoutNs) {
      access.endSyncHold();
    } else {
      hold = true;
      deadline = sync.startedNs + kSyncHoldTimeoutNs;
    }
  }
  GhosttyTerminal terminal = access.terminal();
  GhosttyTerminalPromptRedraw redraw{};
  ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_PROMPT_REDRAW, &redraw);
  if (redraw.state == GHOSTTY_TERMINAL_PROMPT_REDRAW_STATE_NONE) {
    promptHoldStartNs_ = 0;
    promptGraceStartNs_ = 0;
  } else if (!hasPresented_) {
    // No earlier frame to keep.
    ghostty_terminal_prompt_redraw_end(terminal);
  } else {
    if (promptHoldStartNs_ == 0) {
      promptHoldStartNs_ = nowNs;
      promptGeneration_ = redraw.generation;
    }
    if (redraw.generation != promptGeneration_ ||
        redraw.state == GHOSTTY_TERMINAL_PROMPT_REDRAW_STATE_PROMPT) {
      promptGeneration_ = redraw.generation;
      promptGraceStartNs_ = 0;
    }
    int64_t promptDeadline = promptHoldStartNs_ + kPromptHoldTimeoutNs;
    bool done = nowNs >= promptDeadline;
    const bool inputComplete = redraw.current_input_cells >= redraw.expected_input_cells;
    if (redraw.state == GHOSTTY_TERMINAL_PROMPT_REDRAW_STATE_INPUT) {
      if (promptGraceStartNs_ == 0) promptGraceStartNs_ = nowNs;
      promptDeadline = std::min(promptDeadline, promptGraceStartNs_ + kPromptInputGraceNs);
      done = done || inputComplete || nowNs >= promptGraceStartNs_ + kPromptInputGraceNs;
    } else if (redraw.state == GHOSTTY_TERMINAL_PROMPT_REDRAW_STATE_INPUT_ONLY) {
      done = done || inputComplete;
    }
    if (done) {
      ghostty_terminal_prompt_redraw_end(terminal);
      promptHoldStartNs_ = 0;
      promptGraceStartNs_ = 0;
    } else {
      hold = true;
      deadline = deadline == 0 ? promptDeadline : std::min(deadline, promptDeadline);
    }
  }
  holdDeadlineNs_ = hold ? deadline : 0;
  return hold;
}

// Frame.

void NativeRenderer::renderFrame(int64_t nowNs) {
  if (!canRender()) return;
  frameRequested_.store(false, std::memory_order_relaxed);
  EGLint surfaceWidth = 0, surfaceHeight = 0;
  eglQuerySurface(display_, surface_, EGL_WIDTH, &surfaceWidth);
  eglQuerySurface(display_, surface_, EGL_HEIGHT, &surfaceHeight);
  if (surfaceWidth <= 0 || surfaceHeight <= 0) return;
  surfaceWidth_ = surfaceWidth;
  surfaceHeight_ = surfaceHeight;
  ++frame_;

  if (session_ == nullptr || font_ == nullptr) {
    terminalChanged_.store(false, std::memory_order_relaxed);
    if (!needsDraw_) return;
    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, surfaceWidth_, surfaceHeight_);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    if (eglSwapBuffers(display_, surface_)) needsDraw_ = false;
    else if (eglGetError() == EGL_CONTEXT_LOST) handleContextLost();
    return;
  }

  if (terminalChanged_.exchange(false, std::memory_order_acq_rel)) blinkEpochNs_ = nowNs;
  const float scrollDelta = takeScrollDelta(nowNs);
  bool needPixels = false;
  GhosttyRenderStateDirty dirty = GHOSTTY_RENDER_STATE_DIRTY_FALSE;
  {
    FrameAccess access(*session_);
    applyScroll(access, scrollDelta);
    const bool hold = evaluateHolds(access, nowNs);
    animationDueNs_ = kitty_.tick(access.terminal(), nowNs);
    RenderStateAccess state(*session_);
    GhosttyRenderState renderState = state.state();
    if (!sessionPrepared_) {
      const GhosttyRenderStateOverscan overscan{0, 1};
      ghostty_render_state_set(renderState, GHOSTTY_RENDER_STATE_OPT_OVERSCAN, &overscan);
      sessionPrepared_ = true;
    }
    if (!hold) access.updateRenderState(state);
    highlights_.clear();
    access.collectSearchHighlights(highlights_);
    const SelectionColors selection = access.selectionColors();
    access.release();
    state.finishUpdate();

    ghostty_render_state_get(renderState, GHOSTTY_RENDER_STATE_DATA_DIRTY, &dirty);
    ghostty_render_state_get(renderState, GHOSTTY_RENDER_STATE_DATA_COLS, &columns_);
    ghostty_render_state_get(renderState, GHOSTTY_RENDER_STATE_DATA_ROWS, &rows_);
    GhosttyRenderStateOverscan captured{};
    ghostty_render_state_get(renderState, GHOSTTY_RENDER_STATE_DATA_OVERSCAN, &captured);
    if (captured.below == 0) scrollOffset_ = 0;

    GhosttyRenderStateColors colors = GHOSTTY_INIT_SIZED(GhosttyRenderStateColors);
    ghostty_render_state_get(renderState, GHOSTTY_RENDER_STATE_DATA_COLORS, &colors);
    uint64_t colorsHash = mix(0, (uint64_t{colors.background.r} << 16) |
                                     (colors.background.g << 8) | colors.background.b);
    colorsHash = mix(colorsHash, (uint64_t{colors.foreground.r} << 16) |
                                     (colors.foreground.g << 8) | colors.foreground.b);
    for (const GhosttyColorRgb& c : colors.palette) {
      colorsHash = mix(colorsHash, (uint64_t{c.r} << 16) | (c.g << 8) | c.b);
    }
    colorsHash = mix(colorsHash, selection.background.value_or(0x1000000));
    colorsHash = mix(colorsHash, selection.foreground.value_or(0x1000000));
    if (colorsHash != colorsHash_) {
      colorsHash_ = colorsHash;
      ++cacheEpoch_;
    }
    colors_ = colors;
    selectionColors_ = selection;

    GhosttyRenderStateCursor cursor = GHOSTTY_INIT_SIZED(GhosttyRenderStateCursor);
    ghostty_render_state_get(renderState, GHOSTTY_RENDER_STATE_DATA_CURSOR, &cursor);
    cursor_ = {};
    cursor_.present = cursor.viewport_has_value;
    if (cursor_.present) {
      cursor_.col = cursor.wide_tail && cursor.viewport_x > 0 ? cursor.viewport_x - 1
                                                              : cursor.viewport_x;
      cursor_.row = cursor.viewport_y;
      cursor_.span = cursor.wide_tail ? 2 : 1;
    }
    cursor_.passwordInput = cursor.password_input;
    cursor_.visible = cursor.visible;
    cursor_.blinking = cursor.blinking;
    cursor_.style = cursor.visual_style;
    cursor_.color = pack(colors.cursor_has_value ? colors.cursor : colors.foreground);
    cursor_.textColor = pack(colors.background);

    buildRows(renderState, dirty);
    ghostty_render_state_clean(renderState);
    if (cursor_.present && cursor_.span == 1) {
      for (const FrameRow& frameRow : frameRows_) {
        if (frameRow.viewportY != cursor_.row) continue;
        for (const CachedGlyph& glyph : frameRow.row->glyphs) {
          if (glyph.ligature == 0 && glyph.col == cursor_.col && glyph.span == 2) cursor_.span = 2;
        }
      }
    }
    needPixels = kitty_.collect(renderState, glyphs_.metrics().cellWidth,
                                glyphs_.metrics().cellHeight);
  }
  if (needPixels) {
    FrameAccess access(*session_);
    kitty_.readPixels(access.terminal());
  }
  publishedScrollOffset_.store(std::floor(scrollOffset_), std::memory_order_relaxed);
  kitty_.upload();
  updateFrameRate();

  cursorBlinks_ = cursor_.present && cursor_.visible && cursor_.blinking && focused_ &&
                  !cursor_.passwordInput && preedit_.empty();
  const bool blinkVisible = cursorBlinkVisible(nowNs);
  uint64_t imagesHash = 0;
  for (const auto* list : {&kitty_.belowBackground(), &kitty_.belowText(), &kitty_.aboveText()}) {
    imagesHash = mix(imagesHash, list->size());
    for (const ImageQuad& quad : *list) {
      imagesHash = mix(imagesHash, quad.texture);
      imagesHash = mix(imagesHash, static_cast<uint64_t>(quad.x * 64) ^
                                       (static_cast<uint64_t>(quad.y * 64) << 32));
    }
  }
  const CellMetrics& metrics = glyphs_.metrics();
  FrameGeometry geometry{
      surfaceWidth_,
      surfaceHeight_,
      paddingLeft_,
      paddingTop_ - viewportShift_,
      metrics.cellWidth,
      metrics.cellHeight,
      columns_,
      rows_,
      static_cast<int32_t>(std::floor(scrollOffset_)),
      pinchScale_,
      pack(colors_.background),
  };
  const FrameKey key{geometry.surfaceWidth, geometry.surfaceHeight, geometry.originX,
                     geometry.originY,      geometry.scrollOffsetPx, geometry.scale,
                     overlayHash(blinkVisible), imagesHash};
  if (!needsDraw_ && dirty == GHOSTTY_RENDER_STATE_DIRTY_FALSE && presentedKey_ == key) return;

  assemble(blinkVisible);
  pipeline_.draw(geometry, batches_, kitty_, glyphs_.coverage(), glyphs_.color());
  if (eglSwapBuffers(display_, surface_)) {
    needsDraw_ = false;
    hasPresented_ = true;
    presentedKey_ = key;
    presentedBlinkVisible_ = blinkVisible;
  } else {
    const EGLint error = eglGetError();
    if (error == EGL_CONTEXT_LOST) handleContextLost();
    else needsDraw_ = true;
  }
}

uint64_t NativeRenderer::overlayHash(bool blinkVisible) const {
  uint64_t hash = mix(0, cursor_.present);
  hash = mix(hash, (uint64_t{cursor_.col} << 32) | (uint64_t{cursor_.row} << 8) | cursor_.span);
  hash = mix(hash, (uint64_t{cursor_.visible} << 4) | (uint64_t{cursor_.passwordInput} << 3) |
                       (uint64_t{focused_} << 2) | (uint64_t{blinkVisible} << 1));
  hash = mix(hash, static_cast<uint64_t>(cursor_.style));
  hash = mix(hash, (uint64_t{cursor_.color} << 32) | cursor_.textColor);
  hash = mix(hash, std::hash<std::string>{}(preedit_));
  hash = mix(hash, static_cast<uint64_t>(preeditCursor_));
  return hash;
}

// Rows.

void NativeRenderer::buildRows(GhosttyRenderState state, GhosttyRenderStateDirty dirty) {
  ghostty_render_state_get(state, GHOSTTY_RENDER_STATE_DATA_ROW_ITERATOR, &rowIterator_);
  nextRowCache_.clear();
  frameRows_.clear();
  while (ghostty_render_state_row_iterator_next(rowIterator_)) {
    GhosttyRenderStateRowId id{};
    int32_t viewportY = 0;
    bool rowDirty = true;
    GhosttyRow raw = 0;
    ghostty_render_state_row_get(rowIterator_, GHOSTTY_RENDER_STATE_ROW_DATA_ID, &id);
    ghostty_render_state_row_get(rowIterator_, GHOSTTY_RENDER_STATE_ROW_DATA_VIEWPORT_Y,
                                 &viewportY);
    ghostty_render_state_row_get(rowIterator_, GHOSTTY_RENDER_STATE_ROW_DATA_DIRTY, &rowDirty);
    ghostty_render_state_row_get(rowIterator_, GHOSTTY_RENDER_STATE_ROW_DATA_RAW, &raw);

    std::optional<std::pair<uint16_t, uint16_t>> selection;
    GhosttyRenderStateRowSelection rowSelection =
        GHOSTTY_INIT_SIZED(GhosttyRenderStateRowSelection);
    if (ghostty_render_state_row_get(rowIterator_, GHOSTTY_RENDER_STATE_ROW_DATA_SELECTION,
                                     &rowSelection) == GHOSTTY_SUCCESS) {
      selection = {rowSelection.start_x, rowSelection.end_x};
    }
    uint64_t decorationHash =
        selection ? mix(1, (uint64_t{selection->first} << 16) | selection->second) : 0;
    for (const SearchHighlight& h : highlights_) {
      if (h.row != viewportY) continue;
      decorationHash = mix(decorationHash, (uint64_t{h.startCol} << 32) |
                                               (uint64_t{h.endCol} << 1) | h.selected);
    }

    GhosttyCellsView cells{};
    ghostty_render_state_row_get(rowIterator_, GHOSTTY_RENDER_STATE_ROW_DATA_CELLS_RAW, &cells);
    uint64_t contentHash = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < cells.len; ++i) {
      contentHash = (contentHash ^ cells.ptr[i]) * 0x100000001B3ull;
    }
    bool hasGrapheme = false;
    ghostty_row_get(raw, GHOSTTY_ROW_DATA_GRAPHEME, &hasGrapheme);

    auto cached = rowCache_.find(id);
    bool reuse = false;
    if (cached != rowCache_.end() && cached->second.epoch == cacheEpoch_ &&
        cached->second.decorationHash == decorationHash) {
      switch (dirty) {
        case GHOSTTY_RENDER_STATE_DIRTY_FALSE:
          reuse = true;
          break;
        case GHOSTTY_RENDER_STATE_DIRTY_PARTIAL:
          reuse = !rowDirty;
          break;
        default:
          // Every row is reported dirty after the viewport moves; identical
          // raw cells of the same row are the same content unless a grapheme
          // cluster changed in place.
          reuse = cached->second.reusableByHash && cached->second.contentHash == contentHash;
          break;
      }
    }
    CachedRow& row = nextRowCache_[id];
    // A rebuilt row keeps the old row's vector capacity.
    if (cached != rowCache_.end()) row = std::move(cached->second);
    if (!reuse) {
      buildRow(row, viewportY, selection);
      row.epoch = cacheEpoch_;
      row.decorationHash = decorationHash;
    }
    row.contentHash = contentHash;
    row.reusableByHash = !hasGrapheme;
    frameRows_.push_back({viewportY, &row});
  }
  rowCache_.swap(nextRowCache_);
}

void NativeRenderer::buildRow(CachedRow& row, int32_t viewportY,
                              std::optional<std::pair<uint16_t, uint16_t>> selection) {
  row.backgrounds.clear();
  row.glyphs.clear();
  row.fallbacks.clear();
  row.decorations.clear();
  ghostty_render_state_row_get(rowIterator_, GHOSTTY_RENDER_STATE_ROW_DATA_CELLS, &rowCells_);

  // Ligature candidates: ASCII operator glyphs, with their code point.
  struct Candidate {
    size_t glyph;
    uint32_t codepoint;
    uint8_t style;
  };
  std::vector<Candidate> candidates;
  const GhosttyColorRgb defaultFg = colors_.foreground;
  const GhosttyColorRgb defaultBg = colors_.background;
  std::string text;

  for (int32_t x = 0; ghostty_render_state_row_cells_next(rowCells_); ++x) {
    GhosttyCell raw = 0;
    ghostty_render_state_row_cells_get(rowCells_, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_RAW, &raw);
    GhosttyCellContentTag tag = GHOSTTY_CELL_CONTENT_CODEPOINT;
    uint32_t codepoint = 0;
    GhosttyCellWide wide = GHOSTTY_CELL_WIDE_NARROW;
    bool styled = false;
    const GhosttyCellData keys[] = {GHOSTTY_CELL_DATA_CONTENT_TAG, GHOSTTY_CELL_DATA_CODEPOINT,
                                    GHOSTTY_CELL_DATA_WIDE, GHOSTTY_CELL_DATA_HAS_STYLING};
    void* values[] = {&tag, &codepoint, &wide, &styled};
    ghostty_cell_get_multi(raw, 4, keys, values, nullptr);
    const bool hasText =
        tag == GHOSTTY_CELL_CONTENT_CODEPOINT || tag == GHOSTTY_CELL_CONTENT_CODEPOINT_GRAPHEME;
    if (!hasText) codepoint = 0;

    GhosttyStyle style{};
    if (styled) {
      ghostty_render_state_row_cells_get(rowCells_, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_STYLE,
                                         &style);
    }
    GhosttyColorRgb fg = defaultFg;
    std::optional<GhosttyColorRgb> bg;
    GhosttyColorRgb color{};
    if (styled && ghostty_render_state_row_cells_get(
                      rowCells_, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_FG_COLOR, &color) ==
                      GHOSTTY_SUCCESS) {
      fg = color;
    }
    if ((styled || !hasText) &&
        ghostty_render_state_row_cells_get(rowCells_, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_BG_COLOR,
                                           &color) == GHOSTTY_SUCCESS) {
      bg = color;
    }
    if (style.flags & GHOSTTY_STYLE_FLAG_INVERSE) {
      const GhosttyColorRgb oldBg = bg.value_or(defaultBg);
      bg = fg;
      fg = oldBg;
    }
    for (const SearchHighlight& h : highlights_) {
      if (h.row != viewportY || x < h.startCol || x >= h.endCol) continue;
      bg = h.selected ? kSearchSelectedBackground : kSearchBackground;
      fg = kSearchForeground;
      break;
    }
    if (selection && x >= selection->first && x <= selection->second) {
      const GhosttyColorRgb oldBg = bg.value_or(defaultBg);
      bg = selectionColors_.background ? rgb(*selectionColors_.background) : fg;
      fg = selectionColors_.foreground ? rgb(*selectionColors_.foreground) : oldBg;
    }

    if (bg && !(*bg == defaultBg)) {
      const uint32_t packed = pack(*bg);
      if (!row.backgrounds.empty() && row.backgrounds.back().color == packed &&
          row.backgrounds.back().col + row.backgrounds.back().span == x) {
        ++row.backgrounds.back().span;
      } else {
        row.backgrounds.push_back({static_cast<int16_t>(x), 1, packed});
      }
    }

    const float alpha = (style.flags & GHOSTTY_STYLE_FLAG_FAINT) ? kFaintAlpha : 1.0f;
    const uint32_t fgColor = pack(fg, alpha);
    const bool drawsText = codepoint != 0 && codepoint != ' ' &&
                           !(style.flags & GHOSTTY_STYLE_FLAG_INVISIBLE) &&
                           codepoint != kKittyPlaceholder && wide != GHOSTTY_CELL_WIDE_SPACER_TAIL &&
                           wide != GHOSTTY_CELL_WIDE_SPACER_HEAD;
    if (drawsText) {
      const uint8_t span = wide == GHOSTTY_CELL_WIDE_WIDE ? 2 : 1;
      const uint8_t glyphStyle = ((style.flags & GHOSTTY_STYLE_FLAG_BOLD) ? kGlyphBold : 0) |
                                 ((style.flags & GHOSTTY_STYLE_FLAG_ITALIC) ? kGlyphItalic : 0);
      uint32_t glyph;
      if (tag == GHOSTTY_CELL_CONTENT_CODEPOINT_GRAPHEME) {
        GhosttyBuffer buffer{utf8_.data(), utf8_.size(), 0};
        if (ghostty_render_state_row_cells_get(rowCells_,
                                               GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_GRAPHEMES_UTF8,
                                               &buffer) == GHOSTTY_OUT_OF_SPACE) {
          utf8_.resize(buffer.len);
          buffer = {utf8_.data(), utf8_.size(), 0};
          ghostty_render_state_row_cells_get(
              rowCells_, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_GRAPHEMES_UTF8, &buffer);
        }
        text.assign(reinterpret_cast<const char*>(utf8_.data()), buffer.len);
        glyph = glyphs_.text({text, glyphStyle, span});
      } else if (isProceduralCodepoint(codepoint)) {
        glyph = glyphs_.procedural(codepoint, span);
      } else {
        text.clear();
        appendUtf8(text, codepoint);
        glyph = glyphs_.text({text, glyphStyle, span});
      }
      if (span == 1 && tag == GHOSTTY_CELL_CONTENT_CODEPOINT && isLigatureOperator(codepoint)) {
        candidates.push_back({row.glyphs.size(), codepoint, glyphStyle});
      }
      row.glyphs.push_back({static_cast<int16_t>(x), span, 0, glyph, 0, fgColor});
    }

    const int underlineStyle = GHOSTTY_STYLE_UNDERLINE(style);
    if (underlineStyle != GHOSTTY_SGR_UNDERLINE_NONE) {
      GhosttyColorRgb underline = fg;
      if (style.underline_color.tag == GHOSTTY_STYLE_COLOR_PALETTE) {
        underline = colors_.palette[style.underline_color.value.palette];
      } else if (style.underline_color.tag == GHOSTTY_STYLE_COLOR_RGB) {
        underline = style.underline_color.value.rgb;
      }
      row.decorations.push_back({static_cast<int16_t>(x), 1, 0,
                                 glyphs_.sprite(underlineSprite(underlineStyle), 1), 0,
                                 pack(underline, alpha)});
    }
    if (style.flags & GHOSTTY_STYLE_FLAG_STRIKETHROUGH) {
      row.decorations.push_back(
          {static_cast<int16_t>(x), 1, 0, glyphs_.sprite(Sprite::Strikethrough, 1), 0, fgColor});
    }
    if (style.flags & GHOSTTY_STYLE_FLAG_OVERLINE) {
      row.decorations.push_back(
          {static_cast<int16_t>(x), 1, 0, glyphs_.sprite(Sprite::Overline, 1), 0, fgColor});
    }
  }

  // Runs of 2 to 4 adjacent same-style operators become ligature candidates;
  // their single glyphs stay as the fallback.
  std::vector<CachedGlyph> merged;
  size_t next = 0;
  for (size_t i = 0; i < candidates.size();) {
    size_t j = i + 1;
    while (j < candidates.size() && candidates[j].glyph == candidates[j - 1].glyph + 1 &&
           row.glyphs[candidates[j].glyph].col == row.glyphs[candidates[j - 1].glyph].col + 1 &&
           candidates[j].style == candidates[i].style) {
      ++j;
    }
    const size_t length = j - i;
    if (length >= 2 && length <= 4) {
      const size_t first = candidates[i].glyph;
      for (; next < first; ++next) merged.push_back(row.glyphs[next]);
      text.clear();
      for (size_t k = i; k < j; ++k) text.push_back(static_cast<char>(candidates[k].codepoint));
      const auto fallback = static_cast<uint32_t>(row.fallbacks.size());
      for (size_t k = first; k < first + length; ++k) row.fallbacks.push_back(row.glyphs[k]);
      const CachedGlyph& head = row.glyphs[first];
      merged.push_back({head.col, static_cast<uint8_t>(length), static_cast<uint8_t>(length),
                        glyphs_.text({text, static_cast<uint8_t>(candidates[i].style |
                                                                 kGlyphLigature),
                                      static_cast<uint8_t>(length)}),
                        fallback, head.color});
      next = first + length;
    }
    i = j;
  }
  if (!row.fallbacks.empty()) {
    for (; next < row.glyphs.size(); ++next) merged.push_back(row.glyphs[next]);
    row.glyphs.swap(merged);
  }
}

// Assembly.

void NativeRenderer::layoutPreedit() {
  preeditCells_.clear();
  preeditCaret_.reset();
  if (preedit_.empty() || !cursor_.present || columns_ == 0) return;
  const std::vector<uint32_t> codepoints = decodeUtf8(preedit_);
  int32_t col = cursor_.col;
  int32_t row = cursor_.row;
  size_t consumed = 0;
  std::string text;
  for (size_t i = 0; i < codepoints.size();) {
    uint8_t width = 1;
    const size_t length =
        ghostty_unicode_grapheme_width(codepoints.data() + i, codepoints.size() - i, &width);
    width = std::max<uint8_t>(width, 1);
    if (col + width > columns_) {
      col = 0;
      ++row;
    }
    if (static_cast<int32_t>(consumed) == preeditCursor_) {
      preeditCaret_ = {static_cast<int16_t>(col), static_cast<int16_t>(row)};
    }
    text.clear();
    for (size_t k = i; k < i + length; ++k) appendUtf8(text, codepoints[k]);
    const uint32_t glyph = length == 1 && isProceduralCodepoint(codepoints[i])
                               ? glyphs_.procedural(codepoints[i], width)
                               : glyphs_.text({text, 0, width});
    preeditCells_.push_back(
        {static_cast<int16_t>(col), static_cast<int16_t>(row), width, glyph});
    col += width;
    consumed += length;
    i += length;
  }
  if (!preeditCaret_) {
    if (col >= columns_) {
      col = 0;
      ++row;
    }
    preeditCaret_ = {static_cast<int16_t>(col), static_cast<int16_t>(row)};
  }
}

bool NativeRenderer::hiddenByPreedit(int32_t col, int32_t row) const {
  for (const PreeditCell& cell : preeditCells_) {
    if (cell.row == row && col >= cell.col && col < cell.col + cell.width) return true;
  }
  return false;
}

void NativeRenderer::markGlyphs() {
  for (const FrameRow& frameRow : frameRows_) {
    const CachedRow& row = *frameRow.row;
    for (const CachedGlyph& glyph : row.glyphs) {
      glyphs_.use(glyph.glyph, frame_);
      if (glyph.ligature == 0) continue;
      const GlyphState state = glyphs_.entry(glyph.glyph).state;
      if (state != GlyphState::Empty && state != GlyphState::Failed) continue;
      for (uint8_t k = 0; k < glyph.ligature; ++k) {
        glyphs_.use(row.fallbacks[glyph.fallback + k].glyph, frame_);
      }
    }
    for (const CachedGlyph& decoration : row.decorations) glyphs_.use(decoration.glyph, frame_);
  }
  for (const PreeditCell& cell : preeditCells_) glyphs_.use(cell.glyph, frame_);
  if (!preeditCells_.empty()) glyphs_.use(glyphs_.sprite(Sprite::UnderlineSingle, 1), frame_);
}

void NativeRenderer::assemble(bool blinkVisible) {
  batches_.clear();
  layoutPreedit();
  const CursorDraw cursor = cursorDraw(blinkVisible);
  const uint32_t cursorSprite =
      cursor.sprite ? glyphs_.sprite(*cursor.sprite, cursor_.span) : UINT32_MAX;
  const uint32_t caretSprite = glyphs_.sprite(Sprite::CursorBar, 1);
  if (cursorSprite != UINT32_MAX) glyphs_.use(cursorSprite, frame_);
  if (preeditCaret_) glyphs_.use(caretSprite, frame_);
  markGlyphs();
  if (glyphs_.hasMissing()) {
    if (JNIEnv* env = currentEnv()) {
      glyphs_.resolve(env, *font_, frame_);
      // Ligatures found empty now need their per-column glyphs.
      markGlyphs();
      if (glyphs_.hasMissing()) glyphs_.resolve(env, *font_, frame_);
    }
  }

  for (const FrameRow& frameRow : frameRows_) {
    for (const CachedBackground& bg : frameRow.row->backgrounds) {
      batches_.backgrounds.push_back(
          {bg.col, static_cast<int16_t>(frameRow.viewportY), bg.span, 0, bg.color});
    }
  }
  blockCursor_ = cursor.block;
  if (cursor.block) {
    batches_.backgrounds.push_back({static_cast<int16_t>(cursor_.col),
                                    static_cast<int16_t>(cursor_.row), cursor_.span, 0,
                                    cursor_.color});
  }
  for (const FrameRow& frameRow : frameRows_) emitRow(*frameRow.row, frameRow.viewportY);
  if (cursorSprite != UINT32_MAX) {
    emitGlyph({static_cast<int16_t>(cursor_.col), cursor_.span, 0, cursorSprite, 0, cursor_.color},
              cursor_.row, cursor_.color);
  }

  if (preeditCells_.empty()) return;
  const uint32_t bg = pack(colors_.background);
  const uint32_t fg = pack(colors_.foreground);
  const uint32_t underline = glyphs_.sprite(Sprite::UnderlineSingle, 1);
  for (const PreeditCell& cell : preeditCells_) {
    batches_.backgrounds.push_back({cell.col, cell.row, cell.width, 0, bg});
    emitGlyph({cell.col, cell.width, 0, cell.glyph, 0, fg}, cell.row, fg);
    for (int16_t k = 0; k < cell.width; ++k) {
      emitGlyph({static_cast<int16_t>(cell.col + k), 1, 0, underline, 0, fg}, cell.row, fg);
    }
  }
  if (preeditCaret_) {
    emitGlyph({preeditCaret_->first, 1, 0, caretSprite, 0, cursor_.color}, preeditCaret_->second,
              cursor_.color);
  }
}

// Mirrors the priority of ghostty's renderer/cursor.zig; the preedit draws its
// own caret instead.
NativeRenderer::CursorDraw NativeRenderer::cursorDraw(bool blinkVisible) const {
  if (!cursor_.present || !preedit_.empty()) return {};
  if (cursor_.passwordInput) return {false, Sprite::CursorLock};
  if (!cursor_.visible) return {};
  if (!focused_) return {false, Sprite::CursorHollow};
  if (cursor_.blinking && !blinkVisible) return {};
  switch (cursor_.style) {
    case GHOSTTY_CURSOR_STYLE_BAR:
      return {false, Sprite::CursorBar};
    case GHOSTTY_CURSOR_STYLE_UNDERLINE:
      return {false, Sprite::CursorUnderline};
    case GHOSTTY_CURSOR_STYLE_BLOCK_HOLLOW:
      return {false, Sprite::CursorHollow};
    default:
      return {true, std::nullopt};
  }
}

void NativeRenderer::emitRow(const CachedRow& row, int32_t viewportY) {
  const bool blockCursorRow = blockCursor_ && cursor_.row == viewportY;
  const int32_t blockStart = cursor_.col;
  const int32_t blockEnd = cursor_.col + cursor_.span;
  const uint32_t blockTextColor = cursor_.textColor;
  const auto colorAt = [=](int32_t col, uint32_t color) {
    return blockCursorRow && col >= blockStart && col < blockEnd ? blockTextColor : color;
  };
  for (const CachedGlyph& glyph : row.glyphs) {
    if (glyph.ligature == 0) {
      if (hiddenByPreedit(glyph.col, viewportY)) continue;
      emitGlyph(glyph, viewportY, colorAt(glyph.col, glyph.color));
      continue;
    }
    const GlyphEntry& entry = glyphs_.entry(glyph.glyph);
    const int32_t cellWidth = glyphs_.metrics().cellWidth;
    for (uint8_t k = 0; k < glyph.ligature; ++k) {
      const CachedGlyph& single = row.fallbacks[glyph.fallback + k];
      if (hiddenByPreedit(single.col, viewportY)) continue;
      const uint32_t color = colorAt(single.col, single.color);
      if (entry.state != GlyphState::Resident) {
        emitGlyph(single, viewportY, color);
        continue;
      }
      // Column k shows its slice of the run; the outer slices keep the ink
      // that overhangs the run.
      const int32_t cellLeft = k * cellWidth;
      const int32_t cellRight = cellLeft + cellWidth;
      const int32_t left = k == 0 ? entry.left : std::max<int32_t>(cellLeft, entry.left);
      const int32_t right = k + 1 == glyph.ligature
                                ? entry.left + entry.region.width
                                : std::min<int32_t>(cellRight, entry.left + entry.region.width);
      if (right <= left) continue;
      emitInstance(entry, single.col, viewportY, left - cellLeft, left - entry.left, right - left,
                   color);
    }
  }
  for (const CachedGlyph& decoration : row.decorations) {
    if (hiddenByPreedit(decoration.col, viewportY)) continue;
    emitGlyph(decoration, viewportY, colorAt(decoration.col, decoration.color));
  }
}

void NativeRenderer::emitGlyph(const CachedGlyph& glyph, int32_t viewportY, uint32_t color) {
  const GlyphEntry& entry = glyphs_.entry(glyph.glyph);
  if (entry.state != GlyphState::Resident) return;
  emitInstance(entry, glyph.col, viewportY, entry.left, 0, entry.region.width, color);
}

void NativeRenderer::emitInstance(const GlyphEntry& entry, int32_t col, int32_t row,
                                  int32_t offsetX, int32_t atlasOffsetX, int32_t width,
                                  uint32_t color) {
  GlyphInstance instance{static_cast<int16_t>(col),
                         static_cast<int16_t>(row),
                         static_cast<int16_t>(offsetX),
                         entry.top,
                         static_cast<uint16_t>(entry.region.x + atlasOffsetX),
                         entry.region.y,
                         static_cast<uint16_t>(width),
                         entry.region.height,
                         entry.region.layer,
                         0,
                         color};
  (entry.color ? batches_.colorGlyphs : batches_.coverageGlyphs).push_back(instance);
}

}  // namespace ghostty_android
