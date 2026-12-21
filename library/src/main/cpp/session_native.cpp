#include "session_native.h"

#include <android/input.h>
#include <android/keycodes.h>
#include <android/log.h>
#include <pthread.h>
#include <time.h>

#include <algorithm>
#include <climits>
#include <cstring>
#include <utility>

#include "jni_util.h"

namespace ghostty_android {

namespace {

using Clock = std::chrono::steady_clock;

constexpr size_t kParseBatchBytes = 64 * 1024;
constexpr uint64_t kKittyImageStorageBytes = 128ull * 1024 * 1024;
constexpr size_t kContinuationMaxBytes = 8 * 1024 * 1024;
constexpr size_t kMaxNotifications = 16;
constexpr int kSearchTicksPerSlice = 64;
constexpr int kWaiterYields = 8;
constexpr auto kVisibleIdleCompressDelay = std::chrono::seconds(30);
constexpr auto kHiddenIdleCompressDelay = std::chrono::seconds(5);
constexpr GhosttyColorRgb kDefaultForeground{255, 255, 255};
constexpr GhosttyColorRgb kDefaultBackground{};

constexpr uint8_t kEncoderIndexMask = 0x3;
constexpr uint8_t kEncoderFresh = 0x4;

int64_t monotonicNs() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

GhosttyString ghosttyString(std::string_view value) {
  return {reinterpret_cast<const uint8_t*>(value.data()), value.size()};
}

std::string_view stringView(GhosttyString value) {
  return {reinterpret_cast<const char*>(value.ptr), value.len};
}

bool modeEnabled(GhosttyTerminal terminal, GhosttyMode mode) {
  GhosttyTerminalModeConfig config{};
  config.mode = mode;
  return ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_MODE, &config) == GHOSTTY_SUCCESS &&
         config.value;
}

bool sameRef(const GhosttyGridRef& a, const GhosttyGridRef& b) {
  return a.node == b.node && a.x == b.x && a.y == b.y;
}

uint32_t firstCodepoint(std::string_view utf8) {
  if (utf8.empty()) return 0;
  const auto* p = reinterpret_cast<const uint8_t*>(utf8.data());
  const size_t length = utf8.size();
  if (p[0] < 0x80) return p[0];
  if ((p[0] & 0xE0) == 0xC0 && length >= 2) return ((p[0] & 0x1F) << 6) | (p[1] & 0x3F);
  if ((p[0] & 0xF0) == 0xE0 && length >= 3) {
    return ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
  }
  if ((p[0] & 0xF8) == 0xF0 && length >= 4) {
    return ((p[0] & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F);
  }
  return 0;
}

GhosttyKey mapKey(int32_t keyCode) {
  if (keyCode >= AKEYCODE_A && keyCode <= AKEYCODE_Z) {
    return static_cast<GhosttyKey>(GHOSTTY_KEY_A + (keyCode - AKEYCODE_A));
  }
  if (keyCode >= AKEYCODE_0 && keyCode <= AKEYCODE_9) {
    return static_cast<GhosttyKey>(GHOSTTY_KEY_DIGIT_0 + (keyCode - AKEYCODE_0));
  }
  if (keyCode >= AKEYCODE_NUMPAD_0 && keyCode <= AKEYCODE_NUMPAD_9) {
    return static_cast<GhosttyKey>(GHOSTTY_KEY_NUMPAD_0 + (keyCode - AKEYCODE_NUMPAD_0));
  }
  if (keyCode >= AKEYCODE_F1 && keyCode <= AKEYCODE_F12) {
    return static_cast<GhosttyKey>(GHOSTTY_KEY_F1 + (keyCode - AKEYCODE_F1));
  }
  switch (keyCode) {
    case AKEYCODE_GRAVE: return GHOSTTY_KEY_BACKQUOTE;
    case AKEYCODE_BACKSLASH: return GHOSTTY_KEY_BACKSLASH;
    case AKEYCODE_LEFT_BRACKET: return GHOSTTY_KEY_BRACKET_LEFT;
    case AKEYCODE_RIGHT_BRACKET: return GHOSTTY_KEY_BRACKET_RIGHT;
    case AKEYCODE_COMMA: return GHOSTTY_KEY_COMMA;
    case AKEYCODE_EQUALS: return GHOSTTY_KEY_EQUAL;
    case AKEYCODE_MINUS: return GHOSTTY_KEY_MINUS;
    case AKEYCODE_PERIOD: return GHOSTTY_KEY_PERIOD;
    case AKEYCODE_APOSTROPHE: return GHOSTTY_KEY_QUOTE;
    case AKEYCODE_SEMICOLON: return GHOSTTY_KEY_SEMICOLON;
    case AKEYCODE_SLASH: return GHOSTTY_KEY_SLASH;
    case AKEYCODE_ALT_LEFT: return GHOSTTY_KEY_ALT_LEFT;
    case AKEYCODE_ALT_RIGHT: return GHOSTTY_KEY_ALT_RIGHT;
    case AKEYCODE_DEL: return GHOSTTY_KEY_BACKSPACE;
    case AKEYCODE_CAPS_LOCK: return GHOSTTY_KEY_CAPS_LOCK;
    case AKEYCODE_CTRL_LEFT: return GHOSTTY_KEY_CONTROL_LEFT;
    case AKEYCODE_CTRL_RIGHT: return GHOSTTY_KEY_CONTROL_RIGHT;
    case AKEYCODE_ENTER: return GHOSTTY_KEY_ENTER;
    case AKEYCODE_META_LEFT: return GHOSTTY_KEY_META_LEFT;
    case AKEYCODE_META_RIGHT: return GHOSTTY_KEY_META_RIGHT;
    case AKEYCODE_SHIFT_LEFT: return GHOSTTY_KEY_SHIFT_LEFT;
    case AKEYCODE_SHIFT_RIGHT: return GHOSTTY_KEY_SHIFT_RIGHT;
    case AKEYCODE_SPACE: return GHOSTTY_KEY_SPACE;
    case AKEYCODE_TAB: return GHOSTTY_KEY_TAB;
    case AKEYCODE_FORWARD_DEL: return GHOSTTY_KEY_DELETE;
    case AKEYCODE_MOVE_END: return GHOSTTY_KEY_END;
    case AKEYCODE_MOVE_HOME: return GHOSTTY_KEY_HOME;
    case AKEYCODE_INSERT: return GHOSTTY_KEY_INSERT;
    case AKEYCODE_PAGE_DOWN: return GHOSTTY_KEY_PAGE_DOWN;
    case AKEYCODE_PAGE_UP: return GHOSTTY_KEY_PAGE_UP;
    case AKEYCODE_DPAD_DOWN: return GHOSTTY_KEY_ARROW_DOWN;
    case AKEYCODE_DPAD_LEFT: return GHOSTTY_KEY_ARROW_LEFT;
    case AKEYCODE_DPAD_RIGHT: return GHOSTTY_KEY_ARROW_RIGHT;
    case AKEYCODE_DPAD_UP: return GHOSTTY_KEY_ARROW_UP;
    case AKEYCODE_DPAD_CENTER: return GHOSTTY_KEY_ENTER;
    case AKEYCODE_SYSRQ: return GHOSTTY_KEY_PRINT_SCREEN;
    case AKEYCODE_BREAK: return GHOSTTY_KEY_PAUSE;
    case AKEYCODE_NUM_LOCK: return GHOSTTY_KEY_NUM_LOCK;
    case AKEYCODE_NUMPAD_ADD: return GHOSTTY_KEY_NUMPAD_ADD;
    case AKEYCODE_NUMPAD_COMMA: return GHOSTTY_KEY_NUMPAD_COMMA;
    case AKEYCODE_NUMPAD_DOT: return GHOSTTY_KEY_NUMPAD_DECIMAL;
    case AKEYCODE_NUMPAD_DIVIDE: return GHOSTTY_KEY_NUMPAD_DIVIDE;
    case AKEYCODE_NUMPAD_ENTER: return GHOSTTY_KEY_NUMPAD_ENTER;
    case AKEYCODE_NUMPAD_EQUALS: return GHOSTTY_KEY_NUMPAD_EQUAL;
    case AKEYCODE_NUMPAD_MULTIPLY: return GHOSTTY_KEY_NUMPAD_MULTIPLY;
    case AKEYCODE_NUMPAD_SUBTRACT: return GHOSTTY_KEY_NUMPAD_SUBTRACT;
    case AKEYCODE_ESCAPE: return GHOSTTY_KEY_ESCAPE;
    default: return GHOSTTY_KEY_UNIDENTIFIED;
  }
}

GhosttyMods mapMods(int32_t metaState) {
  GhosttyMods mods = 0;
  if (metaState & AMETA_SHIFT_ON) mods |= GHOSTTY_MODS_SHIFT;
  if (metaState & AMETA_SHIFT_RIGHT_ON) mods |= GHOSTTY_MODS_SHIFT_SIDE;
  if (metaState & AMETA_CTRL_ON) mods |= GHOSTTY_MODS_CTRL;
  if (metaState & AMETA_CTRL_RIGHT_ON) mods |= GHOSTTY_MODS_CTRL_SIDE;
  if (metaState & AMETA_ALT_ON) mods |= GHOSTTY_MODS_ALT;
  if (metaState & AMETA_ALT_RIGHT_ON) mods |= GHOSTTY_MODS_ALT_SIDE;
  if (metaState & AMETA_META_ON) mods |= GHOSTTY_MODS_SUPER;
  if (metaState & AMETA_META_RIGHT_ON) mods |= GHOSTTY_MODS_SUPER_SIDE;
  if (metaState & AMETA_CAPS_LOCK_ON) mods |= GHOSTTY_MODS_CAPS_LOCK;
  if (metaState & AMETA_NUM_LOCK_ON) mods |= GHOSTTY_MODS_NUM_LOCK;
  return mods;
}

bool pasteRead(void* userdata, GhosttyString, GhosttyWriter writer) {
  const auto* text = static_cast<const std::string_view*>(userdata);
  if (text->empty()) return true;
  return writer.write(writer.userdata, reinterpret_cast<const uint8_t*>(text->data()),
                      text->size());
}

GhosttyTerminal decodeSnapshot(std::span<const uint8_t> snapshot) {
  GhosttySnapshotDecoder decoder = nullptr;
  GhosttyResult result =
      ghostty_snapshot_decoder_new_buf(nullptr, &decoder, snapshot.data(), snapshot.size());
  GhosttyTerminal terminal = nullptr;
  if (result == GHOSTTY_SUCCESS) {
    const bool enabled = true;
    ghostty_snapshot_decoder_set(decoder, GHOSTTY_SNAPSHOT_DECODER_OPT_MAX_CONTINUATION_BYTES,
                                 &kContinuationMaxBytes);
    ghostty_snapshot_decoder_set(decoder, GHOSTTY_SNAPSHOT_DECODER_OPT_RETAIN_CONTINUATION,
                                 &enabled);
    ghostty_snapshot_decoder_set(decoder, GHOSTTY_SNAPSHOT_DECODER_OPT_COMPRESS_HISTORY,
                                 &enabled);
    ghostty_snapshot_decoder_set(decoder, GHOSTTY_SNAPSHOT_DECODER_OPT_KITTY_IMAGE_STORAGE_LIMIT,
                                 &kKittyImageStorageBytes);
    result = ghostty_snapshot_decoder_decode(decoder, &terminal);
  }
  ghostty_snapshot_decoder_free(decoder);
  if (result != GHOSTTY_SUCCESS) {
    __android_log_print(ANDROID_LOG_WARN, kLogTag, "failed to decode snapshot: %d", result);
    return nullptr;
  }
  return terminal;
}

GhosttyTerminal newTerminal(const SessionConfig& config) {
  GhosttyTerminal terminal = nullptr;
  if (ghostty_terminal_new(nullptr, &terminal, config.columns, config.rows) != GHOSTTY_SUCCESS) {
    __android_log_print(ANDROID_LOG_ERROR, kLogTag, "failed to create terminal");
    return nullptr;
  }
  const size_t scrollbackBytes = static_cast<size_t>(config.maxScrollbackBytes);
  ghostty_terminal_set(terminal, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_BYTES, &scrollbackBytes);
  ghostty_terminal_set(terminal, GHOSTTY_TERMINAL_OPT_COLOR_FOREGROUND, &kDefaultForeground);
  ghostty_terminal_set(terminal, GHOSTTY_TERMINAL_OPT_COLOR_BACKGROUND, &kDefaultBackground);
  const auto style = static_cast<GhosttyCursorStyle>(config.cursorStyle);
  ghostty_terminal_set(terminal, GHOSTTY_TERMINAL_OPT_DEFAULT_CURSOR_STYLE, &style);
  ghostty_terminal_set(terminal, GHOSTTY_TERMINAL_OPT_DEFAULT_CURSOR_BLINK, &config.cursorBlink);
  return terminal;
}

}

std::shared_ptr<NativeSession> NativeSession::create(JNIEnv* env, jobject owner,
                                                      const SessionConfig& config) {
  return init(env, owner, newTerminal(config), config.reportedVersion, config.terminfoName);
}

std::shared_ptr<NativeSession> NativeSession::restore(JNIEnv* env, jobject owner,
                                                     std::span<const uint8_t> snapshot,
                                                     std::string version, std::optional<std::string> terminfo) {
  return init(env, owner, decodeSnapshot(snapshot), std::move(version), terminfo);
}

NO_THREAD_SAFETY_ANALYSIS std::shared_ptr<NativeSession> NativeSession::init(
    JNIEnv* env, jobject owner, GhosttyTerminal terminal, std::string version,
    const std::optional<std::string>& terminfo) {
  if (terminal == nullptr) return nullptr;

  auto session = std::shared_ptr<NativeSession>(new NativeSession());
  session->terminal_ = terminal;
  session->reportedVersion_ = std::move(version);

  bool created = ghostty_render_state_new(nullptr, &session->renderState_) == GHOSTTY_SUCCESS &&
                 ghostty_key_event_new(nullptr, &session->keyEvent_) == GHOSTTY_SUCCESS &&
                 ghostty_mouse_event_new(nullptr, &session->mouseEvent_) == GHOSTTY_SUCCESS;
  for (EncoderSet& set : session->encoderSets_) {
    created = created && ghostty_key_encoder_new(nullptr, &set.key) == GHOSTTY_SUCCESS &&
              ghostty_mouse_encoder_new(nullptr, &set.mouse) == GHOSTTY_SUCCESS;
  }
  if (!created) {
    __android_log_print(ANDROID_LOG_ERROR, kLogTag, "failed to create terminal session");
    return nullptr;
  }

  const GhosttyRenderStateOverscan overscan{0, 1};
  ghostty_render_state_set(session->renderState_, GHOSTTY_RENDER_STATE_OPT_OVERSCAN, &overscan);
  const bool trackLastCell = true;
  for (EncoderSet& set : session->encoderSets_) {
    ghostty_mouse_encoder_set(set.mouse, GHOSTTY_MOUSE_ENCODER_OPT_TRACK_LAST_CELL,
                              &trackLastCell);
  }

  const auto setCallback = [terminal](GhosttyTerminalOption option, auto callback) {
    ghostty_terminal_set(terminal, option, reinterpret_cast<const void*>(callback));
  };
  ghostty_terminal_set(terminal, GHOSTTY_TERMINAL_OPT_USERDATA, session.get());
  setCallback(GHOSTTY_TERMINAL_OPT_WRITE_PTY, &NativeSession::onWritePty);
  setCallback(GHOSTTY_TERMINAL_OPT_BELL, &NativeSession::onBell);
  setCallback(GHOSTTY_TERMINAL_OPT_XTVERSION, &NativeSession::onXtversion);
  setCallback(GHOSTTY_TERMINAL_OPT_TITLE_CHANGED, &NativeSession::onTitleChanged);
  setCallback(GHOSTTY_TERMINAL_OPT_PWD_CHANGED, &NativeSession::onPwdChanged);
  setCallback(GHOSTTY_TERMINAL_OPT_SIZE, &NativeSession::onSize);
  setCallback(GHOSTTY_TERMINAL_OPT_COLOR_SCHEME, &NativeSession::onColorScheme);
  setCallback(GHOSTTY_TERMINAL_OPT_DEVICE_ATTRIBUTES, &NativeSession::onDeviceAttributes);
  setCallback(GHOSTTY_TERMINAL_OPT_CLIPBOARD_WRITE, &NativeSession::onClipboardWrite);
  setCallback(GHOSTTY_TERMINAL_OPT_CLIPBOARD_READ, &NativeSession::onClipboardRead);
  setCallback(GHOSTTY_TERMINAL_OPT_DESKTOP_NOTIFICATION, &NativeSession::onDesktopNotification);
  setCallback(GHOSTTY_TERMINAL_OPT_PROGRESS_REPORT, &NativeSession::onProgressReport);
  setCallback(GHOSTTY_TERMINAL_OPT_RENDER_HOLD, &NativeSession::onRenderHold);
  ghostty_terminal_set(terminal, GHOSTTY_TERMINAL_OPT_KITTY_IMAGE_STORAGE_LIMIT,
                       &kKittyImageStorageBytes);
  ghostty_terminal_set(terminal, GHOSTTY_TERMINAL_OPT_CONTINUATION_MAX_BYTES,
                       &kContinuationMaxBytes);
  if (terminfo) {
    const GhosttyString name = ghosttyString(*terminfo);
    ghostty_terminal_set(terminal, GHOSTTY_TERMINAL_OPT_TERMINFO_NAME, &name);
  }

  if (modeEnabled(terminal, GHOSTTY_MODE_SYNCHRONIZED_OUTPUT)) {
    session->syncHoldStartedNs_ = monotonicNs();
  }

  session->owner_ = env->NewGlobalRef(owner);

  GhosttyString text{};
  if (ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_TITLE, &text) == GHOSTTY_SUCCESS) {
    session->events_.title.assign(stringView(text));
  }
  if (ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_PWD, &text) == GHOSTTY_SUCCESS) {
    session->events_.workingDirectory.assign(stringView(text));
  }
  session->publishLocked();
  session->publishEncodersLocked();
  session->pendingEvents_ = 0;
  session->feedHandle_ = registerFeed(session->queue_);
  session->parser_ = std::thread(&NativeSession::parseLoop, session.get());
  return session;
}

