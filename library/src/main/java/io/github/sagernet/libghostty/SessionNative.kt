package io.github.sagernet.libghostty

import java.nio.ByteBuffer

internal object SessionNative {
    init {
        System.loadLibrary("ghostty_android")
    }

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

    @JvmStatic external fun create(
        owner: GhosttyTerminalSession,
        columns: Int,
        rows: Int,
        maxScrollbackBytes: Long,
        reportedVersion: String,
        terminfoName: String?,
        cursorStyle: Int,
        cursorBlink: Boolean,
    ): Long

    @JvmStatic external fun restore(
        owner: GhosttyTerminalSession,
        snapshot: ByteArray,
        reportedVersion: String,
        terminfoName: String?,
    ): Long

    @JvmStatic external fun feedHandle(handle: Long): Long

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

    @JvmStatic external fun setClipboardReadPolicy(handle: Long, policy: Int)

    @JvmStatic external fun setClipboardWriteEnabled(handle: Long, enabled: Boolean)

    // Lock-free reads and encoders; main thread.
    @JvmStatic private external fun modeFlags(handle: Long): Int

    fun modes(handle: Long): TerminalModes = TerminalModes(modeFlags(handle))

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
    @JvmStatic external fun resize(handle: Long, columns: Int, rows: Int, cellWidthPx: Int, cellHeightPx: Int): ByteArray?

    @JvmStatic external fun scrollViewport(handle: Long, deltaRows: Int)

    @JvmStatic external fun scrollToBottom(handle: Long)

    @JvmStatic external fun selectWord(handle: Long, column: Int, row: Int, drag: Boolean): SelectionRange?

    @JvmStatic external fun selectLine(handle: Long, column: Int, row: Int): SelectionRange?

    @JvmStatic external fun selectAll(handle: Long): SelectionRange?

    @JvmStatic external fun beginSelectionDrag(handle: Long, moveStart: Boolean): SelectionRange?

    @JvmStatic external fun beginCellSelectionDrag(handle: Long, column: Int, row: Int): Boolean

    @JvmStatic external fun extendSelectionDrag(handle: Long, column: Int, row: Int, scrollRows: Int): SelectionRange?

    @JvmStatic external fun endSelectionDrag(handle: Long)

    @JvmStatic external fun clearSelection(handle: Long)

    @JvmStatic external fun selectionText(handle: Long): String?

    @JvmStatic external fun selectionRange(handle: Long): SelectionRange?

    @JvmStatic external fun hyperlinkAt(handle: Long, column: Int, row: Int): String?

    @JvmStatic external fun rowText(handle: Long, row: Int): String?

    @JvmStatic external fun screenText(handle: Long): String

    @JvmStatic external fun transcriptText(handle: Long): String

    @JvmStatic external fun encodePaste(handle: Long, text: String, source: Int): ByteArray?

    @JvmStatic external fun isPasteSafe(text: String): Boolean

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

    @JvmStatic external fun setSearchNeedle(handle: Long, needle: String)

    @JvmStatic external fun closeSearch(handle: Long)

    @JvmStatic external fun selectSearchMatch(handle: Long, next: Boolean)

    @JvmStatic external fun searchState(handle: Long): Long

    // ARGB, or 0 when the value is not a color.
    @JvmStatic external fun parseColor(value: String): Int
}

@JvmInline
internal value class TerminalModes(private val bits: Int) {
    val isAlternateScreen: Boolean get() = bits and SessionAbi.MODE_ALTERNATE_SCREEN != 0
    val isMouseTracking: Boolean get() = bits and SessionAbi.MODE_MOUSE_TRACKING != 0
    val isMouseAlternateScroll: Boolean get() = bits and SessionAbi.MODE_MOUSE_ALTERNATE_SCROLL != 0
    val isBracketedPaste: Boolean get() = bits and SessionAbi.MODE_BRACKETED_PASTE != 0
    val isFocusEvents: Boolean get() = bits and SessionAbi.MODE_FOCUS_EVENTS != 0
    val isViewportAtBottom: Boolean get() = bits and SessionAbi.MODE_VIEWPORT_AT_BOTTOM != 0
}

internal data class SelectionRange(val startColumn: Int, val startRow: Int, val endColumn: Int, val endRow: Int)
