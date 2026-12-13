package io.github.sagernet.libghostty

import android.content.ClipData
import android.content.ClipboardManager
import android.content.ComponentCallbacks2
import android.content.Context
import android.content.res.Configuration
import android.net.Uri
import android.os.Handler
import android.os.Looper
import android.util.Log
import androidx.annotation.AnyThread
import androidx.annotation.MainThread
import java.io.Closeable
import java.nio.ByteBuffer
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicBoolean
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

/**
 * Output is parsed on a thread owned by the session. State flows and [EventListener] methods are
 * updated on the main thread. [Transport.sendInput] is called on the main thread for user input
 * and on the parse thread for protocol replies; [BacklogListener] is called on the thread that
 * crossed the watermark. Both must be thread safe and must not block.
 */
public class GhosttyTerminalSession private constructor(
    context: Context,
    options: Options,
    snapshot: ByteArray?,
) : Closeable {

    public constructor(context: Context, options: Options = Options()) : this(context, options, null)

    public class Options(
        public val columns: Int = 80,
        public val rows: Int = 24,
        public val maxScrollbackBytes: Long = 16L * 1024 * 1024,
        public val reportedVersion: String = "libghostty-android",
        public val terminfoName: String? = "xterm-256color",
        public val defaultCursorStyle: GhosttyCursorStyle = GhosttyCursorStyle.BLOCK,
        public val defaultCursorBlink: Boolean = true,
    ) {
        init {
            require(columns >= 1) { "columns must be >= 1" }
            require(rows >= 1) { "rows must be >= 1" }
            require(maxScrollbackBytes >= 0) { "maxScrollbackBytes must be >= 0" }
        }
    }

    public interface EventListener {
        public fun onBell(session: GhosttyTerminalSession) {}

        public fun onNotification(session: GhosttyTerminalSession, title: String, body: String) {}
    }

    public interface Transport {
        public fun sendInput(data: ByteArray)

        public fun sendResize(columns: Int, rows: Int, widthPixels: Int, heightPixels: Int)

        public fun close()
    }

    public fun interface BacklogListener {
        /** True once 4 MiB of output is waiting to be parsed; false once it drains to 1 MiB. */
        public fun onBacklogChanged(session: GhosttyTerminalSession, backlogged: Boolean)
    }

    private val context = context.applicationContext

    private val mainHandler = Handler(Looper.getMainLooper())

    // Guards the handle against close() for the entry points callable from any thread.
    private val handleLock = Any()

    @Volatile
    private var handle: Long = SessionNative.create(
        this,
        options.columns,
        options.rows,
        options.maxScrollbackBytes,
        options.reportedVersion,
        options.terminfoName,
        options.defaultCursorStyle.nativeValue,
        options.defaultCursorBlink,
        snapshot,
    )

    /** NativeSession pointer for `ghostty_android_session_feed`; 0 after [close]. */
    public val nativeHandle: Long
        get() = handle

    public var eventListener: EventListener? = null

    @Volatile
    public var backlogListener: BacklogListener? = null

    @set:MainThread
    public var systemClipboardWriteEnabled: Boolean = true
        set(value) {
            field = value
            handle.takeIf { it != 0L }?.let { SessionNative.setClipboardWriteEnabled(it, value) }
        }

    @Volatile
    public var transport: Transport? = null
        set(value) {
            field = value
            if (value != null) {
                mainHandler.post {
                    sentColumns = 0
                    sentRows = 0
                    sendTransportResize()
                }
            }
        }

    private val _title = MutableStateFlow<String?>(null)
    public val title: StateFlow<String?> = _title.asStateFlow()

    private val _workingDirectory = MutableStateFlow<String?>(null)
    public val workingDirectory: StateFlow<String?> = _workingDirectory.asStateFlow()

    private val _progress = MutableStateFlow<GhosttyProgress?>(null)
    public val progress: StateFlow<GhosttyProgress?> = _progress.asStateFlow()

    private val _effectiveBackgroundColor = MutableStateFlow(DEFAULT_BACKGROUND)

    /** ARGB of the terminal's current default background, including OSC 11 changes. */
    public val effectiveBackgroundColor: StateFlow<Int> = _effectiveBackgroundColor.asStateFlow()

    private val _isBacklogged = MutableStateFlow(false)
    public val isBacklogged: StateFlow<Boolean> = _isBacklogged.asStateFlow()

    private val _exitStatus = MutableStateFlow<Int?>(null)

    /** Set once the output fed before [finish] has been parsed. */
    public val exitStatus: StateFlow<Int?> = _exitStatus.asStateFlow()

    private val finished = AtomicBoolean(false)

    /** True once [finish] was called; [exitStatus] follows after the remaining output is parsed. */
    public val isFinished: Boolean
        get() = finished.get()

    public val hasAttachedView: Boolean
        get() = attachedView != null

    internal var attachedView: GhosttyTerminalView? = null
        private set

    internal var activeSearch: GhosttySearchSession? = null

    @Volatile
    private var clipboardReadApproved = false
    private val clipboardReadPromptPending = AtomicBoolean(false)

    private var columns = options.columns
    private var rows = options.rows
    private var cellWidthPx = 0
    private var cellHeightPx = 0
    private var sentColumns = 0
    private var sentRows = 0
    private var sentCellWidthPx = 0
    private var sentCellHeightPx = 0
    private var resizeSendScheduled = false
    private val resizeSendRunnable = Runnable {
        resizeSendScheduled = false
        sendTransportResize()
    }

    private val drainUiEvents = Runnable { drainUiEvents() }

    init {
        if (handle == 0L) {
            check(snapshot != null) { "failed to create terminal" }
        } else {
            registerMemoryTrim(this.context)
            liveSessions.add(this)
            // The initial title, working directory and background are pending
            // without a dispatch.
            if (Looper.myLooper() == Looper.getMainLooper()) drainUiEvents() else mainHandler.post(drainUiEvents)
        }
    }

    /** Consumes the buffer's remaining bytes. Direct buffers are copied without a JVM array. */
    @AnyThread
    public fun feedOutput(buffer: ByteBuffer) {
        feed(buffer, replay = false)
    }

    @AnyThread
    public fun feedOutput(data: ByteArray, offset: Int = 0, length: Int = data.size) {
        feed(data, offset, length, replay = false)
    }

    /** Parses like [feedOutput] but drops every reply, bell, notification and clipboard access. */
    @AnyThread
    public fun feedReplay(buffer: ByteBuffer) {
        feed(buffer, replay = true)
    }

    @AnyThread
    public fun feedReplay(data: ByteArray, offset: Int = 0, length: Int = data.size) {
        feed(data, offset, length, replay = true)
    }

    private fun feed(buffer: ByteBuffer, replay: Boolean) {
        val length = buffer.remaining()
        if (length == 0) return
        if (buffer.isDirect) {
            synchronized(handleLock) {
                if (handle != 0L) SessionNative.feedBuffer(handle, buffer, buffer.position(), length, replay)
            }
        } else {
            feed(buffer.array(), buffer.arrayOffset() + buffer.position(), length, replay)
        }
        buffer.position(buffer.limit())
    }

    private fun feed(data: ByteArray, offset: Int, length: Int, replay: Boolean) {
        if (length == 0) return
        synchronized(handleLock) {
            if (handle != 0L) SessionNative.feedArray(handle, data, offset, length, replay)
        }
    }

    /** Drops output that has not been parsed yet. */
    @AnyThread
    public fun discardPendingOutput() {
        synchronized(handleLock) {
            if (handle != 0L) SessionNative.discardPendingOutput(handle)
        }
    }

    /** Clears the backlog and stops reporting it, so a producer can drain its source after exit. */
    @AnyThread
    public fun releaseBacklogForExit() {
        synchronized(handleLock) {
            if (handle != 0L) SessionNative.releaseBacklogForExit(handle)
        }
    }

    @AnyThread
    public fun finish(exitCode: Int = 0) {
        if (!finished.compareAndSet(false, true)) return
        synchronized(handleLock) {
            if (handle != 0L) SessionNative.enqueueExit(handle, exitCode)
        }
    }

    @MainThread
    public fun setTheme(theme: GhosttyTheme) {
        val handle = handle.takeIf { it != 0L } ?: return
        SessionNative.setTheme(
            handle,
            theme.foreground.toRgb(),
            theme.background.toRgb(),
            theme.cursorColor.toRgb(),
            theme.selectionBackground.toRgb(),
            theme.selectionForeground.toRgb(),
            IntArray(theme.palette.size) { theme.palette[it].toRgb() },
        )
        _effectiveBackgroundColor.value = SessionNative.effectiveBackgroundColor(handle)
    }

    @MainThread
    public fun setColorScheme(dark: Boolean) {
        val handle = handle.takeIf { it != 0L } ?: return
        SessionNative.setColorScheme(handle, dark)?.let(::sendInput)
    }

    @MainThread
    public fun setCursorStyle(style: GhosttyCursorStyle, blink: Boolean) {
        val handle = handle.takeIf { it != 0L } ?: return
        SessionNative.setCursorStyle(handle, style.nativeValue, blink)
    }

    /** At most one search is open per session; opening another closes the previous one. */
    @MainThread
    public fun openSearch(): GhosttySearchSession {
        activeSearch?.close()
        return GhosttySearchSession(this).also { activeSearch = it }
    }

    @MainThread
    public fun screenText(): String? = handle.takeIf { it != 0L }?.let(SessionNative::screenText)

    @MainThread
    public fun transcriptText(): String? = handle.takeIf { it != 0L }?.let(SessionNative::transcriptText)

    @MainThread
    public fun memoryUsageBytes(): Long = handle.takeIf { it != 0L }?.let(SessionNative::memoryUsage) ?: 0L

    /** Compresses the scrollback on the parse thread; returns immediately. */
    @AnyThread
    public fun compressScrollback() {
        synchronized(handleLock) {
            if (handle != 0L) SessionNative.compressScrollback(handle)
        }
    }

    /** The snapshot format is not stable across library versions. */
    @MainThread
    public fun saveSnapshot(): ByteArray? = handle.takeIf { it != 0L }?.let(SessionNative::encodeSnapshot)

    @AnyThread
    override fun close() {
        try {
            transport?.close()
        } catch (e: Exception) {
            Log.e(TAG, "transport close failed", e)
        }
        transport = null
        mainHandler.post {
            if (handle == 0L) return@post
            activeSearch?.close()
            attachedView?.onSessionClosing(this)
            mainHandler.removeCallbacks(drainUiEvents)
            mainHandler.removeCallbacks(resizeSendRunnable)
            liveSessions.remove(this)
            val closing = handle
            synchronized(handleLock) { handle = 0L }
            SessionNative.destroy(closing)
        }
    }

    @MainThread
    internal fun attach(view: GhosttyTerminalView) {
        check(attachedView == null || attachedView === view) { "session is already attached to another view" }
        attachedView = view
        SessionNative.setContentEventsEnabled(handle, view.accessibilityContentEventsEnabled)
    }

    @MainThread
    internal fun detach(view: GhosttyTerminalView) {
        if (attachedView !== view) return
        attachedView = null
        SessionNative.setContentEventsEnabled(handle, false)
    }

    // The view calls this once its layout settled; sizes held only for the length
    // of a keyboard animation never reach the native terminal or the transport.
    @MainThread
    internal fun resize(columns: Int, rows: Int, cellWidthPx: Int, cellHeightPx: Int) {
        if (columns == this.columns && rows == this.rows &&
            cellWidthPx == this.cellWidthPx && cellHeightPx == this.cellHeightPx
        ) {
            return
        }
        this.columns = columns
        this.rows = rows
        this.cellWidthPx = cellWidthPx
        this.cellHeightPx = cellHeightPx
        SessionNative.resize(handle, columns, rows, cellWidthPx, cellHeightPx)
        scheduleTransportResize()
    }

    @MainThread
    internal fun sendInput(data: ByteArray) {
        val currentTransport = transport ?: return
        try {
            currentTransport.sendInput(data)
        } catch (e: Exception) {
            Log.e(TAG, "transport send input failed", e)
            finish(-1)
        }
    }

    private fun scheduleTransportResize() {
        if (transport == null || cellWidthPx == 0) return
        // zsh erases its end-of-line mark by printing COLUMNS-1 spaces and a
        // carriage return, so a prompt printed before the shell learns the
        // real width leaves the mark on screen.
        if (columns != sentColumns) {
            if (resizeSendScheduled) {
                resizeSendScheduled = false
                mainHandler.removeCallbacks(resizeSendRunnable)
            }
            sendTransportResize()
            return
        }
        if (resizeSendScheduled) mainHandler.removeCallbacks(resizeSendRunnable)
        resizeSendScheduled = true
        mainHandler.postDelayed(resizeSendRunnable, RESIZE_SEND_DEBOUNCE_MS)
    }

    private fun sendTransportResize() {
        val currentTransport = transport ?: return
        if (cellWidthPx == 0) return
        if (columns == sentColumns && rows == sentRows &&
            cellWidthPx == sentCellWidthPx && cellHeightPx == sentCellHeightPx
        ) {
            return
        }
        sentColumns = columns
        sentRows = rows
        sentCellWidthPx = cellWidthPx
        sentCellHeightPx = cellHeightPx
        try {
            currentTransport.sendResize(columns, rows, columns * cellWidthPx, rows * cellHeightPx)
        } catch (e: Exception) {
            Log.e(TAG, "transport send resize failed", e)
            finish(-1)
        }
    }

    private fun drainUiEvents() {
        val handle = handle.takeIf { it != 0L } ?: return
        val events = SessionNative.takeUiEvents(handle)
        if (events and SessionNative.UI_EVENT_TITLE != 0) {
            _title.value = SessionNative.title(handle).ifEmpty { null }
        }
        if (events and SessionNative.UI_EVENT_WORKING_DIRECTORY != 0) {
            _workingDirectory.value = pwdToPath(SessionNative.workingDirectory(handle))
        }
        if (events and SessionNative.UI_EVENT_PROGRESS != 0) {
            _progress.value = progressFrom(SessionNative.progress(handle))
        }
        if (events and SessionNative.UI_EVENT_BACKGROUND_COLOR != 0) {
            _effectiveBackgroundColor.value = SessionNative.effectiveBackgroundColor(handle)
        }
        if (events and SessionNative.UI_EVENT_CLIPBOARD_WRITE != 0) {
            val text = SessionNative.takeClipboardWrite(handle)
            if (!text.isNullOrEmpty()) {
                clipboardManager.setPrimaryClip(ClipData.newPlainText(null, text))
            }
        }
        if (events and SessionNative.UI_EVENT_BELL != 0) {
            attachedView?.onSessionBell()
            eventListener?.onBell(this)
        }
        if (events and SessionNative.UI_EVENT_NOTIFICATION != 0) {
            while (true) {
                val notification = SessionNative.takeNotification(handle) ?: break
                eventListener?.onNotification(this, notification[0], notification[1])
            }
        }
        if (events and SessionNative.UI_EVENT_SEARCH != 0) {
            activeSearch?.refresh()
        }
        if (events and SessionNative.UI_EVENT_CONTENT != 0) {
            attachedView?.onSessionContentChanged()
        }
        if (events and SessionNative.UI_EVENT_EXIT != 0) {
            _exitStatus.value = SessionNative.exitCode(handle)
        }
    }

    private fun pwdToPath(raw: String): String? {
        if (raw.isEmpty()) return null
        if (!raw.startsWith("file://")) return raw
        return Uri.parse(raw).path?.takeIf { it.isNotEmpty() }
    }

    private fun progressFrom(packed: Int): GhosttyProgress? {
        if (packed < 0) return null
        val state = when (SessionNative.progressState(packed)) {
            SessionNative.PROGRESS_STATE_SET -> GhosttyProgressState.SET
            SessionNative.PROGRESS_STATE_ERROR -> GhosttyProgressState.ERROR
            SessionNative.PROGRESS_STATE_INDETERMINATE -> GhosttyProgressState.INDETERMINATE
            SessionNative.PROGRESS_STATE_PAUSE -> GhosttyProgressState.PAUSE
            else -> return null
        }
        return GhosttyProgress(state, SessionNative.progressPercent(packed))
    }

    private val clipboardManager: ClipboardManager
        get() = context.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager

    @MainThread
    internal fun readClipboardText(): String? = clipboardManager
        .primaryClip
        ?.takeIf { it.itemCount > 0 }
        ?.getItemAt(0)
        ?.coerceToText(context)
        ?.toString()

    // Parse thread.
    @Suppress("unused")
    private fun onNativeUiEvents() {
        mainHandler.post(drainUiEvents)
    }

    // Parse thread.
    @Suppress("unused")
    private fun onNativeWritePty(data: ByteArray) {
        val currentTransport = transport ?: return
        try {
            currentTransport.sendInput(data)
        } catch (e: Exception) {
            Log.e(TAG, "transport send reply failed", e)
            finish(-1)
        }
    }

    // Feeding thread or parse thread.
    @Suppress("unused")
    private fun onNativeBacklogChanged(backlogged: Boolean) {
        _isBacklogged.value = backlogged
        backlogListener?.onBacklogChanged(this, backlogged)
    }

    // Parse thread. Null denies the read; the first denied read asks the user,
    // and an approval applies to later reads.
    @Suppress("unused")
    private fun onNativeClipboardRead(granted: Boolean): String? {
        if (!granted && !clipboardReadApproved) {
            if (clipboardReadPromptPending.compareAndSet(false, true)) {
                mainHandler.post {
                    val view = attachedView
                    if (view == null) {
                        clipboardReadPromptPending.set(false)
                        return@post
                    }
                    view.uiHandler.requestClipboardRead(view.context) { approved ->
                        clipboardReadPromptPending.set(false)
                        if (approved) clipboardReadApproved = true
                    }
                }
            }
            return null
        }
        return try {
            clipboardManager.primaryClip
                ?.takeIf { it.itemCount > 0 }
                ?.getItemAt(0)
                ?.coerceToText(context)
                ?.toString()
                .orEmpty()
        } catch (e: Exception) {
            Log.e(TAG, "clipboard read failed", e)
            null
        }
    }

    // Parse thread.
    @Suppress("unused")
    private fun onNativeClipboardHasText(): Boolean = try {
        clipboardManager.hasPrimaryClip()
    } catch (e: Exception) {
        Log.e(TAG, "clipboard query failed", e)
        false
    }

    public companion object {
        /**
         * Returns null when [snapshot] is not a complete snapshot. Only [Options.reportedVersion] and
         * [Options.terminfoName] apply; every other option is restored from the snapshot.
         */
        public fun restore(
            context: Context,
            snapshot: ByteArray,
            options: Options = Options(),
        ): GhosttyTerminalSession? = GhosttyTerminalSession(context, options, snapshot).takeIf { it.handle != 0L }

        private const val TAG = "GhosttyTerminalSession"
        private const val RESIZE_SEND_DEBOUNCE_MS = 100L

        private const val DEFAULT_BACKGROUND = 0xFF000000.toInt()

        private val liveSessions: MutableSet<GhosttyTerminalSession> = ConcurrentHashMap.newKeySet()
        private val memoryTrimRegistered = AtomicBoolean(false)

        // Registers ComponentCallbacks2 once per process: compresses every live
        // session and trims the glyph caches on TRIM_MEMORY_UI_HIDDEN and above.
        private fun registerMemoryTrim(context: Context) {
            if (!memoryTrimRegistered.compareAndSet(false, true)) return
            context.registerComponentCallbacks(object : ComponentCallbacks2 {
                override fun onTrimMemory(level: Int) {
                    if (level < ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN) return
                    liveSessions.forEach { it.compressScrollback() }
                    RendererNative.trimMemory(level)
                }

                override fun onConfigurationChanged(newConfig: Configuration) {}

                @Deprecated("Deprecated in Java")
                override fun onLowMemory() {}
            })
        }

        private fun Int?.toRgb(): Int = this?.and(0xFFFFFF) ?: -1
    }
}