void NativeSession::close() {
  unregisterFeed(feedHandle_);
  closed_.store(true, std::memory_order_release);
  {
    MutexLock lock(queue_->mutex);
    queue_->ring.releaseForExit();
    queue_->stopping = true;
  }
  queue_->changed.notify_all();
  parser_.join();
  MutexLock lock(terminalMutex_);
  frameSignal_.reset();
  releaseAnchors();
}

NativeSession::~NativeSession() {
  ghostty_search_free(search_);
  for (EncoderSet& set : encoderSets_) {
    ghostty_mouse_encoder_free(set.mouse);
    ghostty_key_encoder_free(set.key);
  }
  ghostty_mouse_event_free(mouseEvent_);
  ghostty_key_event_free(keyEvent_);
  ghostty_render_state_free(renderState_);
  ghostty_terminal_free(terminal_);
  if (owner_) currentEnv()->DeleteGlobalRef(owner_);
}

void NativeSession::enqueueExit(int32_t exitCode) {
  bool wasEmpty;
  {
    MutexLock lock(queue_->mutex);
    wasEmpty = queue_->ring.empty();
    queue_->ring.pushExit(exitCode);
  }
  if (wasEmpty) queue_->changed.notify_one();
}

void NativeSession::discardPendingOutput() {
  bool changed;
  {
    MutexLock lock(queue_->mutex);
    changed = queue_->ring.backlogged();
    queue_->ring.discardOutput();
  }
  if (changed) queue_->changed.notify_one();
}

