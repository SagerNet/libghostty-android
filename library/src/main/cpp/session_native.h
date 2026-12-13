#pragma once

#include <jni.h>
#include <ghostty/vt.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "byte_ring.h"
#include "render_bridge.h"
#include "thread_annotations.h"

namespace ghostty_android {

enum class FeedKind : uint8_t { Output, Replay };

// Bits of NativeSession::modeFlags(); mirrored by SessionNative.MODE_* in Kotlin.
namespace mode_flags {
inline constexpr int32_t kAlternateScreen = 1 << 0;
inline constexpr int32_t kMouseTracking = 1 << 1;
inline constexpr int32_t kMouseAlternateScroll = 1 << 2;
inline constexpr int32_t kBracketedPaste = 1 << 3;
inline constexpr int32_t kFocusEvents = 1 << 4;
inline constexpr int32_t kViewportAtBottom = 1 << 5;
}  // namespace mode_flags

// Bits of NativeSession::takeUiEvents(); mirrored by SessionNative.UI_EVENT_* in Kotlin.
namespace ui_events {
inline constexpr uint32_t kTitle = 1u << 0;
inline constexpr uint32_t kWorkingDirectory = 1u << 1;
inline constexpr uint32_t kBell = 1u << 2;
inline constexpr uint32_t kProgress = 1u << 3;
inline constexpr uint32_t kBackgroundColor = 1u << 4;
inline constexpr uint32_t kClipboardWrite = 1u << 5;
inline constexpr uint32_t kNotification = 1u << 6;
inline constexpr uint32_t kExit = 1u << 7;
inline constexpr uint32_t kSearch = 1u << 8;
inline constexpr uint32_t kContent = 1u << 9;
}  // namespace ui_events

struct SessionConfig {
  uint16_t columns;
  uint16_t rows;
  uint64_t maxScrollbackBytes;
  std::string reportedVersion;
  std::optional<std::string> terminfoName;
  int32_t cursorStyle;
  bool cursorBlink;
};

// RGB in the low 24 bits.
struct SessionTheme {
  std::optional<uint32_t> foreground;
  std::optional<uint32_t> background;
  std::optional<uint32_t> cursor;
  std::optional<uint32_t> selectionBackground;
  std::optional<uint32_t> selectionForeground;
  std::array<std::optional<uint32_t>, 256> palette;
};

struct KeyInput {
  int32_t androidKeyCode;
  GhosttyKeyAction action;
  int32_t androidMetaState;
  uint32_t unshiftedCodepoint;
  std::string_view utf8;
  bool composing;
};

struct MouseInput {
  GhosttyMouseAction action;
  // GHOSTTY_MOUSE_BUTTON_UNKNOWN for motion without a button.
  GhosttyMouseButton button;
  // Pixels relative to the top-left of the terminal grid.
  float x;
  float y;
  int32_t androidMetaState;
};

// Viewport coordinates, start before end; rows outside 0..rows-1 are scrolled out.
struct SelectionRange {
  uint16_t startCol;
  int32_t startRow;
  uint16_t endCol;
  int32_t endRow;
};

struct SearchState {
  uint32_t totalMatches;
  std::optional<uint32_t> selectedIndex;
  bool complete;

  bool operator==(const SearchState&) const = default;
};

struct ProgressState {
  GhosttyTerminalProgressState state;
  std::optional<uint8_t> percent;
};

struct Notification {
  std::string title;
  std::string body;
};

struct CursorViewport {
  uint16_t col;
  uint16_t row;
  // The cursor cell is inside the viewport.
  bool inViewport;
  // DECTCEM.
  bool shown;
};

// Upcalls into the GhosttyTerminalSession that owns a NativeSession, made with no
// session lock held. Implemented by session_jni.cpp; any thread.
namespace upcalls {
void uiEvents(jobject owner);
void writePty(jobject owner, std::string_view data);
void backlogChanged(jobject owner, bool backlogged);
// Null denies the read.
std::optional<std::string> clipboardRead(jobject owner, bool granted);
bool clipboardHasText(jobject owner);
}  // namespace upcalls

class NativeSession {
 public:
  // Returns null when the snapshot cannot be decoded.
  static NativeSession* create(JNIEnv* env, jobject owner, const SessionConfig& config,
                               std::span<const uint8_t> snapshot);
  // Stops and joins the Parse thread. No renderer may be attached.
  void destroy(JNIEnv* env) REQUIRES(uiThread);

