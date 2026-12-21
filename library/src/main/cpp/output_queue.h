#pragma once

#include <chrono>
#include <condition_variable>
#include <memory>

#include "byte_ring.h"
#include "thread_annotations.h"

namespace ghostty_android {

struct OutputQueue {
  Mutex mutex;
  std::condition_variable_any changed;
  ByteRing ring GUARDED_BY(mutex);
  bool stopping GUARDED_BY(mutex) = false;
  bool searchPending GUARDED_BY(mutex) = false;
  bool compressRequested GUARDED_BY(mutex) = false;
  bool visible GUARDED_BY(mutex) = false;
  std::chrono::steady_clock::time_point lastOutput GUARDED_BY(mutex);
  std::optional<std::chrono::steady_clock::time_point> compressDeadline GUARDED_BY(mutex);

  template <typename Copy>
  void feed(bool replay, size_t length, Copy copy) EXCLUDES(mutex) {
    bool wake;
    {
      MutexLock lock(mutex);
      if (stopping) return;
      wake = ring.empty();
      ring.push(replay, length, copy);
    }
    if (wake) changed.notify_one();
  }

  void feed(const uint8_t* data, size_t length, bool replay);
};

int64_t registerFeed(const std::shared_ptr<OutputQueue>& queue);
void unregisterFeed(int64_t handle);

}