void NativeSession::releaseBacklogForExit() {
  bool changed;
  {
    MutexLock lock(queue_->mutex);
    changed = queue_->ring.backlogged();
    queue_->ring.releaseForExit();
  }
  if (changed) queue_->changed.notify_one();
}

void NativeSession::parseLoop() {
  parseThread_.assertCurrent();
  pthread_setname_np(pthread_self(), "ghostty-parse");
  currentEnv();
  for (;;) {
    bool backlogChanged = false;
    bool output = false;
    bool search = false;
    bool compress = false;
    bool compressRequested = false;
    queue_->mutex.lock();
    for (;;) {
      if (queue_->ring.backlogged() != backlogDelivered_) {
        backlogDelivered_ = queue_->ring.backlogged();
        backlogChanged = true;
        break;
      }
      if (queue_->stopping) {
        queue_->mutex.unlock();
        return;
      }
      if (!queue_->ring.empty()) {
        output = true;
        break;
      }
      if (queue_->searchPending) {
        search = true;
        break;
      }
      if (queue_->compressRequested) {
        queue_->compressRequested = false;
        compress = compressRequested = true;
        break;
      }
      if (!queue_->compressDeadline.has_value()) {
        queue_->changed.wait(queue_->mutex);
        continue;
      }
      const Clock::time_point deadline = *queue_->compressDeadline;
      if (Clock::now() >= deadline) {
        queue_->compressDeadline.reset();
        compress = true;
        break;
      }
      queue_->changed.wait_until(queue_->mutex, deadline);
    }
    queue_->mutex.unlock();

    if (backlogChanged) {
      upcalls::backlogChanged(owner_, backlogDelivered_);
    } else if (output) {
      parseBatch();
    } else if (search) {
      tickSearch();
    } else if (compress) {
      compressStep(compressRequested);
    }
  }
}

void NativeSession::parseBatch() {
  size_t parsed = 0;
  lockTerminal();
  while (parsed < kParseBatchBytes) {
    std::optional<RingChunk> front;
    {
      MutexLock lock(queue_->mutex);
      front = queue_->ring.front(kParseBatchBytes - parsed);
    }
    if (!front) break;
    if (const auto* bytes = std::get_if<ByteChunk>(&*front)) {
      replaying_ = bytes->replay;
      ghostty_terminal_vt_write(terminal_, bytes->data, bytes->length);
      replaying_ = false;
      parsed += bytes->length;
    } else {
      MutexLock lock(eventMutex_);
      events_.exitCode = std::get<ExitChunk>(*front).exitCode;
      pendingEvents_ |= abi::UI_EVENT_EXIT;
    }
    MutexLock lock(queue_->mutex);
    queue_->ring.consume();
  }
  bool searchIncomplete = false;
  if (parsed > 0) {
    frameDirty_ = true;
    if (contentEventsEnabled_.load(std::memory_order_relaxed)) {
      pendingEvents_ |= abi::UI_EVENT_CONTENT;
    }
    publishEncodersLocked();
    MutexLock lock(searchMutex_);
    if (search_ != nullptr && searchHasNeedle_) {
      searchIncomplete = feedSearchLocked() != GHOSTTY_SEARCH_STATUS_COMPLETE;
    }
  }
  const auto replies = unlockTerminal();
  if (!replies.empty()) upcalls::writePty(owner_, replies);
  if (searchIncomplete) wakeSearch();
  if (parsed > 0) {
    MutexLock lock(queue_->mutex);
    queue_->lastOutput = Clock::now();
    resetCompressDeadline();
  }
  for (int i = 0; i < kWaiterYields && terminalWaiters_.load(std::memory_order_relaxed) > 0; i++) {
    std::this_thread::yield();
  }
}

void NativeSession::tickSearch() {
  {
    MutexLock lock(queue_->mutex);
    queue_->searchPending = false;
  }
  for (int i = 0; i < kSearchTicksPerSlice; i++) {
    GhosttySearchStatus status = GHOSTTY_SEARCH_STATUS_COMPLETE;
    bool changed;
    {
      MutexLock lock(searchMutex_);
      if (search_ == nullptr || !searchHasNeedle_) return;
      ghostty_search_tick(search_, &status);
      changed = publishSearchState();
    }
    if (changed) raiseUiEvents(abi::UI_EVENT_SEARCH);
    if (status == GHOSTTY_SEARCH_STATUS_FEED_REQUIRED) {
      lockTerminal();
      {
        MutexLock lock(searchMutex_);
        status = search_ != nullptr && searchHasNeedle_ ? feedSearchLocked()
                                                        : GHOSTTY_SEARCH_STATUS_COMPLETE;
      }
      frameDirty_ = true;
      unlockTerminal();
    }
    if (status == GHOSTTY_SEARCH_STATUS_COMPLETE) return;
    MutexLock lock(queue_->mutex);
    if (!queue_->ring.empty() || queue_->stopping) {
      queue_->searchPending = true;
      return;
    }
  }
  wakeSearch();
}

void NativeSession::compressStep(bool requested) {
  GhosttyTerminalCompressionResult result = GHOSTTY_TERMINAL_COMPRESSION_RESULT_COMPLETE;
  uint64_t activity = 0;
  lockTerminal();
  ghostty_terminal_compression_activity(terminal_, &activity);
  if (requested || compressedActivity_ != activity) {
    ghostty_terminal_compress(terminal_, GHOSTTY_TERMINAL_COMPRESSION_MODE_INCREMENTAL, &result);
    if (result != GHOSTTY_TERMINAL_COMPRESSION_RESULT_PENDING) {
      ghostty_terminal_compression_activity(terminal_, &activity);
    }
  }
  unlockTerminal();
  if (result != GHOSTTY_TERMINAL_COMPRESSION_RESULT_PENDING) {
    compressedActivity_ = activity;
    return;
  }
  MutexLock lock(queue_->mutex);
  if (requested) {
    queue_->compressRequested = true;
  } else {
    queue_->compressDeadline = Clock::now();
  }
}

void NativeSession::resetCompressDeadline() {
  const auto delay = queue_->visible ? Clock::duration(kVisibleIdleCompressDelay)
                                     : Clock::duration(kHiddenIdleCompressDelay);
  queue_->compressDeadline = queue_->lastOutput + delay;
}

void NativeSession::wakeSearch() {
  {
    MutexLock lock(queue_->mutex);
    queue_->searchPending = true;
  }
  queue_->changed.notify_one();
}

void NativeSession::compressScrollback() {
  {
    MutexLock lock(queue_->mutex);
    queue_->compressRequested = true;
  }
  queue_->changed.notify_one();
}

void NativeSession::setVisible(bool visible) {
  {
    MutexLock lock(queue_->mutex);
    if (queue_->visible == visible) return;
    queue_->visible = visible;
    if (!queue_->compressDeadline.has_value()) return;
    resetCompressDeadline();
  }
  queue_->changed.notify_one();
}

void NativeSession::lockTerminal() {
  terminalWaiters_.fetch_add(1, std::memory_order_relaxed);
  terminalMutex_.lock();
  terminalWaiters_.fetch_sub(1, std::memory_order_relaxed);
}

