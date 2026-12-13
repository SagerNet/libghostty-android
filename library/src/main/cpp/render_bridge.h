#pragma once

#include <ghostty/vt.h>

#include <cstdint>
#include <optional>
#include <vector>

namespace ghostty_android {

// Implemented by the renderer attached to a session. Called by any thread while
// it holds the session's terminalMutex_, so it must not block or lock.
class FrameListener {
 public:
  // The terminal, its render state, the selection, the search matches or the
  // render hold changed.
  virtual void onTerminalChanged() = 0;

 protected:
  ~FrameListener() = default;
};

struct SyncHold {
  bool active;
  // CLOCK_MONOTONIC nanoseconds at which the hold began; 0 when not active.
  int64_t startedNs;
};

// One row-confined part of a search match, in viewport coordinates. Rows of the
// overscan area are included (row < 0 or row >= rows).
struct SearchHighlight {
  int32_t row;
  uint16_t startCol;
  // Exclusive.
  uint16_t endCol;
  bool selected;
};

// Selection colors of the GhosttyTheme set on the session; RGB in the low 24 bits.
struct SelectionColors {
  std::optional<uint32_t> background;
  std::optional<uint32_t> foreground;
};

}  // namespace ghostty_android