  // Producer side; any thread. enqueue returns true when the backlog state
  // changed and must be delivered with syncBacklogState() once the caller holds
  // no JNI critical region; feed does both.
  bool enqueue(const uint8_t* data, size_t length, FeedKind kind) EXCLUDES(queueMutex_);
  void feed(const uint8_t* data, size_t length, FeedKind kind) EXCLUDES(queueMutex_);
  void syncBacklogState() EXCLUDES(queueMutex_, backlogNotifyMutex_);
  void enqueueExit(int32_t exitCode) EXCLUDES(queueMutex_);
  void discardPendingOutput() EXCLUDES(queueMutex_);
  void releaseBacklogForExit() EXCLUDES(queueMutex_);

  // Render thread attach point. The previous listener is never called after
  // this returns. Detaching also marks the session hidden.
  void setFrameListener(FrameListener* listener) EXCLUDES(terminalMutex_);
  // Whether the attached renderer is drawing; picks the idle delay before
  // scrollback compression (30 s visible, 5 s hidden). Any thread.
  void setVisible(bool visible) EXCLUDES(queueMutex_);

  // UI thread, lock-free.
  int32_t modeFlags() const;
  CursorViewport cursorViewport() const;
  bool encodeKey(const KeyInput& input, std::string& out) REQUIRES(uiThread);
  bool encodeMouse(const MouseInput& input, std::string& out) REQUIRES(uiThread);
  bool encodeFocus(bool gained, std::string& out) REQUIRES(uiThread);

  // UI thread, short terminalMutex_ sections.
  void resize(uint16_t columns, uint16_t rows, uint32_t cellWidthPx, uint32_t cellHeightPx)
      REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  void scrollViewport(int32_t deltaRows) REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  void scrollToBottom() REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  // Rows are viewport rows; selection endpoints may lie outside the viewport.
  bool selectWord(uint16_t col, int32_t row) REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  bool selectLine(uint16_t col, int32_t row) REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  bool selectAll() REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  bool setSelection(uint16_t anchorCol, int32_t anchorRow, uint16_t col, int32_t row)
      REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  void clearSelection() REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  std::optional<std::string> selectionText() REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  std::optional<SelectionRange> selectionRange() REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  std::optional<std::string> hyperlinkAt(uint16_t col, int32_t row) REQUIRES(uiThread)
      EXCLUDES(terminalMutex_);
  std::optional<std::string> rowText(int32_t row) REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  std::string screenText() EXCLUDES(terminalMutex_);
  std::string transcriptText() EXCLUDES(terminalMutex_);
  // ghostty_terminal_paste output for the current modes; unsafe text is allowed.
  // Only a clipboard paste may become a Kitty paste event (mode 5522), whose
  // follow-up read is served from the system clipboard.
  std::string encodePaste(std::string_view text, bool fromClipboard) REQUIRES(uiThread)
      EXCLUDES(terminalMutex_);
  void setTheme(const SessionTheme& theme) EXCLUDES(terminalMutex_);
  // Returns the color scheme report to send when the program subscribed to it.
  std::string setColorScheme(bool dark) EXCLUDES(terminalMutex_);
  void setCursorStyle(int32_t style, bool blink) EXCLUDES(terminalMutex_);
  // Resident page and image bytes of both screens.
  uint64_t memoryUsage() EXCLUDES(terminalMutex_);
  // Compresses scrollback on the Parse thread until done; returns immediately.
  void compressScrollback() EXCLUDES(queueMutex_);
  std::optional<std::vector<uint8_t>> encodeSnapshot() EXCLUDES(terminalMutex_);

  // Search: one per session, created by the first needle. The Parse thread
  // ticks it and raises ui_events::kSearch when searchState() changes.
  // An empty needle idles the search; nullopt frees it.
  void setSearchNeedle(std::optional<std::string_view> needle) REQUIRES(uiThread)
      EXCLUDES(terminalMutex_);
  void selectSearchMatch(bool next) REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  SearchState searchState() const EXCLUDES(eventMutex_);

