#pragma once

#include <cstdint>
#include <vector>

namespace ghostty_android {

struct CellMetrics {
  int32_t cellWidth;
  int32_t cellHeight;
  int32_t baseline;
  int32_t underlinePosition;
  int32_t underlineThickness;
  int32_t strikethroughPosition;
  int32_t strikethroughThickness;
  float capHeight;
};

enum class Sprite : uint8_t {
  UnderlineSingle,
  UnderlineDouble,
  UnderlineCurly,
  UnderlineDotted,
  UnderlineDashed,
  Strikethrough,
  Overline,
  CursorBlock,
  CursorHollow,
  CursorBar,
  CursorUnderline,
  CursorLock,
};

inline constexpr int kSpriteCount = static_cast<int>(Sprite::CursorLock) + 1;

// Coverage trimmed to the drawn pixels; empty (width or height 0) when nothing
// is drawn.
struct SpriteBitmap {
  int32_t width = 0;
  int32_t height = 0;
  // Top-left of the bitmap relative to the top-left of the first cell; may be
  // negative or extend past the cells.
  int32_t left = 0;
  int32_t top = 0;
  // One coverage byte per pixel, rows tightly packed.
  std::vector<uint8_t> pixels;
};

// Code points drawn by drawCodepoint instead of a font.
bool isProceduralCodepoint(uint32_t codepoint);

// `cellSpan` is the number of cells covered: 2 for wide characters and for the
// cursor over a wide character. Decorations are drawn per cell (span 1).
SpriteBitmap drawCodepoint(uint32_t codepoint, int32_t cellSpan, const CellMetrics& metrics);
SpriteBitmap drawSprite(Sprite sprite, int32_t cellSpan, const CellMetrics& metrics);

}  // namespace ghostty_android
