#include "session_native.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace ghostty_android {

namespace {

constexpr int64_t kNsPerMs = 1'000'000;
constexpr int64_t kNsPerSecond = 1'000'000'000;
constexpr int64_t kSyncHoldTimeoutNs = 1000 * kNsPerMs;
constexpr int64_t kPromptHoldTimeoutNs = 500 * kNsPerMs;
constexpr int64_t kPromptInputGraceNs = 50 * kNsPerMs;
constexpr int64_t kMinAnimationIntervalNs = 8 * kNsPerMs;
constexpr int64_t kSettleDurationNs = 120 * kNsPerMs;
constexpr float kFlingDecay = 2.0f;

}

void ViewportScroller::apply(const Event& event) {
  switch (event.kind) {
    case EventKind::Drag:
      settling_ = false;
      settlePending_ = false;
      flingVelocity_ = 0;
      dragDelta_ += event.value;
      break;
    case EventKind::Fling:
      settling_ = false;
      settlePending_ = false;
      flingVelocity_ = event.value;
      flingLastNs_ = 0;
      break;
    case EventKind::Release:
      if (flingVelocity_ == 0) settlePending_ = true;
      break;
    case EventKind::Stop:
      cancelAnimation();
      break;
  }
}

void ViewportScroller::cancelAnimation() {
  flingVelocity_ = 0;
  settling_ = false;
  settlePending_ = false;
}

bool ViewportScroller::animating() const {
  return flingVelocity_ != 0 || settling_ || settlePending_ || dragDelta_ != 0;
}

float ViewportScroller::takeDelta(int64_t nowNs, int32_t cellHeightPx) {
  float delta = std::exchange(dragDelta_, 0.0f);
  const auto cellHeight = static_cast<float>(cellHeightPx);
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

int32_t ViewportScroller::beginStep(const Viewport& before, float deltaPx) {
  if (viewport_ && *viewport_ != before) {
    scrollOffset_ = 0;
    cancelAnimation();
  }
  viewport_ = before;
  if (before.cellHeight <= 0 || deltaPx == 0) return 0;
  const float height = static_cast<float>(before.cellHeight);
  const float total = scrollOffset_ + deltaPx;
  auto steps = static_cast<int32_t>(std::floor(total / height));
  scrollOffset_ = total - steps * height;
  if (height - scrollOffset_ < 0.01f) {
    ++steps;
    scrollOffset_ = 0;
  }
  return steps;
}

void ViewportScroller::finishStep(const GhosttyTerminalScrollbar& after, int32_t requestedRows,
                                  int64_t nowNs) {
  if (static_cast<int64_t>(after.offset) - static_cast<int64_t>(viewport_->offset) != requestedRows) {
    scrollOffset_ = 0;
    cancelAnimation();
  }
  viewport_->offset = after.offset;
  if (after.offset == 0 && scrollOffset_ == 0 && flingVelocity_ < 0) flingVelocity_ = 0;
  if (after.offset + after.len >= after.total) {
    scrollOffset_ = 0;
    if (flingVelocity_ > 0) flingVelocity_ = 0;
    if (settling_ && settleDistance_ > 0) settling_ = false;
  }
  if (settlePending_ && flingVelocity_ == 0 && !settling_) {
    settlePending_ = false;
    if (scrollOffset_ != 0) {
      settling_ = true;
      settleStartNs_ = nowNs;
      settleApplied_ = 0;
      const float height = static_cast<float>(viewport_->cellHeight);
      settleDistance_ = scrollOffset_ < height / 2 ? -scrollOffset_ : height - scrollOffset_;
    }
  }
}

void NativeSession::stepViewportLocked(ViewportScroller& scroller, int32_t cellHeight,
                                       float deltaPx, int64_t nowNs) {
  GhosttyTerminalScrollbar scrollbar{};
  GhosttyTerminalScreen screen = GHOSTTY_TERMINAL_SCREEN_PRIMARY;
  uint16_t columns = 0, rows = 0;
  ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_SCROLLBAR, &scrollbar);
  ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN, &screen);
  ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_COLS, &columns);
  ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_ROWS, &rows);
  const int32_t steps = scroller.beginStep(
      {screen, scrollbar.offset, viewportJumpGeneration_, columns, rows, cellHeight}, deltaPx);
  if (steps != 0) {
    GhosttyTerminalScrollViewport behavior{};
    behavior.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_DELTA;
    behavior.value.delta = steps;
    ghostty_terminal_scroll_viewport(terminal_, behavior);
    ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_SCROLLBAR, &scrollbar);
  }
  scroller.finishStep(scrollbar, steps, nowNs);
}

std::optional<int64_t> NativeSession::evaluateHoldsLocked(int64_t nowNs, bool canHold) {
  std::optional<int64_t> deadline;
  if (syncHoldStartedNs_) {
    if (nowNs - *syncHoldStartedNs_ >= kSyncHoldTimeoutNs) {
      GhosttyTerminalModeConfig mode{};
      mode.mode = GHOSTTY_MODE_SYNCHRONIZED_OUTPUT;
      mode.value = false;
      ghostty_terminal_set(terminal_, GHOSTTY_TERMINAL_OPT_MODE, &mode);
      syncHoldStartedNs_.reset();
    } else {
      deadline = *syncHoldStartedNs_ + kSyncHoldTimeoutNs;
    }
  }
  GhosttyTerminalPromptRedraw redraw = GHOSTTY_INIT_SIZED(GhosttyTerminalPromptRedraw);
  ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_PROMPT_REDRAW, &redraw);
  if (redraw.state != GHOSTTY_TERMINAL_PROMPT_REDRAW_STATE_NONE) {
    if (!promptHoldStartedNs_) promptHoldStartedNs_ = nowNs;
    if (redraw.generation != promptGeneration_) {
      promptGeneration_ = redraw.generation;
      promptGraceStartedNs_.reset();
    }
    int64_t promptDeadline = *promptHoldStartedNs_ + kPromptHoldTimeoutNs;
    if (redraw.state == GHOSTTY_TERMINAL_PROMPT_REDRAW_STATE_INPUT) {
      if (!promptGraceStartedNs_) promptGraceStartedNs_ = nowNs;
      promptDeadline = std::min(promptDeadline, *promptGraceStartedNs_ + kPromptInputGraceNs);
    }
    if (canHold && nowNs < promptDeadline) {
      return deadline ? std::min(*deadline, promptDeadline) : promptDeadline;
    }
    ghostty_terminal_prompt_redraw_end(terminal_);
  }
  promptHoldStartedNs_.reset();
  promptGraceStartedNs_.reset();
  return deadline;
}

