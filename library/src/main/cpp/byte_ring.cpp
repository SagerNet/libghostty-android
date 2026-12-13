#include "byte_ring.h"

#include <algorithm>
#include <cstring>

namespace ghostty_android {

namespace {

constexpr size_t kMaxFreePages = 64;

}  // namespace

std::unique_ptr<ByteRing::Page> ByteRing::takePage() {
  if (freePages_.empty()) return std::unique_ptr<Page>(new Page);
  std::unique_ptr<Page> page = std::move(freePages_.back());
  freePages_.pop_back();
  return page;
}

void ByteRing::recyclePage(std::unique_ptr<Page> page) {
  if (freePages_.size() >= kMaxFreePages) return;
  page->used = 0;
  freePages_.push_back(std::move(page));
}

bool ByteRing::push(ChunkKind kind, const uint8_t* data, size_t length) {
  if (length == 0) return false;
  if (!segments_.empty() && segments_.back().kind == kind) {
    segments_.back().length += length;
  } else {
    segments_.push_back({kind, length, 0});
  }
  pendingBytes_ += length;
  while (length > 0) {
    if (pages_.empty() || pages_.back()->used == kPageBytes) pages_.push_back(takePage());
    Page& page = *pages_.back();
    const size_t n = std::min(length, kPageBytes - page.used);
    memcpy(page.data + page.used, data, n);
    page.used += n;
    data += n;
    length -= n;
  }
  if (backlogged_ || exitReleased_ || pendingBytes_ < kHighWaterBytes) return false;
  backlogged_ = true;
  return true;
}

void ByteRing::pushExit(int32_t exitCode) { segments_.push_back({ChunkKind::Exit, 0, exitCode}); }

RingFront ByteRing::front(size_t maxLength) {
  const Segment& segment = segments_.front();
  if (segment.kind == ChunkKind::Exit) return {ChunkKind::Exit, nullptr, 0, segment.exitCode};
  const Page& page = *pages_.front();
  inFlight_ = std::min({segment.length, page.used - readOffset_, maxLength});
  return {segment.kind, page.data + readOffset_, inFlight_, 0};
}

bool ByteRing::consume(size_t length) {
  Segment& segment = segments_.front();
  if (segment.kind == ChunkKind::Exit) {
    segments_.pop_front();
    return false;
  }
  inFlight_ = 0;
  segment.length -= length;
  if (segment.length == 0) segments_.pop_front();
  pendingBytes_ -= length;
  readOffset_ += length;
  Page& page = *pages_.front();
  if (readOffset_ == page.used) {
    readOffset_ = 0;
    if (pages_.size() > 1) {
      recyclePage(std::move(pages_.front()));
      pages_.pop_front();
    } else {
      page.used = 0;
    }
  }
  if (!backlogged_ || pendingBytes_ > kLowWaterBytes) return false;
  backlogged_ = false;
  return true;
}

bool ByteRing::discardOutput() {
  std::deque<Segment> kept;
  if (inFlight_ > 0) kept.push_back({segments_.front().kind, inFlight_, 0});
  for (const Segment& segment : segments_) {
    if (segment.kind == ChunkKind::Exit) kept.push_back(segment);
  }
  segments_.swap(kept);
  const size_t keepPages = inFlight_ > 0 ? 1 : 0;
  while (pages_.size() > keepPages) {
    recyclePage(std::move(pages_.back()));
    pages_.pop_back();
  }
  if (keepPages > 0) {
    pages_.front()->used = readOffset_ + inFlight_;
  } else {
    readOffset_ = 0;
  }
  pendingBytes_ = inFlight_;
  const bool changed = backlogged_;
  backlogged_ = false;
  return changed;
}

bool ByteRing::releaseForExit() {
  exitReleased_ = true;
  const bool changed = backlogged_;
  backlogged_ = false;
  return changed;
}

}  // namespace ghostty_android