std::string NativeSession::unlockTerminal() {
  publishLocked();
  auto signal = std::exchange(frameDirty_, false) ? frameSignal_ : nullptr;
  std::string replies;
  replies.swap(pendingReplies_);
  const uint32_t events = std::exchange(pendingEvents_, 0);
  terminalMutex_.unlock();
  if (closed_.load(std::memory_order_acquire)) return {};
  if (signal) signal->notify();
  if (events != 0) raiseUiEvents(events);
  return replies;
}

void NativeSession::publishLocked() {
  int32_t flags = 0;
  GhosttyTerminalScreen screen = GHOSTTY_TERMINAL_SCREEN_PRIMARY;
  if (ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN, &screen) ==
          GHOSTTY_SUCCESS &&
      screen == GHOSTTY_TERMINAL_SCREEN_ALTERNATE) {
    flags |= abi::MODE_ALTERNATE_SCREEN;
  }
  bool mouseTracking = false;
  ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_MOUSE_TRACKING, &mouseTracking);
  if (mouseTracking) flags |= abi::MODE_MOUSE_TRACKING;
  if (modeEnabled(terminal_, GHOSTTY_MODE_MOUSE_ALTERNATE_SCROLL)) {
    flags |= abi::MODE_MOUSE_ALTERNATE_SCROLL;
  }
  if (modeEnabled(terminal_, GHOSTTY_MODE_BRACKETED_PASTE)) flags |= abi::MODE_BRACKETED_PASTE;
  if (modeEnabled(terminal_, GHOSTTY_MODE_FOCUS_EVENT)) flags |= abi::MODE_FOCUS_EVENTS;
  bool atBottom = true;
  ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_VIEWPORT_ACTIVE, &atBottom);
  if (atBottom) flags |= abi::MODE_VIEWPORT_AT_BOTTOM;
  modeFlags_.store(flags, std::memory_order_release);

  uint16_t cursorX = 0;
  uint16_t cursorY = 0;
  uint16_t rows = 0;
  bool shown = false;
  ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_CURSOR_X, &cursorX);
  ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_CURSOR_Y, &cursorY);
  ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_ROWS, &rows);
  ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_CURSOR_VISIBLE, &shown);
  int64_t row = cursorY;
  if (!atBottom) {
    GhosttyTerminalScrollbar scrollbar{};
    if (ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_SCROLLBAR, &scrollbar) ==
        GHOSTTY_SUCCESS) {
      row = static_cast<int64_t>(scrollbar.total - scrollbar.len) + cursorY -
            static_cast<int64_t>(scrollbar.offset);
    }
  }
  const bool inViewport = row >= 0 && row < rows;
  cursorViewport_.store(static_cast<uint64_t>(cursorX) |
                            (static_cast<uint64_t>(inViewport ? row : 0) << 16) |
                            (static_cast<uint64_t>(inViewport) << 32) |
                            (static_cast<uint64_t>(shown) << 33),
                        std::memory_order_release);

  GhosttyColorRgb background{};
  const GhosttyColorRgb effectiveBackground =
      ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_COLOR_BACKGROUND, &background) ==
              GHOSTTY_SUCCESS
          ? background
          : kDefaultBackground;
  if (effectiveBackground != publishedBackground_) {
    publishedBackground_ = effectiveBackground;
    MutexLock lock(eventMutex_);
    events_.background = effectiveBackground;
    pendingEvents_ |= abi::UI_EVENT_BACKGROUND_COLOR;
  }
}

void NativeSession::publishEncodersLocked() {
  EncoderSet& back = encoderSets_[encoderBack_];
  ghostty_key_encoder_set_from_terminal(back.key, terminal_);
  ghostty_mouse_encoder_set_from_terminal(back.mouse, terminal_);
  encoderBack_ = encoderLatest_.exchange(static_cast<uint8_t>(encoderBack_ | kEncoderFresh),
                                         std::memory_order_acq_rel) &
                 kEncoderIndexMask;
}

void NativeSession::raiseUiEvents(uint32_t events) {
  if (closed_.load(std::memory_order_acquire)) return;
  pendingUiEvents_.fetch_or(events, std::memory_order_acq_rel);
  if (!uiDispatchScheduled_.exchange(true, std::memory_order_acq_rel)) upcalls::uiEvents(owner_);
}

void NativeSession::setFrameSignal(std::shared_ptr<FrameSignal> signal) {
  const bool attached = signal != nullptr;
  lockTerminal();
  frameSignal_ = std::move(signal);
  syncSnapshotPending_ = attached && syncHoldStartedNs_.has_value();
  renderFullDirtyPending_ = true;
  terminalMutex_.unlock();
  if (!attached) setVisible(false);
}

NO_THREAD_SAFETY_ANALYSIS void NativeSession::onWritePty(GhosttyTerminal, void* userdata,
                                                         const uint8_t* data, size_t length) {
  auto* session = static_cast<NativeSession*>(userdata);
  if (session->replaying_) return;
  session->pendingReplies_.append(reinterpret_cast<const char*>(data), length);
}

NO_THREAD_SAFETY_ANALYSIS void NativeSession::onBell(GhosttyTerminal, void* userdata) {
  auto* session = static_cast<NativeSession*>(userdata);
  if (session->replaying_) return;
  session->pendingEvents_ |= abi::UI_EVENT_BELL;
}

GhosttyString NativeSession::onXtversion(GhosttyTerminal, void* userdata) {
  return ghosttyString(static_cast<NativeSession*>(userdata)->reportedVersion_);
}

NO_THREAD_SAFETY_ANALYSIS void NativeSession::onTitleChanged(GhosttyTerminal terminal,
                                                             void* userdata) {
  auto* session = static_cast<NativeSession*>(userdata);
  GhosttyString title{};
  ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_TITLE, &title);
  {
    MutexLock lock(session->eventMutex_);
    session->events_.title.assign(stringView(title));
  }
  session->pendingEvents_ |= abi::UI_EVENT_TITLE;
}

NO_THREAD_SAFETY_ANALYSIS void NativeSession::onPwdChanged(GhosttyTerminal terminal,
                                                           void* userdata) {
  auto* session = static_cast<NativeSession*>(userdata);
  GhosttyString pwd{};
  ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_PWD, &pwd);
  {
    MutexLock lock(session->eventMutex_);
    session->events_.workingDirectory.assign(stringView(pwd));
  }
  session->pendingEvents_ |= abi::UI_EVENT_WORKING_DIRECTORY;
}

NO_THREAD_SAFETY_ANALYSIS bool NativeSession::onSize(GhosttyTerminal terminal, void* userdata,
                                                     GhosttySizeReportSize* out) {
  auto* session = static_cast<NativeSession*>(userdata);
  if (session->cellWidthPx_ == 0 || session->cellHeightPx_ == 0) return false;
  ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_ROWS, &out->rows);
  ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_COLS, &out->columns);
  out->cell_width = session->cellWidthPx_;
  out->cell_height = session->cellHeightPx_;
  return true;
}

NO_THREAD_SAFETY_ANALYSIS bool NativeSession::onColorScheme(GhosttyTerminal, void* userdata,
                                                            GhosttyColorScheme* out) {
  *out = static_cast<NativeSession*>(userdata)->colorSchemeDark_ ? GHOSTTY_COLOR_SCHEME_DARK
                                                                 : GHOSTTY_COLOR_SCHEME_LIGHT;
  return true;
}

bool NativeSession::onDeviceAttributes(GhosttyTerminal, void*, GhosttyDeviceAttributes* out) {
  out->primary.conformance_level = GHOSTTY_DA_CONFORMANCE_VT220;
  out->primary.features[0] = GHOSTTY_DA_FEATURE_ANSI_COLOR;
  out->primary.num_features = 1;
  out->secondary.device_type = GHOSTTY_DA_DEVICE_TYPE_VT220;
  out->secondary.firmware_version = 10;
  out->secondary.rom_cartridge = 0;
  out->tertiary.unit_id = 0;
  return true;
}

NO_THREAD_SAFETY_ANALYSIS void NativeSession::onClipboardWrite(GhosttyTerminal, void* userdata,
                                                               const GhosttyClipboardWrite* write) {
  auto* session = static_cast<NativeSession*>(userdata);
  if (session->replaying_ || !session->clipboardWriteEnabled_.load(std::memory_order_relaxed) ||
      write->location != GHOSTTY_CLIPBOARD_LOCATION_STANDARD) {
    return;
  }
  std::optional<std::string> text;
  if (write->contents_len == 0) text.emplace();
  for (size_t i = 0; i < write->contents_len && !text.has_value(); i++) {
    const GhosttyClipboardContent& content = write->contents[i];
    if (stringView(content.mime).starts_with("text/")) text.emplace(stringView(content.data));
  }
  if (!text.has_value()) return;
  {
    MutexLock lock(session->eventMutex_);
    session->events_.clipboardWrite = std::move(text);
  }
  session->pendingEvents_ |= abi::UI_EVENT_CLIPBOARD_WRITE;
  GhosttyClipboardWriteReply reply{};
  reply.size = sizeof(reply);
  reply.result = GHOSTTY_CLIPBOARD_WRITE_RESULT_SUCCESS;
  write->reply(write, &reply);
}