  // UI event gate. GhosttyTerminalSession.onNativeUiEvents runs when the gate
  // opens; the main thread takes the accumulated bits, which closes the gate,
  // then reads the payloads below.
  uint32_t takeUiEvents() REQUIRES(uiThread);
  std::string title() const EXCLUDES(eventMutex_);
  std::string workingDirectory() const EXCLUDES(eventMutex_);
  std::optional<ProgressState> progress() const EXCLUDES(eventMutex_);
  // ARGB.
  uint32_t effectiveBackgroundColor() const EXCLUDES(eventMutex_);
  std::optional<std::string> takeClipboardWrite() EXCLUDES(eventMutex_);
  std::optional<Notification> takeNotification() EXCLUDES(eventMutex_);
  std::optional<int32_t> exitCode() const EXCLUDES(eventMutex_);
  // ui_events::kContent is raised only while enabled.
  void setContentEventsEnabled(bool enabled);
  // While disabled, clipboard writes are denied (OSC 5522 answers EPERM).
  void setClipboardWriteEnabled(bool enabled);

 private:
  friend class FrameAccess;
  friend class RenderStateAccess;

  struct EncoderSet {
    GhosttyKeyEncoder key = nullptr;
    GhosttyMouseEncoder mouse = nullptr;
  };

  struct EventState {
    std::string title;
    std::string workingDirectory;
    std::optional<ProgressState> progress;
    uint32_t background = 0xFF000000u;
    std::optional<std::string> clipboardWrite;
    std::deque<Notification> notifications;
    std::optional<int32_t> exitCode;
    SearchState search{0, std::nullopt, true};
  };

  NativeSession() = default;

  void parseLoop();
  void parseBatch() REQUIRES(parseThread_) EXCLUDES(terminalMutex_, queueMutex_);
  void tickSearch() REQUIRES(parseThread_) EXCLUDES(terminalMutex_, searchMutex_, queueMutex_);
  void compressStep(bool requested) REQUIRES(parseThread_) EXCLUDES(terminalMutex_, queueMutex_);

  void lockTerminal() ACQUIRE(terminalMutex_);
  // Publishes the lock-free snapshot, notifies the frame listener, then
  // delivers the protocol replies and UI events collected under the lock.
  void unlockTerminal() RELEASE(terminalMutex_);
  void publishLocked() REQUIRES(terminalMutex_);
  void publishEncodersLocked() REQUIRES(terminalMutex_);
  void raiseUiEvents(uint32_t events);
  // Feeds the live search and queues ui_events::kSearch on state changes.
  GhosttySearchStatus feedSearchLocked() REQUIRES(terminalMutex_, searchMutex_);
  std::optional<int64_t> viewportTopScreenRow() REQUIRES(terminalMutex_);
  bool publishSearchState() REQUIRES(searchMutex_) EXCLUDES(eventMutex_);
  void wakeSearch() EXCLUDES(queueMutex_);
  void resetCompressDeadline() REQUIRES(queueMutex_);

  struct ViewportPoint {
    uint16_t col;
    int32_t row;
  };
  // Viewport rows outside 0..rows-1 resolve through screen coordinates.
  bool gridRef(uint16_t col, int32_t row, GhosttyGridRef& out) REQUIRES(terminalMutex_);
  std::optional<ViewportPoint> viewportPoint(const GhosttyGridRef& ref,
                                             std::optional<int64_t>& topScreenRow)
      REQUIRES(terminalMutex_);
  bool installSelection(const GhosttySelection& selection) REQUIRES(terminalMutex_);
  std::optional<std::string> formatText(const GhosttySelection* selection)
      REQUIRES(terminalMutex_);

  EncoderSet& frontEncoders() REQUIRES(uiThread);
  void applyMouseGeometry(GhosttyMouseEncoder encoder) REQUIRES(uiThread);

