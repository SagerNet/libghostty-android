#pragma once

#include <jni.h>
#include <ghostty/vt.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "output_queue.h"
#include "render_bridge.h"
#include "session_abi.h"
#include "thread_annotations.h"

namespace ghostty_android {

struct SessionConfig {
  uint16_t columns;
  uint16_t rows;
  uint64_t maxScrollbackBytes;
  std::string reportedVersion;
  std::optional<std::string> terminfoName;
  int32_t cursorStyle;
  bool cursorBlink;
};

struct SessionTheme {
  std::optional<GhosttyColorRgb> foreground;
  std::optional<GhosttyColorRgb> background;
  std::optional<GhosttyColorRgb> cursor;
  std::optional<GhosttyColorRgb> selectionBackground;
  std::optional<GhosttyColorRgb> selectionForeground;
  std::array<std::optional<GhosttyColorRgb>, 256> palette;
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
  GhosttyMouseButton button;
  float x;
  float y;
  int32_t androidMetaState;
};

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
  bool inViewport;
  bool shown;
};

namespace upcalls {
void uiEvents(jobject owner);
void writePty(jobject owner, std::string_view data);
void backlogChanged(jobject owner, bool backlogged);
std::optional<std::string> clipboardRead(jobject owner);
bool clipboardHasText(jobject owner);
}

class NativeSession {
 public:
  static std::shared_ptr<NativeSession> create(JNIEnv* env, jobject owner, const SessionConfig& config);
  static std::shared_ptr<NativeSession> restore(JNIEnv* env, jobject owner,
                                                std::span<const uint8_t> snapshot,
                                                std::string version, std::optional<std::string> terminfo);
  ~NativeSession();
  void close() REQUIRES(uiThread);

  int64_t feedHandle() const { return feedHandle_; }
  OutputQueue& outputQueue() { return *queue_; }
  void enqueueExit(int32_t exitCode) EXCLUDES(queue_->mutex);
  void discardPendingOutput() EXCLUDES(queue_->mutex);
  void releaseBacklogForExit() EXCLUDES(queue_->mutex);

  void setFrameSignal(std::shared_ptr<FrameSignal> signal) EXCLUDES(terminalMutex_);
  void copyKittyImages(std::span<const KittyImageRequest> requests, KittyPixelBatch& batch)
      EXCLUDES(terminalMutex_, renderStateMutex_);
  void setVisible(bool visible) EXCLUDES(queue_->mutex);

  int32_t modeFlags() const;
  CursorViewport cursorViewport() const;
  bool encodeKey(const KeyInput& input, std::string& out) REQUIRES(uiThread);
  bool encodeMouse(const MouseInput& input, std::string& out) REQUIRES(uiThread);
  bool encodeFocus(bool gained, std::string& out) REQUIRES(uiThread);

  std::string resize(uint16_t columns, uint16_t rows, uint32_t cellWidthPx, uint32_t cellHeightPx)
      REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  void scrollViewport(int32_t deltaRows) REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  void scrollToBottom() REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  std::optional<SelectionRange> selectWord(uint16_t col, int32_t row, bool drag)
      REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  std::optional<SelectionRange> selectLine(uint16_t col, int32_t row)
      REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  std::optional<SelectionRange> selectAll() REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  std::optional<SelectionRange> beginSelectionDrag(bool moveStart)
      REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  bool beginCellSelectionDrag(uint16_t col, int32_t row) REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  std::optional<SelectionRange> extendSelectionDrag(uint16_t col, int32_t row, int32_t scrollRows)
      REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  void endSelectionDrag() REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  void clearSelection() REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  std::optional<std::string> selectionText() REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  std::optional<SelectionRange> selectionRange() REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  std::optional<std::string> hyperlinkAt(uint16_t col, int32_t row) REQUIRES(uiThread)
      EXCLUDES(terminalMutex_);
  std::optional<std::string> rowText(int32_t row) REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  std::string screenText() EXCLUDES(terminalMutex_);
  std::string transcriptText() EXCLUDES(terminalMutex_);
  std::string encodePaste(std::string_view text, GhosttyPasteSource source) REQUIRES(uiThread)
      EXCLUDES(terminalMutex_);
  void setTheme(const SessionTheme& theme) EXCLUDES(terminalMutex_);
  std::string setColorScheme(bool dark) EXCLUDES(terminalMutex_);
  void setCursorStyle(int32_t style, bool blink) EXCLUDES(terminalMutex_);
  uint64_t memoryUsage() EXCLUDES(terminalMutex_);
  void compressScrollback() EXCLUDES(queue_->mutex);
  std::optional<std::vector<uint8_t>> encodeSnapshot() EXCLUDES(terminalMutex_);