NO_THREAD_SAFETY_ANALYSIS void NativeSession::onClipboardRead(GhosttyTerminal, void* userdata,
                                                              const GhosttyClipboardRead* read) {
  auto* session = static_cast<NativeSession*>(userdata);
  if (session->replaying_ || session->closed_.load(std::memory_order_acquire)) return;
  GhosttyClipboardReadReply reply{};
  reply.size = sizeof(reply);
  reply.result = GHOSTTY_CLIPBOARD_READ_RESULT_SUCCESS;

  static constexpr std::string_view kTextPlain = "text/plain";
  const GhosttyString available = ghosttyString(kTextPlain);
  if (read->list && upcalls::clipboardHasText(session->owner_)) {
    reply.available = &available;
    reply.available_len = 1;
  }

  const GhosttyString* textMime = nullptr;
  for (size_t i = 0; i < read->mimes_len; i++) {
    if (stringView(read->mimes[i]).starts_with("text/")) {
      textMime = &read->mimes[i];
      break;
    }
  }
  std::optional<std::string> text;
  GhosttyClipboardContent content{};
  if (textMime != nullptr) {
    if (!read->granted) {
      const auto policy = session->clipboardReadPolicy_.load();
      if (policy == abi::CLIPBOARD_READ_ASK) {
        session->pendingEvents_ |= abi::UI_EVENT_CLIPBOARD_READ_PROMPT;
      }
      if (policy != abi::CLIPBOARD_READ_ALLOW) return;
    }
    text = upcalls::clipboardRead(session->owner_);
    if (!text.has_value()) return;
    if (!text->empty()) {
      content.mime = *textMime;
      content.data = ghosttyString(*text);
      reply.contents = &content;
      reply.contents_len = 1;
    }
  }
  read->reply(read, &reply);
}

NO_THREAD_SAFETY_ANALYSIS void NativeSession::onDesktopNotification(
    GhosttyTerminal, void* userdata, const GhosttyTerminalDesktopNotification* notification) {
  auto* session = static_cast<NativeSession*>(userdata);
  if (session->replaying_) return;
  {
    MutexLock lock(session->eventMutex_);
    if (session->events_.notifications.size() >= kMaxNotifications) return;
    session->events_.notifications.push_back(
        {std::string(stringView(notification->title)), std::string(stringView(notification->body))});
  }
  session->pendingEvents_ |= abi::UI_EVENT_NOTIFICATION;
}

NO_THREAD_SAFETY_ANALYSIS void NativeSession::onProgressReport(
    GhosttyTerminal, void* userdata, const GhosttyTerminalProgressReport* report) {
  auto* session = static_cast<NativeSession*>(userdata);
  {
    MutexLock lock(session->eventMutex_);
    session->events_.progress = ProgressState{
        report->state, report->progress >= 0
                           ? std::optional<uint8_t>(static_cast<uint8_t>(report->progress))
                           : std::nullopt};
  }
  session->pendingEvents_ |= abi::UI_EVENT_PROGRESS;
}

NO_THREAD_SAFETY_ANALYSIS void NativeSession::onRenderHold(GhosttyTerminal,
                                                           void* userdata, bool held) {
  auto* session = static_cast<NativeSession*>(userdata);
  if (held) {
    if (session->frameSignal_ != nullptr) {
      MutexLock lock(session->renderStateMutex_);
      session->beginRenderStateUpdateLocked();
      ghostty_render_state_end_update(session->renderState_);
    }
    session->syncHoldStartedNs_ = monotonicNs();
  } else {
    session->syncHoldStartedNs_.reset();
  }
  session->frameDirty_ = true;
}

NativeSession::EncoderSet& NativeSession::frontEncoders() {
  if (encoderLatest_.load(std::memory_order_acquire) & kEncoderFresh) {
    encoderFront_ =
        encoderLatest_.exchange(encoderFront_, std::memory_order_acq_rel) & kEncoderIndexMask;
    ghostty_mouse_encoder_reset(encoderSets_[encoderFront_].mouse);
    applyMouseGeometry(encoderSets_[encoderFront_].mouse);
  }
  return encoderSets_[encoderFront_];
}

void NativeSession::applyMouseGeometry(GhosttyMouseEncoder encoder) {
  if (uiCellWidthPx_ != 0 && uiCellHeightPx_ != 0) {
    GhosttyMouseEncoderSize size{};
    size.size = sizeof(size);
    size.screen_width = uiColumns_ * uiCellWidthPx_;
    size.screen_height = uiRows_ * uiCellHeightPx_;
    size.cell_width = uiCellWidthPx_;
    size.cell_height = uiCellHeightPx_;
    ghostty_mouse_encoder_set(encoder, GHOSTTY_MOUSE_ENCODER_OPT_SIZE, &size);
  }
  ghostty_mouse_encoder_set(encoder, GHOSTTY_MOUSE_ENCODER_OPT_ANY_BUTTON_PRESSED,
                            &mouseButtonDown_);
}

int32_t NativeSession::modeFlags() const { return modeFlags_.load(std::memory_order_acquire); }

CursorViewport NativeSession::cursorViewport() const {
  const uint64_t packed = cursorViewport_.load(std::memory_order_acquire);
  return {static_cast<uint16_t>(packed & 0xFFFF), static_cast<uint16_t>((packed >> 16) & 0xFFFF),
          ((packed >> 32) & 1) != 0, ((packed >> 33) & 1) != 0};
}

bool NativeSession::encodeKey(const KeyInput& input, std::string& out) {
  EncoderSet& encoders = frontEncoders();
  const GhosttyMods mods = mapMods(input.androidMetaState);
  std::string_view utf8 = input.utf8;
  if (std::any_of(utf8.begin(), utf8.end(),
                  [](char c) { return static_cast<uint8_t>(c) < 0x20 || c == 0x7F; })) {
    utf8 = {};
  }
  GhosttyMods consumed = 0;
  if ((mods & GHOSTTY_MODS_SHIFT) != 0) {
    const uint32_t codepoint = firstCodepoint(utf8);
    if (codepoint != 0 && codepoint != input.unshiftedCodepoint) consumed |= GHOSTTY_MODS_SHIFT;
  }
  ghostty_key_event_set_action(keyEvent_, input.action);
  ghostty_key_event_set_key(keyEvent_, mapKey(input.androidKeyCode));
  ghostty_key_event_set_mods(keyEvent_, mods);
  ghostty_key_event_set_consumed_mods(keyEvent_, consumed);
  ghostty_key_event_set_composing(keyEvent_, input.composing);
  ghostty_key_event_set_unshifted_codepoint(keyEvent_, input.unshiftedCodepoint);
  ghostty_key_event_set_utf8(keyEvent_, ghosttyString(utf8));

  out.resize(128);
  size_t written = 0;
  GhosttyResult result = ghostty_key_encoder_encode(
      encoders.key, keyEvent_, reinterpret_cast<uint8_t*>(out.data()), out.size(), &written);
  if (result == GHOSTTY_OUT_OF_SPACE) {
    out.resize(written);
    result = ghostty_key_encoder_encode(
        encoders.key, keyEvent_, reinterpret_cast<uint8_t*>(out.data()), out.size(), &written);
  }
  ghostty_key_event_set_utf8(keyEvent_, {});
  out.resize(result == GHOSTTY_SUCCESS ? written : 0);
  return !out.empty();
}

bool NativeSession::encodeMouse(const MouseInput& input, std::string& out) {
  out.clear();
  if (uiCellWidthPx_ == 0 || uiCellHeightPx_ == 0) return false;
  EncoderSet& encoders = frontEncoders();
  if (input.button >= GHOSTTY_MOUSE_BUTTON_LEFT && input.button <= GHOSTTY_MOUSE_BUTTON_MIDDLE &&
      input.action != GHOSTTY_MOUSE_ACTION_MOTION) {
    mouseButtonDown_ = input.action == GHOSTTY_MOUSE_ACTION_PRESS;
    ghostty_mouse_encoder_set(encoders.mouse, GHOSTTY_MOUSE_ENCODER_OPT_ANY_BUTTON_PRESSED,
                              &mouseButtonDown_);
  }
  ghostty_mouse_event_set_action(mouseEvent_, input.action);
  if (input.button == GHOSTTY_MOUSE_BUTTON_UNKNOWN) {
    ghostty_mouse_event_clear_button(mouseEvent_);
  } else {
    ghostty_mouse_event_set_button(mouseEvent_, input.button);
  }
  ghostty_mouse_event_set_mods(mouseEvent_, mapMods(input.androidMetaState));
  ghostty_mouse_event_set_position(mouseEvent_, GhosttyMousePosition{input.x, input.y});

  uint8_t buffer[64];
  size_t written = 0;
  if (ghostty_mouse_encoder_encode(encoders.mouse, mouseEvent_, buffer, sizeof(buffer),
                                   &written) != GHOSTTY_SUCCESS) {
    return false;
  }
  out.assign(reinterpret_cast<const char*>(buffer), written);
  return !out.empty();
}