  static void onWritePty(GhosttyTerminal, void* userdata, const uint8_t* data, size_t length);
  static void onBell(GhosttyTerminal, void* userdata);
  static GhosttyString onXtversion(GhosttyTerminal, void* userdata);
  static void onTitleChanged(GhosttyTerminal, void* userdata);
  static void onPwdChanged(GhosttyTerminal, void* userdata);
  static bool onSize(GhosttyTerminal, void* userdata, GhosttySizeReportSize* out);
  static bool onColorScheme(GhosttyTerminal, void* userdata, GhosttyColorScheme* out);
  static bool onDeviceAttributes(GhosttyTerminal, void* userdata, GhosttyDeviceAttributes* out);
  static void onClipboardWrite(GhosttyTerminal, void* userdata, const GhosttyClipboardWrite* write);
  static void onClipboardRead(GhosttyTerminal, void* userdata, const GhosttyClipboardRead* read);
  static void onDesktopNotification(GhosttyTerminal, void* userdata,
                                    const GhosttyTerminalDesktopNotification* notification);
  static void onProgressReport(GhosttyTerminal, void* userdata,
                               const GhosttyTerminalProgressReport* report);
  static void onRenderHold(GhosttyTerminal, void* userdata, bool held);

  // Lock order: terminalMutex_, renderStateMutex_, searchMutex_, eventMutex_.
  // queueMutex_ and backlogNotifyMutex_ never wait for another session lock.
  Mutex queueMutex_;
  Mutex terminalMutex_ ACQUIRED_BEFORE(renderStateMutex_, searchMutex_, eventMutex_);
  Mutex renderStateMutex_ ACQUIRED_BEFORE(searchMutex_, eventMutex_);
  Mutex searchMutex_ ACQUIRED_BEFORE(eventMutex_);
  mutable Mutex eventMutex_;
  Mutex backlogNotifyMutex_;

  ThreadRole parseThread_;
  std::thread parser_;
  std::condition_variable_any queueChanged_;
  bool stopping_ GUARDED_BY(queueMutex_) = false;
  ByteRing ring_ GUARDED_BY(queueMutex_);
  bool searchPending_ GUARDED_BY(queueMutex_) = false;
  bool compressRequested_ GUARDED_BY(queueMutex_) = false;
  bool visible_ GUARDED_BY(queueMutex_) = false;
  std::chrono::steady_clock::time_point lastOutput_ GUARDED_BY(queueMutex_);
  std::optional<std::chrono::steady_clock::time_point> compressDeadline_ GUARDED_BY(queueMutex_);
  std::optional<uint64_t> compressedActivity_ GUARDED_BY(parseThread_);

  bool backlogDelivering_ GUARDED_BY(backlogNotifyMutex_) = false;
  bool backlogRecheck_ GUARDED_BY(backlogNotifyMutex_) = false;
  // Only touched by the thread that set backlogDelivering_.
  bool backlogDelivered_ = false;

  GhosttyTerminal terminal_ GUARDED_BY(terminalMutex_) = nullptr;
  FrameListener* frameListener_ GUARDED_BY(terminalMutex_) = nullptr;
  bool frameDirty_ GUARDED_BY(terminalMutex_) = false;
  bool renderFullDirtyPending_ GUARDED_BY(terminalMutex_) = true;
  bool replaying_ GUARDED_BY(terminalMutex_) = false;
  SyncHold syncHold_ GUARDED_BY(terminalMutex_) = {false, 0};
  SelectionColors selectionColors_ GUARDED_BY(terminalMutex_);
  uint64_t viewportJumpGeneration_ GUARDED_BY(terminalMutex_) = 0;
  uint32_t cellWidthPx_ GUARDED_BY(terminalMutex_) = 0;
  uint32_t cellHeightPx_ GUARDED_BY(terminalMutex_) = 0;
  bool colorSchemeDark_ GUARDED_BY(terminalMutex_) = true;
  uint32_t publishedBackground_ GUARDED_BY(terminalMutex_) = 0;
  std::string pendingReplies_ GUARDED_BY(terminalMutex_);
  uint32_t pendingEvents_ GUARDED_BY(terminalMutex_) = 0;
  std::string reportedVersion_;
  // Lets the Parse thread yield between write batches to other lockers.
  std::atomic<int32_t> terminalWaiters_{0};

  GhosttyRenderState renderState_ GUARDED_BY(renderStateMutex_) = nullptr;

  GhosttySearch search_ GUARDED_BY(searchMutex_) = nullptr;
  bool searchHasNeedle_ GUARDED_BY(searchMutex_) = false;