std::optional<int64_t> NativeSession::tickKittyAnimationLocked(int64_t nowNs) {
  GhosttyKittyGraphics graphics = nullptr;
  if (ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_KITTY_GRAPHICS, &graphics) !=
          GHOSTTY_SUCCESS ||
      graphics == nullptr || nowNs < 0) {
    return std::nullopt;
  }
  uint64_t storageGeneration = 0;
  if (ghostty_kitty_graphics_get(graphics, GHOSTTY_KITTY_GRAPHICS_DATA_GENERATION,
                                 &storageGeneration) != GHOSTTY_SUCCESS ||
      storageGeneration == 0) {
    return std::nullopt;
  }
  uint64_t nextMs = 0;
  if (ghostty_kitty_graphics_animation_tick(graphics, uint64_t(nowNs / kNsPerMs), &nextMs) !=
      GHOSTTY_SUCCESS) {
    return std::nullopt;
  }
  constexpr uint64_t kMaxMs = uint64_t(std::numeric_limits<int64_t>::max() / kNsPerMs);
  const int64_t dueNs = nextMs > kMaxMs ? std::numeric_limits<int64_t>::max()
                                        : int64_t(nextMs) * kNsPerMs;
  return std::max(dueNs, nowNs + kMinAnimationIntervalNs);
}

void NativeSession::copyKittyImages(std::span<const KittyImageRequest> requests,
                                    KittyPixelBatch& batch) {
  batch.clear();
  if (requests.empty()) return;
  lockTerminal();
  GhosttyKittyGraphics graphics = nullptr;
  if (ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_KITTY_GRAPHICS, &graphics) ==
          GHOSTTY_SUCCESS &&
      graphics != nullptr) {
    static constexpr GhosttyKittyGraphicsImageData kKeys[] = {
        GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_GENERATION,
        GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_WIDTH,
        GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_HEIGHT,
        GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_FORMAT,
        GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_PIXELS,
    };
    constexpr size_t kKeyCount = sizeof(kKeys) / sizeof(kKeys[0]);

    for (const KittyImageRequest& request : requests) {
      GhosttyKittyGraphicsImage image = ghostty_kitty_graphics_image(graphics, request.imageId);
      if (image == nullptr) continue;
      uint64_t generation = 0;
      uint32_t width = 0, height = 0;
      GhosttyKittyImageFormat format{};
      GhosttyString pixels{};
      void* values[] = {&generation, &width, &height, &format, &pixels};
      static_assert(sizeof(values) / sizeof(values[0]) == kKeyCount);
      if (ghostty_kitty_graphics_image_get_multi(image, kKeyCount, kKeys, values, nullptr) !=
              GHOSTTY_SUCCESS ||
          generation != request.generation) {
        continue;
      }
      batch.append(request, width, height, format, pixels);
    }
  }
  terminalMutex_.unlock();
}

void NativeSession::beginRenderStateUpdateLocked() {
  if (renderFullDirtyPending_) {
    const GhosttyRenderStateDirty full = GHOSTTY_RENDER_STATE_DIRTY_FULL;
    ghostty_render_state_set(renderState_, GHOSTTY_RENDER_STATE_OPT_DIRTY, &full);
    renderFullDirtyPending_ = false;
  }
  syncSnapshotPending_ = false;
  ghostty_render_state_begin_update(renderState_, terminal_);
}

CapturedFrame::CapturedFrame(NativeSession& session, const FrameSignal& signal, int64_t nowNs,
                             bool canHold, int32_t cellHeight, ViewportScroller& scroller,
                             std::vector<SearchHighlight>& highlights)
    : session_(session) {
  const float deltaPx = scroller.takeDelta(nowNs, cellHeight);
  session.lockTerminal();
  if (session.frameSignal_.get() != &signal) {
    session.terminalMutex_.unlock();
    session.renderStateMutex_.lock();
    return;
  }
  session.stepViewportLocked(scroller, cellHeight, deltaPx, nowNs);
  holdDeadlineNs_ = session.evaluateHoldsLocked(nowNs, canHold);
  animationDueNs_ = session.tickKittyAnimationLocked(nowNs);
  session.renderStateMutex_.lock();
  renderState_ = session.renderState_;
  const bool update = !holdDeadlineNs_ || session.syncSnapshotPending_;
  if (update) session.beginRenderStateUpdateLocked();
  session.collectSearchHighlightsLocked(highlights);
  selectionColors_ = session.selectionColors_;
  session.unlockTerminal();
  if (update) ghostty_render_state_end_update(renderState_);
}

CapturedFrame::~CapturedFrame() { session_.renderStateMutex_.unlock(); }

}