bool NativeSession::encodeFocus(bool gained, std::string& out) {
  out.clear();
  if ((modeFlags() & abi::MODE_FOCUS_EVENTS) == 0) return false;
  uint8_t buffer[16];
  size_t written = 0;
  if (ghostty_focus_encode(gained ? GHOSTTY_FOCUS_GAINED : GHOSTTY_FOCUS_LOST, buffer,
                           sizeof(buffer), &written) != GHOSTTY_SUCCESS) {
    return false;
  }
  out.assign(reinterpret_cast<const char*>(buffer), written);
  return !out.empty();
}

std::string NativeSession::resize(uint16_t columns, uint16_t rows, uint32_t cellWidthPx,
                           uint32_t cellHeightPx) {
  lockTerminal();
  ghostty_terminal_resize(terminal_, columns, rows, cellWidthPx, cellHeightPx);
  cellWidthPx_ = cellWidthPx;
  cellHeightPx_ = cellHeightPx;
  frameDirty_ = true;
  auto replies = unlockTerminal();
  uiColumns_ = columns;
  uiRows_ = rows;
  uiCellWidthPx_ = cellWidthPx;
  uiCellHeightPx_ = cellHeightPx;
  applyMouseGeometry(encoderSets_[encoderFront_].mouse);
  return replies;
}

void NativeSession::scrollViewport(int32_t deltaRows) {
  lockTerminal();
  scrollViewportLocked(deltaRows);
  unlockTerminal();
}

void NativeSession::scrollViewportLocked(int32_t deltaRows) {
  if (deltaRows == 0) return;
  GhosttyTerminalScrollViewport behavior{};
  behavior.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_DELTA;
  behavior.value.delta = deltaRows;
  ghostty_terminal_scroll_viewport(terminal_, behavior);
  viewportJumpGeneration_++;
  frameDirty_ = true;
}

void NativeSession::scrollToBottom() {
  if ((modeFlags() & abi::MODE_VIEWPORT_AT_BOTTOM) != 0) return;
  lockTerminal();
  GhosttyTerminalScrollViewport behavior{};
  behavior.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_BOTTOM;
  ghostty_terminal_scroll_viewport(terminal_, behavior);
  viewportJumpGeneration_++;
  frameDirty_ = true;
  unlockTerminal();
}

std::optional<int64_t> NativeSession::viewportTopScreenRow() {
  GhosttyPoint point{};
  point.tag = GHOSTTY_POINT_TAG_VIEWPORT;
  GhosttyGridRef top{};
  GhosttyPointCoordinate coordinate{};
  if (ghostty_terminal_grid_ref(terminal_, point, &top) != GHOSTTY_SUCCESS ||
      ghostty_terminal_point_from_grid_ref(terminal_, &top, GHOSTTY_POINT_TAG_SCREEN,
                                           &coordinate) != GHOSTTY_SUCCESS) {
    return std::nullopt;
  }
  return coordinate.y;
}

bool NativeSession::gridRef(uint16_t col, int32_t row, GhosttyGridRef& out) {
  uint16_t rows = 0;
  ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_ROWS, &rows);
  GhosttyPoint point{};
  point.value.coordinate.x = col;
  if (row >= 0 && row < rows) {
    point.tag = GHOSTTY_POINT_TAG_VIEWPORT;
    point.value.coordinate.y = static_cast<uint32_t>(row);
  } else {
    const std::optional<int64_t> top = viewportTopScreenRow();
    if (!top.has_value() || *top + row < 0) return false;
    point.tag = GHOSTTY_POINT_TAG_SCREEN;
    point.value.coordinate.y = static_cast<uint32_t>(*top + row);
  }
  return ghostty_terminal_grid_ref(terminal_, point, &out) == GHOSTTY_SUCCESS;
}

std::optional<NativeSession::ViewportPoint> NativeSession::viewportPoint(
    const GhosttyGridRef& ref, std::optional<int64_t>& topScreenRow) {
  GhosttyPointCoordinate coordinate{};
  if (ghostty_terminal_point_from_grid_ref(terminal_, &ref, GHOSTTY_POINT_TAG_VIEWPORT,
                                           &coordinate) == GHOSTTY_SUCCESS) {
    return ViewportPoint{coordinate.x, static_cast<int32_t>(coordinate.y)};
  }
  if (!topScreenRow.has_value()) topScreenRow = viewportTopScreenRow().value_or(INT64_MIN);
  if (*topScreenRow == INT64_MIN ||
      ghostty_terminal_point_from_grid_ref(terminal_, &ref, GHOSTTY_POINT_TAG_SCREEN,
                                           &coordinate) != GHOSTTY_SUCCESS) {
    return std::nullopt;
  }
  const int64_t row = static_cast<int64_t>(coordinate.y) - *topScreenRow;
  return ViewportPoint{coordinate.x,
                       static_cast<int32_t>(std::clamp<int64_t>(row, INT32_MIN, INT32_MAX))};
}

bool NativeSession::installSelection(const GhosttySelection& selection) {
  if (ghostty_terminal_set(terminal_, GHOSTTY_TERMINAL_OPT_SELECTION, &selection) !=
      GHOSTTY_SUCCESS) {
    return false;
  }
  renderFullDirtyPending_ = true;
  frameDirty_ = true;
  return true;
}

bool NativeSession::trackAnchor(const GhosttyGridRef& ref, GhosttyTrackedGridRef& anchor) {
  GhosttyPoint point{};
  point.tag = GHOSTTY_POINT_TAG_SCREEN;
  return ghostty_terminal_point_from_grid_ref(terminal_, &ref, point.tag, &point.value.coordinate) ==
             GHOSTTY_SUCCESS &&
         ghostty_terminal_grid_ref_track(terminal_, point, &anchor) == GHOSTTY_SUCCESS;
}

void NativeSession::releaseAnchors() {
  ghostty_tracked_grid_ref_free(std::exchange(dragAnchor_, nullptr));
  ghostty_tracked_grid_ref_free(std::exchange(wordEnd_, nullptr));
}

std::optional<SelectionRange> NativeSession::selectWord(uint16_t col, int32_t row, bool drag) {
  lockTerminal();
  releaseAnchors();
  auto options = GHOSTTY_INIT_SIZED(GhosttyTerminalSelectWordOptions);
  GhosttySelection selection{};
  std::optional<SelectionRange> range;
  if (gridRef(col, row, options.ref) &&
      ghostty_terminal_select_word(terminal_, &options, &selection) == GHOSTTY_SUCCESS) {
    const auto text = formatText(&selection);
    GhosttySelection ordered{};
    if (text && text->find_first_not_of(" \t\r\n") != std::string::npos &&
        installSelection(selection) &&
        (!drag || (orderedSelection(ordered) && trackAnchor(ordered.start, dragAnchor_) &&
                   trackAnchor(ordered.end, wordEnd_)))) {
      range = selectionRangeLocked();
    }
  }
  if (!range) clearSelectionLocked();
  unlockTerminal();
  return range;
}

std::optional<SelectionRange> NativeSession::selectLine(uint16_t col, int32_t row) {
  lockTerminal();
  releaseAnchors();
  auto options = GHOSTTY_INIT_SIZED(GhosttyTerminalSelectLineOptions);
  GhosttySelection selection{};
  const bool selected =
      gridRef(col, row, options.ref) &&
      ghostty_terminal_select_line(terminal_, &options, &selection) == GHOSTTY_SUCCESS &&
      installSelection(selection);
  auto range = selected ? selectionRangeLocked() : std::nullopt;
  unlockTerminal();
  return range;
}

std::optional<SelectionRange> NativeSession::selectAll() {
  lockTerminal();
  releaseAnchors();
  GhosttySelection selection{};
  const bool selected = ghostty_terminal_select_all(terminal_, &selection) == GHOSTTY_SUCCESS &&
                        installSelection(selection);
  auto range = selected ? selectionRangeLocked() : std::nullopt;
  unlockTerminal();
  return range;
}

std::optional<SelectionRange> NativeSession::beginSelectionDrag(bool moveStart) {
  lockTerminal();
  releaseAnchors();
  GhosttySelection ordered{};
  const bool tracked = orderedSelection(ordered) &&
                       trackAnchor(moveStart ? ordered.end : ordered.start, dragAnchor_);
  auto range = tracked ? selectionRangeLocked() : std::nullopt;
  if (!range) releaseAnchors();
  unlockTerminal();
  return range;
}

bool NativeSession::beginCellSelectionDrag(uint16_t col, int32_t row) {
  lockTerminal();
  releaseAnchors();
  GhosttyGridRef ref{};
  const bool tracked = gridRef(col, row, ref) && trackAnchor(ref, dragAnchor_);
  unlockTerminal();
  return tracked;
}

