#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <variant>
#include <vector>

namespace ghostty_android {

struct ByteChunk {
  bool replay;
  const uint8_t* data;
  size_t length;
};

struct ExitChunk {
  int32_t exitCode;
};

using RingChunk = std::variant<ByteChunk, ExitChunk>;

class ByteRing {
 public:
  static constexpr size_t kPageBytes = 16 * 1024;
  static constexpr size_t kHighWaterBytes = 4 * 1024 * 1024;
  static constexpr size_t kLowWaterBytes = 1 * 1024 * 1024;

  template <typename Copy>
  void push(bool replay, size_t length, Copy copy) {
    if (length == 0) return;
    auto* bytes = segments_.empty() ? nullptr : std::get_if<Bytes>(&segments_.back());
    if (bytes && bytes->replay == replay) {
      bytes->length += length;
    } else {
      segments_.emplace_back(Bytes{replay, length});
    }
    pendingBytes_ += length;
    while (length > 0) {
      if (pages_.empty() || pages_.back()->used == kPageBytes) pages_.push_back(takePage());
      Page& page = *pages_.back();
      const size_t n = std::min(length, kPageBytes - page.used);
      copy(page.data + page.used, n);
      page.used += n;
      length -= n;
    }
    if (!exitReleased_ && pendingBytes_ >= kHighWaterBytes) backlogged_ = true;
  }

  void pushExit(int32_t exitCode);
  bool empty() const { return segments_.empty(); }
  std::optional<RingChunk> front(size_t maxLength);
  void consume();
  bool backlogged() const { return backlogged_; }
  void discardOutput();
  void releaseForExit();

 private:
  struct Page {
    uint8_t data[kPageBytes];
    size_t used = 0;
  };
  struct Bytes {
    bool replay;
    size_t length;
  };
  using Segment = std::variant<Bytes, ExitChunk>;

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

}
