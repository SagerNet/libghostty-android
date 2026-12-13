#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <vector>

namespace ghostty_android {

enum class ChunkKind : uint8_t {
  Output,
  // Parsed like Output, with every terminal side effect dropped.
  Replay,
  // Carries an exit code instead of bytes, ordered after the output queued before it.
  Exit,
};

struct RingFront {
  ChunkKind kind;
  const uint8_t* data;
  size_t length;
  int32_t exitCode;
};

// FIFO of 16 KiB pages with a free-page pool, used under NativeSession::queueMutex_.
// The bytes returned by front() stay valid until the matching consume(), even
// across discardOutput(), so the consumer parses them without holding the lock.
// Mutators return true when backlogged() changed.
class ByteRing {
 public:
  static constexpr size_t kPageBytes = 16 * 1024;
  static constexpr size_t kHighWaterBytes = 4 * 1024 * 1024;
  static constexpr size_t kLowWaterBytes = 1 * 1024 * 1024;

  ByteRing() = default;
  ByteRing(const ByteRing&) = delete;
  ByteRing& operator=(const ByteRing&) = delete;

  bool push(ChunkKind kind, const uint8_t* data, size_t length);
  void pushExit(int32_t exitCode);

  bool empty() const { return segments_.empty(); }
  // Requires !empty(). The segment is limited to maxLength bytes and one page.
  RingFront front(size_t maxLength);
  // Consumes the segment returned by the last front(); length is 0 for Exit.
  bool consume(size_t length);

  bool backlogged() const { return backlogged_; }

  // Drops all queued bytes except the in-flight front segment; Exit markers are kept.
  bool discardOutput();
  // Stops reporting the backlog for the rest of the ring's life.
  bool releaseForExit();

 private:
  struct Page {
    uint8_t data[kPageBytes];
    size_t used = 0;
  };
  struct Segment {
    ChunkKind kind;
    size_t length;
    int32_t exitCode;
  };

  std::unique_ptr<Page> takePage();
  void recyclePage(std::unique_ptr<Page> page);

  std::deque<std::unique_ptr<Page>> pages_;
  std::vector<std::unique_ptr<Page>> freePages_;
  std::deque<Segment> segments_;
  size_t readOffset_ = 0;
  size_t inFlight_ = 0;
  size_t pendingBytes_ = 0;
  bool backlogged_ = false;
  bool exitReleased_ = false;
};

}  // namespace ghostty_android