  EventState events_ GUARDED_BY(eventMutex_);

  // Triple-buffered encoders: the terminalMutex_ holder writes options read
  // from the terminal into encoderBack_ and publishes it through
  // encoderLatest_; the UI thread takes the newest set into encoderFront_.
  std::array<EncoderSet, 3> encoderSets_;
  std::atomic<uint8_t> encoderLatest_{1};
  uint8_t encoderBack_ GUARDED_BY(terminalMutex_) = 2;
  uint8_t encoderFront_ GUARDED_BY(uiThread) = 0;
  GhosttyKeyEvent keyEvent_ GUARDED_BY(uiThread) = nullptr;
  GhosttyMouseEvent mouseEvent_ GUARDED_BY(uiThread) = nullptr;
  bool mouseButtonDown_ GUARDED_BY(uiThread) = false;
  uint16_t uiColumns_ GUARDED_BY(uiThread) = 0;
  uint16_t uiRows_ GUARDED_BY(uiThread) = 0;
  uint32_t uiCellWidthPx_ GUARDED_BY(uiThread) = 0;
  uint32_t uiCellHeightPx_ GUARDED_BY(uiThread) = 0;

  std::atomic<int32_t> modeFlags_{0};
  std::atomic<uint64_t> cursorViewport_{0};

  std::atomic<uint32_t> pendingUiEvents_{0};
  std::atomic<bool> uiDispatchScheduled_{false};
  std::atomic<bool> contentEventsEnabled_{false};
  std::atomic<bool> clipboardWriteEnabled_{true};

  jobject owner_ = nullptr;
};

class RenderStateAccess;

// Exclusive terminal access for the render thread. Hold it only for the short
// per-frame section: hold checks, smooth-scroll steps, updateRenderState,
// search highlights and Kitty image reads.
class SCOPED_CAPABILITY FrameAccess {
 public:
  explicit FrameAccess(NativeSession& session) ACQUIRE(session.terminalMutex_);
  ~FrameAccess() RELEASE();
  void release() RELEASE();

  // Mutations are allowed (GHOSTTY_TERMINAL_OPT_MODE,
  // ghostty_terminal_prompt_redraw_end, ghostty_kitty_graphics_* reads).
  GhosttyTerminal terminal() const;

  // DEC 2026. The hold never ends on its own and resizing does not end it
  // (patch 0004); call endSyncHold() once it timed out.
  SyncHold syncHold() const;
  // Turns DEC mode 2026 off and clears the hold.
  void endSyncHold();

  void scrollViewport(int32_t deltaRows);
  // Incremented by every explicit viewport jump not made through
  // scrollViewport above (scroll to bottom, search selection, UI scrolling).
  uint64_t viewportJumpGeneration() const;

  // ghostty_render_state_begin_update; finish with RenderStateAccess::finishUpdate
  // after release(). Skip it while syncHold() is active to keep the held frame.
  void updateRenderState(RenderStateAccess& state);

  // Feeds the search and returns the visible matches; empty without a needle.
  void collectSearchHighlights(std::vector<SearchHighlight>& out);
  SelectionColors selectionColors() const;

  FrameAccess(const FrameAccess&) = delete;
  FrameAccess& operator=(const FrameAccess&) = delete;

 private:
  NativeSession& session_;
  bool held_ = true;
};

// Exclusive render state access. Acquire it after FrameAccess (lock order) and
// release it as soon as the frame's CPU-side data is built, before glyph
// rasterization, GL submission and eglSwapBuffers: the Parse thread takes it
// inside the DEC 2026 hold callback to capture the held frame.
class SCOPED_CAPABILITY RenderStateAccess {
 public:
  explicit RenderStateAccess(NativeSession& session) ACQUIRE(session.renderStateMutex_);
  ~RenderStateAccess() RELEASE();

  GhosttyRenderState state() const;
  // ghostty_render_state_end_update; a no-op without a preceding update.
  void finishUpdate();

  RenderStateAccess(const RenderStateAccess&) = delete;
  RenderStateAccess& operator=(const RenderStateAccess&) = delete;

 private:
  NativeSession& session_;
};

}  // namespace ghostty_android