std::optional<SelectionRange> NativeSession::extendSelectionDrag(uint16_t col, int32_t row,
                                                                int32_t scrollRows) {
  lockTerminal();
  GhosttySelection selection{};
  if (dragAnchor_) {
    scrollViewportLocked(scrollRows);
    bool valid = ghostty_tracked_grid_ref_snapshot(dragAnchor_, &selection.start) == GHOSTTY_SUCCESS &&
                 gridRef(col, row, selection.end);
    if (valid && wordEnd_) {
      GhosttySelection ordered{};
      valid = ghostty_terminal_selection_ordered(terminal_, &selection, GHOSTTY_SELECTION_ORDER_FORWARD,
                                                  &ordered) == GHOSTTY_SUCCESS;
      if (valid && !sameRef(ordered.start, selection.start)) {
        valid = ghostty_tracked_grid_ref_snapshot(wordEnd_, &selection.start) == GHOSTTY_SUCCESS;
      }
    }
    if (!valid) {
      clearSelectionLocked();
    } else {
      GhosttySelection current{};
      if (!sameRef(selection.start, selection.end) || orderedSelection(current)) {
        installSelection(selection);
      }
    }
  }
  auto range = selectionRangeLocked();
  unlockTerminal();
  return range;
}

void NativeSession::endSelectionDrag() {
  MutexLock lock(terminalMutex_);
  releaseAnchors();
}

void NativeSession::clearSelectionLocked() {
  releaseAnchors();
  ghostty_terminal_set(terminal_, GHOSTTY_TERMINAL_OPT_SELECTION, nullptr);
  renderFullDirtyPending_ = true;
  frameDirty_ = true;
}

void NativeSession::clearSelection() {
  lockTerminal();
  clearSelectionLocked();
  unlockTerminal();
}

std::optional<std::string> NativeSession::formatText(const GhosttySelection* selection) {
  GhosttyFormatter formatter = nullptr;
  if (ghostty_formatter_terminal_new(nullptr, &formatter, terminal_) != GHOSTTY_SUCCESS) {
    return std::nullopt;
  }
  const bool unwrap = true;
  uint8_t* data = nullptr;
  size_t length = 0;
  const bool success =
      ghostty_formatter_set(formatter, GHOSTTY_FORMATTER_OPT_UNWRAP, &unwrap) == GHOSTTY_SUCCESS &&
      ghostty_formatter_set(formatter, GHOSTTY_FORMATTER_OPT_SELECTION, selection) ==
          GHOSTTY_SUCCESS &&
      ghostty_formatter_format_alloc(formatter, nullptr, &data, &length) == GHOSTTY_SUCCESS;
  ghostty_formatter_free(formatter);
  if (!success) return std::nullopt;
  if (length == 0) return std::string();
  std::string text(reinterpret_cast<const char*>(data), length);
  ghostty_free(nullptr, data, length);
  return text;
}

std::optional<std::string> NativeSession::selectionText() {
  lockTerminal();
  GhosttySelection selection{};
  std::optional<std::string> text;
  if (ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_SELECTION, &selection) ==
      GHOSTTY_SUCCESS) {
    text = formatText(&selection);
  }
  unlockTerminal();
  return text;
}

bool NativeSession::orderedSelection(GhosttySelection& ordered) {
  GhosttySelection selection{};
  return ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_SELECTION, &selection) ==
             GHOSTTY_SUCCESS &&
         ghostty_terminal_selection_ordered(terminal_, &selection, GHOSTTY_SELECTION_ORDER_FORWARD,
                                             &ordered) == GHOSTTY_SUCCESS;
}

std::optional<SelectionRange> NativeSession::selectionRangeLocked() {
  GhosttySelection ordered{};
  if (!orderedSelection(ordered)) return std::nullopt;
  std::optional<int64_t> top;
  const auto start = viewportPoint(ordered.start, top);
  const auto end = viewportPoint(ordered.end, top);
  if (!start || !end) return std::nullopt;
  return SelectionRange{start->col, start->row, end->col, end->row};
}

std::optional<SelectionRange> NativeSession::selectionRange() {
  MutexLock lock(terminalMutex_);
  return selectionRangeLocked();
}

std::optional<std::string> NativeSession::hyperlinkAt(uint16_t col, int32_t row) {
  lockTerminal();
  std::optional<std::string> uri;
  GhosttyGridRef ref;
  size_t length = 0;
  if (gridRef(col, row, ref) &&
      ghostty_grid_ref_hyperlink_uri(&ref, nullptr, 0, &length) == GHOSTTY_OUT_OF_SPACE) {
    std::string value(length, '\0');
    if (ghostty_grid_ref_hyperlink_uri(&ref, reinterpret_cast<uint8_t*>(value.data()),
                                       value.size(), &length) == GHOSTTY_SUCCESS) {
      value.resize(length);
      uri = std::move(value);
    }
  }
  unlockTerminal();
  return uri;
}

std::optional<std::string> NativeSession::rowText(int32_t row) {
  lockTerminal();
  std::optional<std::string> text;
  uint16_t columns = 0;
  uint16_t rows = 0;
  ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_COLS, &columns);
  ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_ROWS, &rows);
  GhosttySelection selection{};
  if (row >= 0 && row < rows && columns > 0 && gridRef(0, row, selection.start) &&
      gridRef(columns - 1, row, selection.end)) {
    text = formatText(&selection);
  }
  unlockTerminal();
  return text;
}

std::string NativeSession::screenText() {
  lockTerminal();
  std::optional<std::string> text;
  uint16_t columns = 0;
  uint16_t rows = 0;
  ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_COLS, &columns);
  ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_ROWS, &rows);
  GhosttySelection selection{};
  if (columns > 0 && rows > 0 && gridRef(0, 0, selection.start) &&
      gridRef(columns - 1, rows - 1, selection.end)) {
    text = formatText(&selection);
  }
  unlockTerminal();
  return std::move(text).value_or(std::string());
}

std::string NativeSession::transcriptText() {
  lockTerminal();
  auto text = formatText(nullptr);
  unlockTerminal();
  return std::move(text).value_or(std::string());
}

std::string NativeSession::encodePaste(std::string_view text, GhosttyPasteSource source) {
  static constexpr std::string_view kTextPlain = "text/plain";
  const GhosttyString mime = ghosttyString(kTextPlain);
  auto paste = GHOSTTY_INIT_SIZED(GhosttyPaste);
  paste.location = GHOSTTY_CLIPBOARD_LOCATION_STANDARD;
  paste.source = source;
  paste.mimes = &mime;
  paste.mimes_len = 1;
  paste.reader.read = &pasteRead;
  paste.reader.userdata = &text;
  paste.allow_unsafe = true;

  lockTerminal();
  bool written = false;
  const auto result = ghostty_terminal_paste(terminal_, &paste, &written);
  auto replies = unlockTerminal();
  if (result != GHOSTTY_SUCCESS || !written) return {};
  return replies;
}

void NativeSession::setTheme(const SessionTheme& theme) {
  lockTerminal();
  const GhosttyColorRgb foreground = theme.foreground.value_or(kDefaultForeground);
  const GhosttyColorRgb background = theme.background.value_or(kDefaultBackground);
  ghostty_terminal_set(terminal_, GHOSTTY_TERMINAL_OPT_COLOR_FOREGROUND, &foreground);
  ghostty_terminal_set(terminal_, GHOSTTY_TERMINAL_OPT_COLOR_BACKGROUND, &background);
  if (theme.cursor.has_value()) {
    const GhosttyColorRgb cursor = *theme.cursor;
    ghostty_terminal_set(terminal_, GHOSTTY_TERMINAL_OPT_COLOR_CURSOR, &cursor);
  } else {
    ghostty_terminal_set(terminal_, GHOSTTY_TERMINAL_OPT_COLOR_CURSOR, nullptr);
  }
  const bool customPalette = std::any_of(theme.palette.begin(), theme.palette.end(),
                                         [](const auto& entry) { return entry.has_value(); });
  if (customPalette) {
    GhosttyColorRgb palette[256];
    ghostty_color_palette_default(palette);
    for (size_t i = 0; i < theme.palette.size(); i++) {
      if (theme.palette[i].has_value()) palette[i] = *theme.palette[i];
    }
    ghostty_terminal_set(terminal_, GHOSTTY_TERMINAL_OPT_COLOR_PALETTE, palette);
  } else {
    ghostty_terminal_set(terminal_, GHOSTTY_TERMINAL_OPT_COLOR_PALETTE, nullptr);
  }
  selectionColors_ = {theme.selectionBackground, theme.selectionForeground};
  renderFullDirtyPending_ = true;
  frameDirty_ = true;
  unlockTerminal();
}

std::string NativeSession::setColorScheme(bool dark) {
  std::string report;
  lockTerminal();
  const bool changed = colorSchemeDark_ != dark;
  colorSchemeDark_ = dark;
  if (changed && modeEnabled(terminal_, GHOSTTY_MODE_REPORT_COLOR_SCHEME)) {
    uint8_t buffer[16];
    size_t written = 0;
    if (ghostty_color_scheme_report_encode(
            dark ? GHOSTTY_COLOR_SCHEME_DARK : GHOSTTY_COLOR_SCHEME_LIGHT, buffer, sizeof(buffer),
            &written) == GHOSTTY_SUCCESS) {
      report.assign(reinterpret_cast<const char*>(buffer), written);
    }
  }
  unlockTerminal();
  return report;
}

