package io.github.sagernet.libghostty

import java.nio.ByteBuffer

// Natives registered by session_jni.cpp. Handles are NativeSession pointers.
internal object SessionNative {
    init {
        System.loadLibrary("ghostty_android")
    }

    const val MODE_ALTERNATE_SCREEN = 1 shl 0
    const val MODE_MOUSE_TRACKING = 1 shl 1
    const val MODE_MOUSE_ALTERNATE_SCROLL = 1 shl 2
    const val MODE_BRACKETED_PASTE = 1 shl 3
    const val MODE_FOCUS_EVENTS = 1 shl 4
    const val MODE_VIEWPORT_AT_BOTTOM = 1 shl 5

    const val UI_EVENT_TITLE = 1 shl 0
    const val UI_EVENT_WORKING_DIRECTORY = 1 shl 1
    const val UI_EVENT_BELL = 1 shl 2
    const val UI_EVENT_PROGRESS = 1 shl 3
    const val UI_EVENT_BACKGROUND_COLOR = 1 shl 4
    const val UI_EVENT_CLIPBOARD_WRITE = 1 shl 5
    const val UI_EVENT_NOTIFICATION = 1 shl 6
    const val UI_EVENT_EXIT = 1 shl 7
    const val UI_EVENT_SEARCH = 1 shl 8
    const val UI_EVENT_CONTENT = 1 shl 9

    // GhosttyKeyAction
    const val KEY_ACTION_RELEASE = 0
    const val KEY_ACTION_PRESS = 1
    const val KEY_ACTION_REPEAT = 2

    // GhosttyMouseAction
    const val MOUSE_ACTION_PRESS = 0
    const val MOUSE_ACTION_RELEASE = 1
    const val MOUSE_ACTION_MOTION = 2

    // GhosttyMouseButton
    const val MOUSE_BUTTON_NONE = 0
    const val MOUSE_BUTTON_LEFT = 1
    const val MOUSE_BUTTON_RIGHT = 2
    const val MOUSE_BUTTON_MIDDLE = 3
    const val MOUSE_BUTTON_WHEEL_UP = 4
    const val MOUSE_BUTTON_WHEEL_DOWN = 5

    // GhosttyTerminalProgressState
    const val PROGRESS_STATE_REMOVE = 0
    const val PROGRESS_STATE_SET = 1
    const val PROGRESS_STATE_ERROR = 2
    const val PROGRESS_STATE_INDETERMINATE = 3
    const val PROGRESS_STATE_PAUSE = 4

    // cursorViewport(): bits 0-15 column, 16-31 row, bit 32 inside the viewport, bit 33 shown (DECTCEM).
    fun cursorColumn(packed: Long): Int = (packed and 0xFFFF).toInt()

    fun cursorRow(packed: Long): Int = ((packed ushr 16) and 0xFFFF).toInt()

    fun cursorVisible(packed: Long): Boolean = (packed ushr 32) and 1L != 0L

    fun cursorShown(packed: Long): Boolean = (packed ushr 33) and 1L != 0L

    // searchState(): bits 0-31 total matches, 32-62 selected index + 1 (0 = none), bit 63 complete.
    fun searchTotal(packed: Long): Int = (packed and 0xFFFFFFFFL).toInt()

    fun searchSelectedIndex(packed: Long): Int? = ((packed ushr 32) and 0x7FFFFFFFL).toInt().takeIf { it != 0 }?.minus(1)

    fun searchComplete(packed: Long): Boolean = packed < 0

    // progress(): bits 0-7 state, 8-15 percent + 1 (0 = none); -1 when no report.
    fun progressState(packed: Int): Int = packed and 0xFF

    fun progressPercent(packed: Int): Int? = ((packed ushr 8) and 0xFF).takeIf { it != 0 }?.minus(1)

    // Lifecycle; main thread.
    @JvmStatic external fun create(
        owner: GhosttyTerminalSession,
        columns: Int,
        rows: Int,
        maxScrollbackBytes: Long,
        reportedVersion: String,
        terminfoName: String?,
        cursorStyle: Int,
        cursorBlink: Boolean,
        snapshot: ByteArray?,
    ): Long

    @JvmStatic external fun destroy(handle: Long)

    // Producer side; any thread.
    @JvmStatic external fun feedBuffer(handle: Long, buffer: ByteBuffer, offset: Int, length: Int, replay: Boolean)

    @JvmStatic external fun feedArray(handle: Long, data: ByteArray, offset: Int, length: Int, replay: Boolean)

