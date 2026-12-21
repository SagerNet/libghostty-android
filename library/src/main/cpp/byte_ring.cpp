#include "byte_ring.h"

#include <utility>

namespace ghostty_android {

namespace {

constexpr size_t kMaxFreePages = 64;

}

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

void ByteRing::pushExit(int32_t exitCode) { segments_.emplace_back(ExitChunk{exitCode}); }

std::optional<RingChunk> ByteRing::front(size_t maxLength) {
  if (empty()) return std::nullopt;
  const auto& segment = segments_.front();
  if (auto* exit = std::get_if<ExitChunk>(&segment)) return *exit;
  const auto& bytes = std::get<Bytes>(segment);
  const Page& page = *pages_.front();
  inFlight_ = std::min({bytes.length, page.used - readOffset_, maxLength});
  return ByteChunk{bytes.replay, page.data + readOffset_, inFlight_};
}

void ByteRing::consume() {
  auto* bytes = std::get_if<Bytes>(&segments_.front());
  if (!bytes) {
    segments_.pop_front();
    return;
  }
  const size_t length = std::exchange(inFlight_, 0);
  bytes->length -= length;
  if (bytes->length == 0) segments_.pop_front();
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
  if (pendingBytes_ <= kLowWaterBytes) backlogged_ = false;
}

void ByteRing::discardOutput() {
  std::deque<Segment> kept;
  if (inFlight_ > 0) kept.emplace_back(Bytes{std::get<Bytes>(segments_.front()).replay, inFlight_});
  for (const Segment& segment : segments_) {
    if (std::holds_alternative<ExitChunk>(segment)) kept.push_back(segment);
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
  backlogged_ = false;
}

void ByteRing::releaseForExit() {
  exitReleased_ = true;
  backlogged_ = false;
}

}
