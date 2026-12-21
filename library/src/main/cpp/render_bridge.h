#pragma once

#include <android/looper.h>
#include <ghostty/vt.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace ghostty_android {

class FrameSignal {
 public:
  explicit FrameSignal(ALooper* looper) : looper_(looper) { ALooper_acquire(looper_); }
  ~FrameSignal() { ALooper_release(looper_); }
  FrameSignal(const FrameSignal&) = delete;
  FrameSignal& operator=(const FrameSignal&) = delete;

  void notify() {
    if (!changed_.exchange(true, std::memory_order_acq_rel)) ALooper_wake(looper_);
  }
  bool consume() { return changed_.exchange(false, std::memory_order_acq_rel); }
  bool pending() const { return changed_.load(std::memory_order_relaxed); }

 private:
  ALooper* looper_;
  std::atomic<bool> changed_{false};
};

struct SearchHighlight {
  int32_t row;
  uint16_t startCol;
  uint16_t endCol;
  bool selected;
};

struct SelectionColors {
  std::optional<GhosttyColorRgb> background;
  std::optional<GhosttyColorRgb> foreground;
};

inline bool operator==(GhosttyColorRgb a, GhosttyColorRgb b) {
  return a.r == b.r && a.g == b.g && a.b == b.b;
}

class ViewportScroller {
 public:
  enum class EventKind : uint8_t { Drag, Fling, Release, Stop };
  struct Event {
    EventKind kind;
    float value;
  };
  struct Viewport {
    GhosttyTerminalScreen screen;
    uint64_t offset;
    uint64_t jumpGeneration;
    uint16_t columns;
    uint16_t rows;
    int32_t cellHeight;
    bool operator==(const Viewport&) const = default;
  };

  void apply(const Event& event);
  bool animating() const;
  bool flinging() const { return flingVelocity_ != 0; }
  uint64_t rowOffset() const { return viewport_ ? viewport_->offset : 0; }
  float offsetPx() const { return scrollOffset_; }
  void clearOffset() { scrollOffset_ = 0; }
  float takeDelta(int64_t nowNs, int32_t cellHeightPx);
  int32_t beginStep(const Viewport& before, float deltaPx);
  void finishStep(const GhosttyTerminalScrollbar& after, int32_t requestedRows, int64_t nowNs);

 private:
  void cancelAnimation();

  std::optional<Viewport> viewport_;
  float scrollOffset_ = 0;
  float dragDelta_ = 0;
  float flingVelocity_ = 0;
  int64_t flingLastNs_ = 0;
  bool settling_ = false;
  bool settlePending_ = false;
  int64_t settleStartNs_ = 0;
  float settleDistance_ = 0;
  float settleApplied_ = 0;
};

struct KittyImageRequest {
  uint32_t imageId;
  uint64_t generation;
};

struct PixelBuffer {
  std::unique_ptr<uint8_t[]> data;
  size_t capacity = 0;
  uint8_t* reserve(size_t size);
};

struct StagedImage {
  uint32_t imageId;
  uint64_t generation;
  uint32_t width;
  uint32_t height;
  GhosttyKittyImageFormat format;
  PixelBuffer pixels;
};

class KittyPixelBatch {
 public:
  void clear() { count_ = 0; }
  void releaseMemory() {
    images_.clear();
    count_ = 0;
  }
  std::span<const StagedImage> items() const { return {images_.data(), count_}; }
  void append(KittyImageRequest request, uint32_t width, uint32_t height,
              GhosttyKittyImageFormat format, GhosttyString pixels);

 private:
  size_t count_ = 0;
  std::vector<StagedImage> images_;
};

}