    @JvmStatic external fun enqueueExit(handle: Long, exitCode: Int)

    @JvmStatic external fun discardPendingOutput(handle: Long)

    @JvmStatic external fun releaseBacklogForExit(handle: Long)

    // UI event gate and payloads; main thread.
    @JvmStatic external fun takeUiEvents(handle: Long): Int

    @JvmStatic external fun title(handle: Long): String

    @JvmStatic external fun workingDirectory(handle: Long): String

    @JvmStatic external fun progress(handle: Long): Int

    @JvmStatic external fun effectiveBackgroundColor(handle: Long): Int

    @JvmStatic external fun takeClipboardWrite(handle: Long): String?

    // [title, body], or null when the queue is empty.
    @JvmStatic external fun takeNotification(handle: Long): Array<String>?

    @JvmStatic external fun exitCode(handle: Long): Int

    @JvmStatic external fun setContentEventsEnabled(handle: Long, enabled: Boolean)

    @JvmStatic external fun setClipboardWriteEnabled(handle: Long, enabled: Boolean)

    // Lock-free reads and encoders; main thread.
    @JvmStatic external fun modeFlags(handle: Long): Int

    @JvmStatic external fun cursorViewport(handle: Long): Long

    @JvmStatic external fun encodeKey(
        handle: Long,
        keyCode: Int,
        action: Int,
        metaState: Int,
        unshiftedCodepoint: Int,
        text: String?,
        composing: Boolean,
    ): ByteArray?

    // x and y are pixels relative to the grid origin.
    @JvmStatic external fun encodeMouse(handle: Long, action: Int, button: Int, x: Float, y: Float, metaState: Int): ByteArray?

    @JvmStatic external fun encodeFocus(handle: Long, gained: Boolean): ByteArray?

    // Terminal operations; main thread.
    @JvmStatic external fun resize(handle: Long, columns: Int, rows: Int, cellWidthPx: Int, cellHeightPx: Int)

    @JvmStatic external fun scrollViewport(handle: Long, deltaRows: Int)

    @JvmStatic external fun scrollToBottom(handle: Long)

    @JvmStatic external fun selectWord(handle: Long, column: Int, row: Int): Boolean

    @JvmStatic external fun selectLine(handle: Long, column: Int, row: Int): Boolean

    @JvmStatic external fun selectAll(handle: Long): Boolean

    @JvmStatic external fun setSelection(handle: Long, anchorColumn: Int, anchorRow: Int, column: Int, row: Int): Boolean

    @JvmStatic external fun clearSelection(handle: Long)

    @JvmStatic external fun selectionText(handle: Long): String?

    // [startColumn, startRow, endColumn, endRow] in viewport coordinates; rows
    // outside 0 until rows are scrolled out. Null without a selection.
    @JvmStatic external fun selectionRange(handle: Long): IntArray?

    @JvmStatic external fun hyperlinkAt(handle: Long, column: Int, row: Int): String?

    @JvmStatic external fun rowText(handle: Long, row: Int): String?

    @JvmStatic external fun screenText(handle: Long): String

    @JvmStatic external fun transcriptText(handle: Long): String

    @JvmStatic external fun encodePaste(handle: Long, text: String, fromClipboard: Boolean): ByteArray?

    @JvmStatic external fun isPasteSafe(text: String): Boolean

    // Colors are RGB, or -1 to keep the default; palette holds 256 entries.
    @JvmStatic external fun setTheme(
        handle: Long,
        foreground: Int,
        background: Int,
        cursor: Int,
        selectionBackground: Int,
        selectionForeground: Int,
        palette: IntArray,
    )

    @JvmStatic external fun setColorScheme(handle: Long, dark: Boolean): ByteArray?

    @JvmStatic external fun setCursorStyle(handle: Long, style: Int, blink: Boolean)

    @JvmStatic external fun memoryUsage(handle: Long): Long

    @JvmStatic external fun compressScrollback(handle: Long)

    @JvmStatic external fun encodeSnapshot(handle: Long): ByteArray?

    // Search; main thread. A null needle closes the search.
    @JvmStatic external fun setSearchNeedle(handle: Long, needle: String?)

    @JvmStatic external fun selectSearchMatch(handle: Long, next: Boolean)

    @JvmStatic external fun searchState(handle: Long): Long

    // ARGB, or 0 when the value is not a color.
    @JvmStatic external fun parseColor(value: String): Int
}
