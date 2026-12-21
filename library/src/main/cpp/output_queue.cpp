#include "output_queue.h"

#include <cstring>

#include "include/ghostty_android.h"

namespace ghostty_android {

namespace {

struct FeedSlot {
  uint32_t generation = 0;
  std::shared_ptr<OutputQueue> queue;
};

Mutex registryMutex;
std::vector<FeedSlot> slots GUARDED_BY(registryMutex);

std::shared_ptr<OutputQueue> lookupFeed(uint64_t handle) {
  MutexLock lock(registryMutex);
  const auto index = static_cast<uint32_t>(handle);
  if (index >= slots.size()) return nullptr;
  const FeedSlot& slot = slots[index];
  return slot.generation == handle >> 32 ? slot.queue : nullptr;
}

}

int64_t registerFeed(const std::shared_ptr<OutputQueue>& queue) {
  MutexLock lock(registryMutex);
  size_t index = 0;
  while (index < slots.size() && slots[index].queue) ++index;
  if (index == slots.size()) slots.emplace_back();
  FeedSlot& slot = slots[index];
  if (++slot.generation == 0) ++slot.generation;
  slot.queue = queue;
  return static_cast<int64_t>((uint64_t{slot.generation} << 32) | index);
}

void unregisterFeed(int64_t handle) {
  MutexLock lock(registryMutex);
  slots[static_cast<uint32_t>(handle)].queue.reset();
}

void OutputQueue::feed(const uint8_t* data, size_t length, bool replay) {
  feed(replay, length, [&](uint8_t* dest, size_t count) {
    memcpy(dest, data, count);
    data += count;
  });
}

}

extern "C" void ghostty_android_session_feed(int64_t handle, const uint8_t* data, size_t len) {
  if (auto queue = ghostty_android::lookupFeed(handle)) queue->feed(data, len, false);
}