  void setSearchNeedle(std::string_view needle) REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  void closeSearch() REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  void selectSearchMatch(bool next) REQUIRES(uiThread) EXCLUDES(terminalMutex_);
  SearchState searchState() const EXCLUDES(eventMutex_);

  uint32_t takeUiEvents() REQUIRES(uiThread);
  std::string title() const EXCLUDES(eventMutex_);
  std::string workingDirectory() const EXCLUDES(eventMutex_);
  std::optional<ProgressState> progress() const EXCLUDES(eventMutex_);
  GhosttyColorRgb effectiveBackgroundColor() const EXCLUDES(eventMutex_);
  std::optional<std::string> takeClipboardWrite() EXCLUDES(eventMutex_);
  std::optional<Notification> takeNotification() EXCLUDES(eventMutex_);
  std::optional<int32_t> exitCode() const EXCLUDES(eventMutex_);
  void setContentEventsEnabled(bool enabled);
  void setClipboardReadPolicy(int32_t policy) { clipboardReadPolicy_.store(policy); }
  void setClipboardWriteEnabled(bool enabled);

 private:
  friend class CapturedFrame;

  struct EncoderSet {
    GhosttyKeyEncoder key = nullptr;
    GhosttyMouseEncoder mouse = nullptr;
  };

  struct EventState {
    std::string title;
    std::string workingDirectory;
    std::optional<ProgressState> progress;
    GhosttyColorRgb background{};
    std::optional<std::string> clipboardWrite;
    std::deque<Notification> notifications;
    std::optional<int32_t> exitCode;
    SearchState search{0, std::nullopt, true};
  };

  NativeSession() = default;
  static std::shared_ptr<NativeSession> init(JNIEnv* env, jobject owner, GhosttyTerminal terminal,
                                             std::string version, const std::optional<std::string>& terminfo);

  void parseLoop();
  void parseBatch() REQUIRES(parseThread_) EXCLUDES(terminalMutex_, queue_->mutex);
  void tickSearch() REQUIRES(parseThread_) EXCLUDES(terminalMutex_, searchMutex_, queue_->mutex);
  void compressStep(bool requested) REQUIRES(parseThread_) EXCLUDES(terminalMutex_, queue_->mutex);

  void lockTerminal() ACQUIRE(terminalMutex_);
  std::string unlockTerminal() RELEASE(terminalMutex_);
  void beginRenderStateUpdateLocked() REQUIRES(terminalMutex_, renderStateMutex_);
  void stepViewportLocked(ViewportScroller& scroller, int32_t cellHeight, float deltaPx,
                          int64_t nowNs) REQUIRES(terminalMutex_);
  std::optional<int64_t> evaluateHoldsLocked(int64_t nowNs, bool canHold) REQUIRES(terminalMutex_);
  std::optional<int64_t> tickKittyAnimationLocked(int64_t nowNs) REQUIRES(terminalMutex_);
  void collectSearchHighlightsLocked(std::vector<SearchHighlight>& out) REQUIRES(terminalMutex_);
  void publishLocked() REQUIRES(terminalMutex_);
  void publishEncodersLocked() REQUIRES(terminalMutex_);
  void raiseUiEvents(uint32_t events);
  GhosttySearchStatus feedSearchLocked() REQUIRES(terminalMutex_, searchMutex_);
  std::optional<int64_t> viewportTopScreenRow() REQUIRES(terminalMutex_);
  bool publishSearchState() REQUIRES(searchMutex_) EXCLUDES(eventMutex_);
  void wakeSearch() EXCLUDES(queue_->mutex);
  void resetCompressDeadline() REQUIRES(queue_->mutex);

  struct ViewportPoint {
    uint16_t col;
    int32_t row;
  };
  bool gridRef(uint16_t col, int32_t row, GhosttyGridRef& out) REQUIRES(terminalMutex_);
  std::optional<ViewportPoint> viewportPoint(const GhosttyGridRef& ref,
                                             std::optional<int64_t>& topScreenRow)
      REQUIRES(terminalMutex_);
  void scrollViewportLocked(int32_t deltaRows) REQUIRES(terminalMutex_);
  bool orderedSelection(GhosttySelection& ordered) REQUIRES(terminalMutex_);
  std::optional<SelectionRange> selectionRangeLocked() REQUIRES(terminalMutex_);
  bool trackAnchor(const GhosttyGridRef& ref, GhosttyTrackedGridRef& anchor) REQUIRES(terminalMutex_);
  void releaseAnchors() REQUIRES(terminalMutex_);
  void clearSelectionLocked() REQUIRES(terminalMutex_);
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

