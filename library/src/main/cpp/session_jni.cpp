#include <jni.h>

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "jni_registry.h"
#include "jni_util.h"
#include "session_native.h"

namespace ghostty_android {

namespace {

constexpr const char* kSessionNativeClass = "io/github/sagernet/libghostty/SessionNative";
constexpr const char* kSessionClass = "io/github/sagernet/libghostty/GhosttyTerminalSession";

struct SessionCallbacks {
  jclass selectionRange;
  jmethodID newSelectionRange;
  jmethodID onUiEvents;
  jmethodID onWritePty;
  jmethodID onBacklogChanged;
  jmethodID onClipboardRead;
  jmethodID onClipboardHasText;
} gCallbacks;

NativeSession* session(jlong handle) { return reinterpret_cast<SessionHandle*>(handle)->get(); }

jbyteArray byteArrayOrNull(JNIEnv* env, bool encoded, const std::string& data) {
  return encoded ? newByteArray(env, data.data(), data.size()) : nullptr;
}

jstring stringOrNull(JNIEnv* env, const std::optional<std::string>& value) {
  return value.has_value() ? newStringFromUtf8(env, *value) : nullptr;
}

std::optional<GhosttyColorRgb> optionalRgb(jint argb) {
  const auto color = static_cast<uint32_t>(argb);
  if ((color >> 24) == 0) return std::nullopt;
  return GhosttyColorRgb{static_cast<uint8_t>(color >> 16), static_cast<uint8_t>(color >> 8),
                         static_cast<uint8_t>(color)};
}

jint toAndroidColor(GhosttyColorRgb color) {
  return static_cast<jint>(0xFF000000u | (uint32_t{color.r} << 16) |
                           (uint32_t{color.g} << 8) | color.b);
}

jlong sessionHandle(std::shared_ptr<NativeSession> native) {
  return native ? reinterpret_cast<jlong>(new SessionHandle(std::move(native))) : 0;
}

std::optional<std::string> optionalString(JNIEnv* env, jstring text) {
  if (!text) return std::nullopt;
  return utf8FromString(env, text);
}

jlong create(JNIEnv* env, jclass, jobject owner, jint columns, jint rows, jlong maxScrollbackBytes,
             jstring reportedVersion, jstring terminfoName, jint cursorStyle, jboolean cursorBlink) {
  SessionConfig config{
      static_cast<uint16_t>(columns),
      static_cast<uint16_t>(rows),
      static_cast<uint64_t>(maxScrollbackBytes),
      utf8FromString(env, reportedVersion),
      optionalString(env, terminfoName),
      cursorStyle,
      cursorBlink != JNI_FALSE,
  };
  return sessionHandle(NativeSession::create(env, owner, config));
}

jlong restore(JNIEnv* env, jclass, jobject owner, jbyteArray snapshot, jstring reportedVersion,
              jstring terminfoName) {
  const jsize size = env->GetArrayLength(snapshot);
  if (size == 0) return 0;
  std::vector<uint8_t> bytes(static_cast<size_t>(size));
  env->GetByteArrayRegion(snapshot, 0, size, reinterpret_cast<jbyte*>(bytes.data()));
  return sessionHandle(NativeSession::restore(env, owner, bytes, utf8FromString(env, reportedVersion),
                                               optionalString(env, terminfoName)));
}

jlong feedHandle(JNIEnv*, jclass, jlong handle) { return session(handle)->feedHandle(); }

void destroy(JNIEnv*, jclass, jlong handle) {
  uiThread.assertCurrent();
  std::unique_ptr<SessionHandle> slot(reinterpret_cast<SessionHandle*>(handle));
  (*slot)->close();
}

void feedBuffer(JNIEnv* env, jclass, jlong handle, jobject buffer, jint offset, jint length,
                jboolean replay) {
  const auto* base = static_cast<const uint8_t*>(env->GetDirectBufferAddress(buffer));
  if (base == nullptr) return;
  session(handle)->outputQueue().feed(base + offset, static_cast<size_t>(length), replay != JNI_FALSE);
}

void feedArray(JNIEnv* env, jclass, jlong handle, jbyteArray data, jint offset, jint length,
               jboolean replay) {
  auto& queue = session(handle)->outputQueue();
  queue.feed(replay != JNI_FALSE, static_cast<size_t>(length), [&](uint8_t* dest, size_t count) {
    const auto size = static_cast<jsize>(count);
    env->GetByteArrayRegion(data, offset, size, reinterpret_cast<jbyte*>(dest));
    offset += size;
  });
}

void enqueueExit(JNIEnv*, jclass, jlong handle, jint exitCode) {
  session(handle)->enqueueExit(exitCode);
}

void discardPendingOutput(JNIEnv*, jclass, jlong handle) {
  session(handle)->discardPendingOutput();
}

void releaseBacklogForExit(JNIEnv*, jclass, jlong handle) {
  session(handle)->releaseBacklogForExit();
}

jint takeUiEvents(JNIEnv*, jclass, jlong handle) {
  uiThread.assertCurrent();
  return static_cast<jint>(session(handle)->takeUiEvents());
}

jstring title(JNIEnv* env, jclass, jlong handle) {
  return newStringFromUtf8(env, session(handle)->title());
}

jstring workingDirectory(JNIEnv* env, jclass, jlong handle) {
  return newStringFromUtf8(env, session(handle)->workingDirectory());
}

jint progress(JNIEnv*, jclass, jlong handle) {
  const std::optional<ProgressState> progress = session(handle)->progress();
  if (!progress.has_value()) return -1;
  const jint percent = progress->percent.has_value() ? *progress->percent + 1 : 0;
  return (static_cast<jint>(progress->state) & 0xFF) | ((percent & 0xFF) << 8);
}

jint effectiveBackgroundColor(JNIEnv*, jclass, jlong handle) {
  return toAndroidColor(session(handle)->effectiveBackgroundColor());
}

jstring takeClipboardWrite(JNIEnv* env, jclass, jlong handle) {
  return stringOrNull(env, session(handle)->takeClipboardWrite());
}

jobjectArray takeNotification(JNIEnv* env, jclass, jlong handle) {
  const std::optional<Notification> notification = session(handle)->takeNotification();
  if (!notification.has_value()) return nullptr;
  ScopedLocalRef stringClass(env, env->FindClass("java/lang/String"));
  jobjectArray out =
      env->NewObjectArray(2, static_cast<jclass>(stringClass.get()), nullptr);
  if (out == nullptr) return nullptr;
  ScopedLocalRef title(env, newStringFromUtf8(env, notification->title));
  ScopedLocalRef body(env, newStringFromUtf8(env, notification->body));
  env->SetObjectArrayElement(out, 0, title.get());
  env->SetObjectArrayElement(out, 1, body.get());
  return out;
}

jint exitCode(JNIEnv*, jclass, jlong handle) { return session(handle)->exitCode().value_or(0); }

void setContentEventsEnabled(JNIEnv*, jclass, jlong handle, jboolean enabled) {
  session(handle)->setContentEventsEnabled(enabled != JNI_FALSE);
}

void setClipboardReadPolicy(JNIEnv*, jclass, jlong handle, jint policy) {
  session(handle)->setClipboardReadPolicy(policy);
}

void setClipboardWriteEnabled(JNIEnv*, jclass, jlong handle, jboolean enabled) {
  session(handle)->setClipboardWriteEnabled(enabled != JNI_FALSE);
}

jint modeFlags(JNIEnv*, jclass, jlong handle) { return session(handle)->modeFlags(); }

jlong cursorViewport(JNIEnv*, jclass, jlong handle) {
  const CursorViewport cursor = session(handle)->cursorViewport();
  return static_cast<jlong>(static_cast<uint64_t>(cursor.col) |
                            (static_cast<uint64_t>(cursor.row) << 16) |
                            (static_cast<uint64_t>(cursor.inViewport) << 32) |
                            (static_cast<uint64_t>(cursor.shown) << 33));
}

jbyteArray encodeKey(JNIEnv* env, jclass, jlong handle, jint keyCode, jint action, jint metaState,
                     jint unshiftedCodepoint, jstring text, jboolean composing) {
  uiThread.assertCurrent();
  const std::string utf8 = text != nullptr ? utf8FromString(env, text) : std::string();
  const KeyInput input{
      keyCode,
      static_cast<GhosttyKeyAction>(action),
      metaState,
      static_cast<uint32_t>(unshiftedCodepoint),
      utf8,
      composing != JNI_FALSE,
  };
  std::string out;
  return byteArrayOrNull(env, session(handle)->encodeKey(input, out), out);
}

jbyteArray encodeMouse(JNIEnv* env, jclass, jlong handle, jint action, jint button, jfloat x,
                       jfloat y, jint metaState) {
  uiThread.assertCurrent();
  const MouseInput input{
      static_cast<GhosttyMouseAction>(action),
      static_cast<GhosttyMouseButton>(button),
      x,
      y,
      metaState,
  };
  std::string out;
  return byteArrayOrNull(env, session(handle)->encodeMouse(input, out), out);
}

jbyteArray encodeFocus(JNIEnv* env, jclass, jlong handle, jboolean gained) {
  uiThread.assertCurrent();
  std::string out;
  return byteArrayOrNull(env, session(handle)->encodeFocus(gained != JNI_FALSE, out), out);
}

jbyteArray resize(JNIEnv* env, jclass, jlong handle, jint columns, jint rows, jint cellWidthPx,
                  jint cellHeightPx) {
  uiThread.assertCurrent();
  const auto replies = session(handle)->resize(
      static_cast<uint16_t>(columns), static_cast<uint16_t>(rows), static_cast<uint32_t>(cellWidthPx),
      static_cast<uint32_t>(cellHeightPx));
  return byteArrayOrNull(env, !replies.empty(), replies);
}

void scrollViewport(JNIEnv*, jclass, jlong handle, jint deltaRows) {
  uiThread.assertCurrent();
  session(handle)->scrollViewport(deltaRows);
}

void scrollToBottom(JNIEnv*, jclass, jlong handle) {
  uiThread.assertCurrent();
  session(handle)->scrollToBottom();
}

jobject newSelectionRange(JNIEnv* env, const std::optional<SelectionRange>& range) {
  if (!range) return nullptr;
  return env->NewObject(gCallbacks.selectionRange, gCallbacks.newSelectionRange,
                        static_cast<jint>(range->startCol), range->startRow,
                        static_cast<jint>(range->endCol), range->endRow);
}

jobject selectWord(JNIEnv* env, jclass, jlong handle, jint column, jint row, jboolean drag) {
  uiThread.assertCurrent();
  return newSelectionRange(env, session(handle)->selectWord(column, row, drag != JNI_FALSE));
}

jobject selectLine(JNIEnv* env, jclass, jlong handle, jint column, jint row) {
  uiThread.assertCurrent();
  return newSelectionRange(env, session(handle)->selectLine(column, row));
}

jobject selectAll(JNIEnv* env, jclass, jlong handle) {
  uiThread.assertCurrent();
  return newSelectionRange(env, session(handle)->selectAll());
}

jobject beginSelectionDrag(JNIEnv* env, jclass, jlong handle, jboolean moveStart) {
  uiThread.assertCurrent();
  return newSelectionRange(env, session(handle)->beginSelectionDrag(moveStart != JNI_FALSE));
}

jboolean beginCellSelectionDrag(JNIEnv*, jclass, jlong handle, jint column, jint row) {
  uiThread.assertCurrent();
  return session(handle)->beginCellSelectionDrag(column, row);
}

jobject extendSelectionDrag(JNIEnv* env, jclass, jlong handle, jint column, jint row, jint scrollRows) {
  uiThread.assertCurrent();
  return newSelectionRange(env, session(handle)->extendSelectionDrag(column, row, scrollRows));
}

void endSelectionDrag(JNIEnv*, jclass, jlong handle) {
  uiThread.assertCurrent();
  session(handle)->endSelectionDrag();
}

void clearSelection(JNIEnv*, jclass, jlong handle) {
  uiThread.assertCurrent();
  session(handle)->clearSelection();
}

jstring selectionText(JNIEnv* env, jclass, jlong handle) {
  uiThread.assertCurrent();
  return stringOrNull(env, session(handle)->selectionText());
}

jobject selectionRange(JNIEnv* env, jclass, jlong handle) {
  uiThread.assertCurrent();
  return newSelectionRange(env, session(handle)->selectionRange());
}

jstring hyperlinkAt(JNIEnv* env, jclass, jlong handle, jint column, jint row) {
  uiThread.assertCurrent();
  return stringOrNull(env, session(handle)->hyperlinkAt(static_cast<uint16_t>(column), row));
}

jstring rowText(JNIEnv* env, jclass, jlong handle, jint row) {
  uiThread.assertCurrent();
  return stringOrNull(env, session(handle)->rowText(row));
}

jstring screenText(JNIEnv* env, jclass, jlong handle) {
  return newStringFromUtf8(env, session(handle)->screenText());
}

jstring transcriptText(JNIEnv* env, jclass, jlong handle) {
  return newStringFromUtf8(env, session(handle)->transcriptText());
}

jbyteArray encodePaste(JNIEnv* env, jclass, jlong handle, jstring text, jint source) {
  uiThread.assertCurrent();
  const std::string out =
      session(handle)->encodePaste(utf8FromString(env, text), static_cast<GhosttyPasteSource>(source));
  return byteArrayOrNull(env, !out.empty(), out);
}

jboolean isPasteSafe(JNIEnv* env, jclass, jstring text) {
  const std::string utf8 = utf8FromString(env, text);
  return ghostty_paste_is_safe(utf8.data(), utf8.size());
}

void setTheme(JNIEnv* env, jclass, jlong handle, jint foreground, jint background, jint cursor,
              jint selectionBackground, jint selectionForeground, jintArray palette) {
  SessionTheme theme{
      optionalRgb(foreground),
      optionalRgb(background),
      optionalRgb(cursor),
      optionalRgb(selectionBackground),
      optionalRgb(selectionForeground),
      {},
  };
  const jsize count = std::min<jsize>(env->GetArrayLength(palette), 256);
  jint entries[256];
  env->GetIntArrayRegion(palette, 0, count, entries);
  for (jsize i = 0; i < count; i++) theme.palette[i] = optionalRgb(entries[i]);
  session(handle)->setTheme(theme);
}

jbyteArray setColorScheme(JNIEnv* env, jclass, jlong handle, jboolean dark) {
  const std::string report = session(handle)->setColorScheme(dark != JNI_FALSE);
  return byteArrayOrNull(env, !report.empty(), report);
}

void setCursorStyle(JNIEnv*, jclass, jlong handle, jint style, jboolean blink) {
  session(handle)->setCursorStyle(style, blink != JNI_FALSE);
}

jlong memoryUsage(JNIEnv*, jclass, jlong handle) {
  return static_cast<jlong>(session(handle)->memoryUsage());
}

void compressScrollback(JNIEnv*, jclass, jlong handle) { session(handle)->compressScrollback(); }

jbyteArray encodeSnapshot(JNIEnv* env, jclass, jlong handle) {
  const std::optional<std::vector<uint8_t>> snapshot = session(handle)->encodeSnapshot();
  if (!snapshot.has_value()) return nullptr;
  return newByteArray(env, snapshot->data(), snapshot->size());
}

void setSearchNeedle(JNIEnv* env, jclass, jlong handle, jstring needle) {
  uiThread.assertCurrent();
  session(handle)->setSearchNeedle(utf8FromString(env, needle));
}

void closeSearch(JNIEnv*, jclass, jlong handle) {
  uiThread.assertCurrent();
  session(handle)->closeSearch();
}

void selectSearchMatch(JNIEnv*, jclass, jlong handle, jboolean next) {
  uiThread.assertCurrent();
  session(handle)->selectSearchMatch(next != JNI_FALSE);
}

jlong searchState(JNIEnv*, jclass, jlong handle) {
  const SearchState state = session(handle)->searchState();
  const uint64_t selected = state.selectedIndex.has_value() ? *state.selectedIndex + 1ull : 0;
  return static_cast<jlong>(static_cast<uint64_t>(state.totalMatches) |
                            ((selected & 0x7FFFFFFF) << 32) |
                            (static_cast<uint64_t>(state.complete) << 63));
}

jint parseColor(JNIEnv* env, jclass, jstring value) {
  const std::string utf8 = utf8FromString(env, value);
  GhosttyColorRgb rgb{};
  if (ghostty_color_parse(utf8.data(), utf8.size(), &rgb) != GHOSTTY_SUCCESS) return 0;
  return toAndroidColor(rgb);
}

#define NATIVE(name, signature) \
  JNINativeMethod { #name, signature, reinterpret_cast<void*>(&name) }

const JNINativeMethod kMethods[] = {
    NATIVE(create,
           "(Lio/github/sagernet/libghostty/GhosttyTerminalSession;IIJLjava/lang/String;"
           "Ljava/lang/String;IZ)J"),
    NATIVE(restore, "(Lio/github/sagernet/libghostty/GhosttyTerminalSession;[BLjava/lang/String;"
                    "Ljava/lang/String;)J"),
    NATIVE(feedHandle, "(J)J"),
    NATIVE(destroy, "(J)V"),
    NATIVE(feedBuffer, "(JLjava/nio/ByteBuffer;IIZ)V"),
    NATIVE(feedArray, "(J[BIIZ)V"),
    NATIVE(enqueueExit, "(JI)V"),
    NATIVE(discardPendingOutput, "(J)V"),
    NATIVE(releaseBacklogForExit, "(J)V"),
    NATIVE(takeUiEvents, "(J)I"),
    NATIVE(title, "(J)Ljava/lang/String;"),
    NATIVE(workingDirectory, "(J)Ljava/lang/String;"),
    NATIVE(progress, "(J)I"),
    NATIVE(effectiveBackgroundColor, "(J)I"),
    NATIVE(takeClipboardWrite, "(J)Ljava/lang/String;"),
    NATIVE(takeNotification, "(J)[Ljava/lang/String;"),
    NATIVE(exitCode, "(J)I"),
    NATIVE(setContentEventsEnabled, "(JZ)V"),
    NATIVE(setClipboardReadPolicy, "(JI)V"),
    NATIVE(setClipboardWriteEnabled, "(JZ)V"),
    NATIVE(modeFlags, "(J)I"),
    NATIVE(cursorViewport, "(J)J"),
    NATIVE(encodeKey, "(JIIIILjava/lang/String;Z)[B"),
    NATIVE(encodeMouse, "(JIIFFI)[B"),
    NATIVE(encodeFocus, "(JZ)[B"),
    NATIVE(resize, "(JIIII)[B"),
    NATIVE(scrollViewport, "(JI)V"),
    NATIVE(scrollToBottom, "(J)V"),
    NATIVE(selectWord, "(JIIZ)Lio/github/sagernet/libghostty/SelectionRange;"),
    NATIVE(selectLine, "(JII)Lio/github/sagernet/libghostty/SelectionRange;"),
    NATIVE(selectAll, "(J)Lio/github/sagernet/libghostty/SelectionRange;"),
    NATIVE(beginSelectionDrag, "(JZ)Lio/github/sagernet/libghostty/SelectionRange;"),
    NATIVE(beginCellSelectionDrag, "(JII)Z"),
    NATIVE(extendSelectionDrag, "(JIII)Lio/github/sagernet/libghostty/SelectionRange;"),
    NATIVE(endSelectionDrag, "(J)V"),
    NATIVE(clearSelection, "(J)V"),
    NATIVE(selectionText, "(J)Ljava/lang/String;"),
    NATIVE(selectionRange, "(J)Lio/github/sagernet/libghostty/SelectionRange;"),
    NATIVE(hyperlinkAt, "(JII)Ljava/lang/String;"),
    NATIVE(rowText, "(JI)Ljava/lang/String;"),
    NATIVE(screenText, "(J)Ljava/lang/String;"),
    NATIVE(transcriptText, "(J)Ljava/lang/String;"),
    NATIVE(encodePaste, "(JLjava/lang/String;I)[B"),
    NATIVE(isPasteSafe, "(Ljava/lang/String;)Z"),
    NATIVE(setTheme, "(JIIIII[I)V"),
    NATIVE(setColorScheme, "(JZ)[B"),
    NATIVE(setCursorStyle, "(JIZ)V"),
    NATIVE(memoryUsage, "(J)J"),
    NATIVE(compressScrollback, "(J)V"),
    NATIVE(encodeSnapshot, "(J)[B"),
    NATIVE(setSearchNeedle, "(JLjava/lang/String;)V"),
    NATIVE(closeSearch, "(J)V"),
    NATIVE(selectSearchMatch, "(JZ)V"),
    NATIVE(searchState, "(J)J"),
    NATIVE(parseColor, "(Ljava/lang/String;)I"),
};

#undef NATIVE

}

namespace upcalls {

void uiEvents(jobject owner) {
  JNIEnv* env = currentEnv();
  env->CallVoidMethod(owner, gCallbacks.onUiEvents);
  clearException(env, "onNativeUiEvents");
}

void writePty(jobject owner, std::string_view data) {
  JNIEnv* env = currentEnv();
  ScopedLocalRef array(env, newByteArray(env, data.data(), data.size()));
  if (array.get() == nullptr) {
    clearException(env, "onNativeWritePty");
    return;
  }
  env->CallVoidMethod(owner, gCallbacks.onWritePty, array.get());
  clearException(env, "onNativeWritePty");
}

void backlogChanged(jobject owner, bool backlogged) {
  JNIEnv* env = currentEnv();
  env->CallVoidMethod(owner, gCallbacks.onBacklogChanged, static_cast<jboolean>(backlogged));
  clearException(env, "onNativeBacklogChanged");
}

std::optional<std::string> clipboardRead(jobject owner) {
  JNIEnv* env = currentEnv();
  ScopedLocalRef text(env, env->CallObjectMethod(owner, gCallbacks.onClipboardRead));
  if (clearException(env, "onNativeClipboardRead") || text.get() == nullptr) return std::nullopt;
  return utf8FromString(env, static_cast<jstring>(text.get()));
}

bool clipboardHasText(jobject owner) {
  JNIEnv* env = currentEnv();
  const jboolean hasText = env->CallBooleanMethod(owner, gCallbacks.onClipboardHasText);
  return !clearException(env, "onNativeClipboardHasText") && hasText != JNI_FALSE;
}

}

bool registerSessionNatives(JNIEnv* env) {
  jclass holder = env->FindClass(kSessionNativeClass);
  if (holder == nullptr) return false;
  if (env->RegisterNatives(holder, kMethods, sizeof(kMethods) / sizeof(kMethods[0])) != JNI_OK) {
    return false;
  }
  jclass range = env->FindClass("io/github/sagernet/libghostty/SelectionRange");
  if (!range) return false;
  gCallbacks.selectionRange = static_cast<jclass>(env->NewGlobalRef(range));
  gCallbacks.newSelectionRange = env->GetMethodID(range, "<init>", "(IIII)V");
  if (!gCallbacks.selectionRange || !gCallbacks.newSelectionRange) return false;
  jclass sessionClass = env->FindClass(kSessionClass);
  if (sessionClass == nullptr) return false;
  gCallbacks.onUiEvents = env->GetMethodID(sessionClass, "onNativeUiEvents", "()V");
  gCallbacks.onWritePty = env->GetMethodID(sessionClass, "onNativeWritePty", "([B)V");
  gCallbacks.onBacklogChanged = env->GetMethodID(sessionClass, "onNativeBacklogChanged", "(Z)V");
  gCallbacks.onClipboardRead =
      env->GetMethodID(sessionClass, "onNativeClipboardRead", "()Ljava/lang/String;");
  gCallbacks.onClipboardHasText =
      env->GetMethodID(sessionClass, "onNativeClipboardHasText", "()Z");
  return gCallbacks.onUiEvents != nullptr && gCallbacks.onWritePty != nullptr &&
         gCallbacks.onBacklogChanged != nullptr && gCallbacks.onClipboardRead != nullptr &&
         gCallbacks.onClipboardHasText != nullptr;
}

}