void NativeSession::setCursorStyle(int32_t style, bool blink) {
  lockTerminal();
  const auto cursorStyle = static_cast<GhosttyCursorStyle>(style);
  ghostty_terminal_set(terminal_, GHOSTTY_TERMINAL_OPT_DEFAULT_CURSOR_STYLE, &cursorStyle);
  ghostty_terminal_set(terminal_, GHOSTTY_TERMINAL_OPT_DEFAULT_CURSOR_BLINK, &blink);
  frameDirty_ = true;
  unlockTerminal();
}

uint64_t NativeSession::memoryUsage() {
  auto usage = GHOSTTY_INIT_SIZED(GhosttyTerminalMemoryUsage);
  lockTerminal();
  const bool read =
      ghostty_terminal_get(terminal_, GHOSTTY_TERMINAL_DATA_MEMORY_USAGE, &usage) ==
      GHOSTTY_SUCCESS;
  unlockTerminal();
  if (!read) return 0;
  return usage.primary_resident_bytes + usage.primary_image_bytes +
         usage.alternate_resident_bytes + usage.alternate_image_bytes;
}

std::optional<std::vector<uint8_t>> NativeSession::encodeSnapshot() {
  lockTerminal();
  uint8_t* data = nullptr;
  size_t length = 0;
  const GhosttyResult result = ghostty_snapshot_encode_alloc(terminal_, nullptr, &data, &length);
  unlockTerminal();
  if (result != GHOSTTY_SUCCESS) {
    __android_log_print(ANDROID_LOG_WARN, kLogTag, "failed to encode snapshot: %d", result);
    return std::nullopt;
  }
  std::vector<uint8_t> snapshot(data, data + length);
  ghostty_free(nullptr, data, length);
  return snapshot;
}

GhosttySearchStatus NativeSession::feedSearchLocked() {
  ghostty_search_feed(search_);
  if (publishSearchState()) pendingEvents_ |= abi::UI_EVENT_SEARCH;
  GhosttySearchStatus status = GHOSTTY_SEARCH_STATUS_COMPLETE;
  ghostty_search_get(search_, GHOSTTY_SEARCH_DATA_STATUS, &status);
  return status;
}

bool NativeSession::publishSearchState() {
  size_t total = 0;
  size_t selected = 0;
  GhosttySearchStatus status = GHOSTTY_SEARCH_STATUS_COMPLETE;
  ghostty_search_get(search_, GHOSTTY_SEARCH_DATA_TOTAL_MATCHES, &total);
  const bool hasSelected =
      ghostty_search_get(search_, GHOSTTY_SEARCH_DATA_SELECTED_INDEX, &selected) ==
      GHOSTTY_SUCCESS;
  ghostty_search_get(search_, GHOSTTY_SEARCH_DATA_STATUS, &status);
  const SearchState state{
      static_cast<uint32_t>(total),
      hasSelected ? std::optional<uint32_t>(static_cast<uint32_t>(selected)) : std::nullopt,
      status == GHOSTTY_SEARCH_STATUS_COMPLETE};
  MutexLock lock(eventMutex_);
  if (events_.search == state) return false;
  events_.search = state;
  return true;
}

void NativeSession::setSearchNeedle(std::string_view needle) {
  bool incomplete = false;
  lockTerminal();
  {
    MutexLock lock(searchMutex_);
    if (search_ != nullptr || ghostty_search_new(nullptr, &search_, terminal_) == GHOSTTY_SUCCESS) {
      const GhosttyString value = ghosttyString(needle);
      ghostty_search_set(search_, GHOSTTY_SEARCH_OPT_NEEDLE, &value);
      searchHasNeedle_ = !needle.empty();
      incomplete = feedSearchLocked() != GHOSTTY_SEARCH_STATUS_COMPLETE;
    } else {
      search_ = nullptr;
    }
  }
  frameDirty_ = true;
  unlockTerminal();
  if (incomplete) wakeSearch();
}

void NativeSession::closeSearch() {
  lockTerminal();
  {
    MutexLock lock(searchMutex_);
    ghostty_search_free(search_);
    search_ = nullptr;
    searchHasNeedle_ = false;
    MutexLock eventLock(eventMutex_);
    events_.search = {0, std::nullopt, true};
  }
  frameDirty_ = true;
  unlockTerminal();
}

void NativeSession::selectSearchMatch(bool next) {
  lockTerminal();
  {
    MutexLock lock(searchMutex_);
    if (search_ != nullptr && searchHasNeedle_ &&
        (next ? ghostty_search_select_next(search_) : ghostty_search_select_prev(search_)) ==
            GHOSTTY_SUCCESS &&
        publishSearchState()) {
      pendingEvents_ |= abi::UI_EVENT_SEARCH;
    }
  }
  viewportJumpGeneration_++;
  frameDirty_ = true;
  unlockTerminal();
}

SearchState NativeSession::searchState() const {
  MutexLock lock(eventMutex_);
  return events_.search;
}

uint32_t NativeSession::takeUiEvents() {
  uiDispatchScheduled_.store(false, std::memory_order_release);
  return pendingUiEvents_.exchange(0, std::memory_order_acq_rel);
}

std::string NativeSession::title() const {
  MutexLock lock(eventMutex_);
  return events_.title;
}

std::string NativeSession::workingDirectory() const {
  MutexLock lock(eventMutex_);
  return events_.workingDirectory;
}

std::optional<ProgressState> NativeSession::progress() const {
  MutexLock lock(eventMutex_);
  return events_.progress;
}

GhosttyColorRgb NativeSession::effectiveBackgroundColor() const {
  MutexLock lock(eventMutex_);
  return events_.background;
}

std::optional<std::string> NativeSession::takeClipboardWrite() {
  MutexLock lock(eventMutex_);
  return std::exchange(events_.clipboardWrite, std::nullopt);
}

std::optional<Notification> NativeSession::takeNotification() {
  MutexLock lock(eventMutex_);
  if (events_.notifications.empty()) return std::nullopt;
  Notification notification = std::move(events_.notifications.front());
  events_.notifications.pop_front();
  return notification;
}

std::optional<int32_t> NativeSession::exitCode() const {
  MutexLock lock(eventMutex_);
  return events_.exitCode;
}

void NativeSession::setContentEventsEnabled(bool enabled) {
  contentEventsEnabled_.store(enabled, std::memory_order_relaxed);
}

void NativeSession::setClipboardWriteEnabled(bool enabled) {
  clipboardWriteEnabled_.store(enabled, std::memory_order_relaxed);
}

void NativeSession::collectSearchHighlightsLocked(
    std::vector<SearchHighlight>& out) {
  out.clear();
  std::vector<GhosttySelection> matches;
  GhosttySelection selected{};
  bool hasSelected;
  GhosttySearchStatus status;
  {
    MutexLock lock(searchMutex_);
    if (search_ == nullptr || !searchHasNeedle_) return;
    status = feedSearchLocked();
    GhosttySelectionBuffer buffer{nullptr, 0, 0};
    GhosttyResult result =
        ghostty_search_get(search_, GHOSTTY_SEARCH_DATA_VIEWPORT_MATCHES, &buffer);
    if (result == GHOSTTY_OUT_OF_SPACE) {
      matches.resize(buffer.len);
      buffer = {matches.data(), matches.size(), 0};
      result =
          ghostty_search_get(search_, GHOSTTY_SEARCH_DATA_VIEWPORT_MATCHES, &buffer);
    }
    matches.resize(result == GHOSTTY_SUCCESS ? buffer.len : 0);
    hasSelected = ghostty_search_get(search_, GHOSTTY_SEARCH_DATA_SELECTED_MATCH,
                                     &selected) == GHOSTTY_SUCCESS;
  }
  if (status != GHOSTTY_SEARCH_STATUS_COMPLETE) wakeSearch();

  GhosttyTerminal terminal = terminal_;
  uint16_t columns = 0;
  uint16_t rows = 0;
  ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_COLS, &columns);
  ghostty_terminal_get(terminal, GHOSTTY_TERMINAL_DATA_ROWS, &rows);
  std::optional<int64_t> top;
  for (const GhosttySelection& match : matches) {
    GhosttySelection ordered{};
    if (ghostty_terminal_selection_ordered(terminal, &match, GHOSTTY_SELECTION_ORDER_FORWARD,
                                           &ordered) != GHOSTTY_SUCCESS) {
      ordered = match;
    }
    const auto start = viewportPoint(ordered.start, top);
    const auto end = viewportPoint(ordered.end, top);
    if (!start.has_value() || !end.has_value() || end->row < -1 || start->row > rows) continue;
    const bool isSelected =
        hasSelected && sameRef(match.start, selected.start) && sameRef(match.end, selected.end);
    const int32_t lastRow = std::min<int32_t>(end->row, rows);
    for (int32_t row = std::max<int32_t>(start->row, -1); row <= lastRow; row++) {
      const uint16_t startCol = row == start->row ? start->col : 0;
      const uint16_t endCol =
          row == end->row ? static_cast<uint16_t>(std::min<int32_t>(end->col + 1, columns))
                          : columns;
      if (endCol > startCol) out.push_back({row, startCol, endCol, isSelected});
    }
  }
}

}