  const std::shared_ptr<OutputQueue> queue_ = std::make_shared<OutputQueue>();
  int64_t feedHandle_ = 0;
  Mutex terminalMutex_ ACQUIRED_BEFORE(renderStateMutex_, searchMutex_, eventMutex_);
  Mutex renderStateMutex_ ACQUIRED_BEFORE(searchMutex_, eventMutex_);
  Mutex searchMutex_ ACQUIRED_BEFORE(eventMutex_);
  mutable Mutex eventMutex_;

  ThreadRole parseThread_;
  std::thread parser_;
  std::optional<uint64_t> compressedActivity_ GUARDED_BY(parseThread_);
  bool backlogDelivered_ GUARDED_BY(parseThread_) = false;

  GhosttyTerminal terminal_ GUARDED_BY(terminalMutex_) = nullptr;
  std::shared_ptr<FrameSignal> frameSignal_ GUARDED_BY(terminalMutex_);
  bool frameDirty_ GUARDED_BY(terminalMutex_) = false;
  bool syncSnapshotPending_ GUARDED_BY(terminalMutex_) = false;
  bool renderFullDirtyPending_ GUARDED_BY(terminalMutex_) = true;
  bool replaying_ GUARDED_BY(terminalMutex_) = false;
  std::optional<int64_t> syncHoldStartedNs_ GUARDED_BY(terminalMutex_);
  std::optional<int64_t> promptHoldStartedNs_ GUARDED_BY(terminalMutex_);
  std::optional<int64_t> promptGraceStartedNs_ GUARDED_BY(terminalMutex_);
  uint64_t promptGeneration_ GUARDED_BY(terminalMutex_) = 0;
  GhosttyTrackedGridRef dragAnchor_ GUARDED_BY(terminalMutex_) = nullptr;
  GhosttyTrackedGridRef wordEnd_ GUARDED_BY(terminalMutex_) = nullptr;
  SelectionColors selectionColors_ GUARDED_BY(terminalMutex_);
  uint64_t viewportJumpGeneration_ GUARDED_BY(terminalMutex_) = 0;
  uint32_t cellWidthPx_ GUARDED_BY(terminalMutex_) = 0;
  uint32_t cellHeightPx_ GUARDED_BY(terminalMutex_) = 0;
  bool colorSchemeDark_ GUARDED_BY(terminalMutex_) = true;
  GhosttyColorRgb publishedBackground_ GUARDED_BY(terminalMutex_){};
  std::string pendingReplies_ GUARDED_BY(terminalMutex_);
  uint32_t pendingEvents_ GUARDED_BY(terminalMutex_) = 0;
  std::string reportedVersion_;
  std::atomic<int32_t> terminalWaiters_{0};

  GhosttyRenderState renderState_ GUARDED_BY(renderStateMutex_) = nullptr;

  GhosttySearch search_ GUARDED_BY(searchMutex_) = nullptr;
  bool searchHasNeedle_ GUARDED_BY(searchMutex_) = false;

  EventState events_ GUARDED_BY(eventMutex_);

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
  std::atomic<int32_t> clipboardReadPolicy_{abi::CLIPBOARD_READ_ASK};
  std::atomic<bool> clipboardWriteEnabled_{true};

  std::atomic<bool> closed_{false};
  jobject owner_ = nullptr;
};

using SessionHandle = std::shared_ptr<NativeSession>;

class SCOPED_CAPABILITY CapturedFrame {
 public:
  CapturedFrame(NativeSession& session, const FrameSignal& signal, int64_t nowNs, bool canHold,
                int32_t cellHeight, ViewportScroller& scroller,
                std::vector<SearchHighlight>& highlights)
      ACQUIRE(session.renderStateMutex_) EXCLUDES(session.terminalMutex_, session.searchMutex_);
  ~CapturedFrame() RELEASE();
  CapturedFrame(const CapturedFrame&) = delete;
  CapturedFrame& operator=(const CapturedFrame&) = delete;

  GhosttyRenderState renderState() const { return renderState_; }
  const SelectionColors& selectionColors() const { return selectionColors_; }
  std::optional<int64_t> holdDeadlineNs() const { return holdDeadlineNs_; }
  std::optional<int64_t> animationDueNs() const { return animationDueNs_; }

 private:
  NativeSession& session_;
  GhosttyRenderState renderState_ = nullptr;
  SelectionColors selectionColors_;
  std::optional<int64_t> holdDeadlineNs_;
  std::optional<int64_t> animationDueNs_;
};

}
