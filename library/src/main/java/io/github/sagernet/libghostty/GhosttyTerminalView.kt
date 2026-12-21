package io.github.sagernet.libghostty

import android.content.Context
import android.content.res.Configuration
import android.graphics.Rect
import android.graphics.RectF
import android.graphics.Typeface
import android.os.Build
import android.os.PowerManager
import android.os.SystemClock
import android.util.AttributeSet
import android.util.TypedValue
import android.view.HapticFeedbackConstants
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.PointerIcon
import android.view.VelocityTracker
import android.view.View
import android.view.ViewConfiguration
import android.view.ViewTreeObserver
import android.view.WindowInsets
import android.view.WindowInsetsAnimation
import android.view.accessibility.AccessibilityManager
import android.view.accessibility.AccessibilityNodeProvider
import android.view.inputmethod.InputMethodManager
import android.widget.FrameLayout
import androidx.annotation.MainThread
import androidx.annotation.RequiresApi
import java.io.ByteArrayOutputStream
import kotlin.math.abs
import kotlin.math.exp
import kotlin.math.floor
import kotlin.math.hypot
import kotlin.math.ln
import kotlin.math.roundToInt

@MainThread
public class GhosttyTerminalView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
) : FrameLayout(context, attrs) {

    public interface Listener {
        /** The user changed the font size by pinching or with a keyboard shortcut. */
        public fun onFontSizeChanged(view: GhosttyTerminalView, fontSizeSp: Float) {}

        /** A key was pressed after the session finished. */
        public fun onFinishedSessionKey(view: GhosttyTerminalView) {}
    }

    public var listener: Listener? = null

    public var extraKeysState: GhosttyExtraKeysState? = null

    public var uiHandler: GhosttyUiHandler = GhosttyDialogUiHandler()

    public var bellHapticEnabled: Boolean = false

    /** Ignores typed input and never shows the soft keyboard; scrolling, zooming and selecting still work. */
    public var readOnly: Boolean = false
        set(value) {
            if (field == value) return
            field = value
            if (value) {
                if (imeHostView.isFocused) hideIme() else cancelImeShow()
            }
            imeHostView.onReadOnlyChanged()
        }

    /** Sees hardware key events before the terminal; returning true consumes the event. */
    public var onHardwareKeyShortcut: ((KeyEvent) -> Boolean)? = null

    public var session: GhosttyTerminalSession? = null
        set(value) {
            val session = value?.takeIf { it.nativeHandle != 0L }
            if (field === session) return
            dismissInteraction()
            field?.detach(this)
            field = session
            session?.attach(this)
            imeHostView.onSessionChanged()
            withRenderer { RendererNative.setSession(it, session?.nativeHandle ?: 0L) }
            gridLayout = null
            applyGridLayout()
            updateContentEvents()
        }

    public var typeface: Typeface = Typeface.MONOSPACE
        set(value) {
            if (field == value) return
            field = value
            onFontChanged()
        }

    public var fontSizeRangeSp: ClosedFloatingPointRange<Float> = 8f..36f
        set(value) {
            field = value
            fontSizeSp = fontSizeSp
        }

    public var fontSizeSp: Float = DEFAULT_FONT_SIZE_SP
        set(value) {
            val clamped = value.coerceIn(fontSizeRangeSp.start, fontSizeRangeSp.endInclusive)
            if (clamped == field) return
            field = clamped
            onFontChanged()
        }

    public fun selectedText(): String? =
        session?.nativeHandle?.takeIf { it != 0L && selectionActive }?.let(SessionNative::selectionText)

    /** Sends [text] as typed input, applying the sticky modifiers of [extraKeysState]. */
    public fun sendText(text: CharSequence) {
        imeHostView.sendText(text)
    }

    /** Sends an Android key code as a key press and release, applying the sticky modifiers. */
    public fun sendKey(keyCode: Int) {
        imeHostView.sendKey(keyCode)
    }

    /** Pastes [text] through the unsafe paste confirmation and the terminal's paste encoding. */
    public fun paste(text: CharSequence) {
        pasteText(text, SessionAbi.PASTE_SOURCE_TEXT)
    }

    private fun pasteText(text: CharSequence, source: Int) {
        val target = session ?: return
        if (inputHandle() == null || text.isEmpty()) return
        imeHostView.breakComposition()
        val string = text.toString()
        val send = {
            if (session === target) {
                inputHandle()?.let { handle ->
                    SessionNative.encodePaste(handle, string, source)?.let(::sendInputBytes)
                }
            }
            Unit
        }
        if (SessionNative.isPasteSafe(string)) send() else uiHandler.confirmUnsafePaste(context, send)
    }

    /** Offers the paste to [GhosttyUiHandler.onPasteRequested], then pastes the clipboard text. */
    public fun pasteFromClipboard() {
        if (inputHandle() == null) return
        extraKeysState?.consumeModifiers()
        if (uiHandler.onPasteRequested(this)) return
        session?.readClipboardText()?.let { pasteText(it, SessionAbi.PASTE_SOURCE_CLIPBOARD) }
    }

    /** Focuses the terminal and shows the soft keyboard unless a hardware keyboard is connected or [readOnly] is set. */
    public fun showIme() {
        requestIme(tapped = false)
    }

    private fun requestIme(tapped: Boolean) {
        cancelImeShow()
        pendingImeShow = !readOnly && (tapped || !hasHardwareKeyboard())
        imeHostView.requestFocus()
        consumePendingImeShow()
    }

    internal val surfaceView: InternalSurfaceView = InternalSurfaceView(context, this)

    internal val imeHostView: ImeHostView = ImeHostView(context, this)

    internal val selectionOverlayView: SelectionOverlayView = SelectionOverlayView(context, this)

    // Null until the first layout with a font and a session.
    internal var gridLayout: TerminalGridLayout? = null
        private set

    private val accessibilityManager = context.getSystemService(Context.ACCESSIBILITY_SERVICE) as AccessibilityManager

    private var accessibilityProvider: TerminalAccessibilityProvider? = null

    // Content events drive the accessibility tree and keep the selection handles on their text.
    internal val accessibilityContentEventsEnabled: Boolean
        get() = accessibilityProvider != null || selectionActive

    private val touchExplorationListener = AccessibilityManager.TouchExplorationStateChangeListener {
        updateAccessibilityProvider()
    }

    private val imm = context.getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager
    private val viewConfiguration = ViewConfiguration.get(context)
    private val touchSlop = viewConfiguration.scaledTouchSlop
    private val minFlingVelocity = viewConfiguration.scaledMinimumFlingVelocity.toFloat()
    private val maxFlingVelocity = viewConfiguration.scaledMaximumFlingVelocity.toFloat()
    private val doubleTapSlop = viewConfiguration.scaledDoubleTapSlop

    private var rasterizer: GlyphRasterizer? = null

    // Geometry.
    private var imeOverlapPx = 0
    private var imeAnimating = false
    private var viewportShiftPx = 0
    private var awaitingImeLayout = false
    private val imeLayoutListener = object : ViewTreeObserver.OnPreDrawListener {
        override fun onPreDraw(): Boolean {
            viewTreeObserver.removeOnPreDrawListener(this)
            awaitingImeLayout = false
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                rootWindowInsets?.let { imeOverlapPx = imeOverlap(it) }
            }
            applyGridLayout()
            return true
        }
    }
    private val scheduleImeLayout = Runnable {
        viewTreeObserver.addOnPreDrawListener(imeLayoutListener)
        invalidate()
    }

    // Visibility and focus.
    private var attached = false
    private var effectivelyVisible = false
    private var terminalFocused = false
    private var pendingImeShow = false
    private val retryImeShow = Runnable {
        if (canShowIme()) imm.showSoftInput(imeHostView, 0)
    }
    private val showImeRunnable = Runnable {
        if (!canShowIme()) return@Runnable
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            imeHostView.windowInsetsController?.show(WindowInsets.Type.ime())
        } else if (!imm.showSoftInput(imeHostView, 0)) {
            postOnAnimation(retryImeShow)
        }
    }

    // Preedit forwarded to the renderer; kept for renderer recreation.
    private var preeditText: String? = null
    private var preeditCursor = 0

    private var lastInputTime = 0L

    // Selection.
    private var selectionActive = false
    private var lastSelectionScrollGeneration = 0
    private val selectionRefreshCallback = Runnable { refreshSelectionDuringScroll() }
    private var selectionRefreshScheduled = false

    // Touch gestures.
    private enum class Gesture {
        NONE, PENDING, STOPPER, LONG_PRESS_PENDING, LOCAL_SCROLL, WHEEL_SCROLL, KEY_SCROLL,
        SELECTION_DRAG, TWO_FINGER_PENDING, TWO_FINGER_SCROLL, PINCH, MOUSE,
    }

    private var gesture = Gesture.NONE
    private var velocityTracker: VelocityTracker? = null
    private var downX = 0f
    private var downY = 0f
    private var lastX = 0f
    private var lastY = 0f
    private var scrollRemainderPx = 0f
    private var menuWasShown = false
    private val longPressRunnable = Runnable { onLongPress() }

    // Tap counting.
    private var tapCount = 0
    private var lastTapUpTime = 0L
    private var lastTapX = 0f
    private var lastTapY = 0f
    private val tapRunnable = Runnable { dispatchTaps() }

    private var dragOffsetY = 0f
    private var edgeScrollDirection = 0
    private val edgeScrollRunnable = Runnable { edgeScroll() }

    // Two fingers.
    private var startSpan = 0f
    private var lastFocusY = 0f
    private var startFocusY = 0f
    private var pinchStartFontSizeSp = 0f
    private var pinchScale = 1f

    // Key scrolling (alternate screen) inertia, in rows per second.
    private var keyFlingVelocity = 0f
    private var keyFlingLastTime = 0L
    private val keyFlingCallback = Runnable { stepKeyFling() }

    // Mouse.
    private var mouseButton = SessionAbi.MOUSE_BUTTON_NONE
    private var mouseClickCount = 0
    private var lastMouseDownTime = 0L
    private var mouseSelecting = false
    private var wheelRemainder = 0f
    private val wheelSettleRunnable = Runnable { releaseScroll() }

    init {
        descendantFocusability = FOCUS_AFTER_DESCENDANTS
        isFocusable = false
        clipChildren = true
        surfaceView.isFocusable = false
        addView(surfaceView, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT))
        addView(imeHostView, LayoutParams(1, 1))
        addView(selectionOverlayView, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT))
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) installImeAnimationCallback()
    }

    // Lifecycle.

    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        attached = true
        accessibilityManager.addTouchExplorationStateChangeListener(touchExplorationListener)
        updateAccessibilityProvider()
        updateEffectiveVisibility()
        if (pendingImeShow) imeHostView.requestFocus()
        consumePendingImeShow()
        applyGridLayout()
        requestApplyInsets()
    }

    override fun onDetachedFromWindow() {
        attached = false
        imeAnimating = false
        cancelImeLayout()
        cancelImeShow()
        updateEffectiveVisibility()
        accessibilityManager.removeTouchExplorationStateChangeListener(touchExplorationListener)
        updateAccessibilityProvider()
        removeCallbacks(tapRunnable)
        removeCallbacks(wheelSettleRunnable)
        super.onDetachedFromWindow()
    }

    // InternalSurfaceView created a NativeRenderer for this view.
    internal fun onRendererCreated() {
        val renderer = surfaceView.renderer.takeIf { it != 0L } ?: return
        RendererNative.setSession(renderer, session?.nativeHandle ?: 0L)
        rasterizer?.let {
            RendererNative.setFont(renderer, it, gridLayout?.originX ?: 0, gridLayout?.originY ?: 0, pinchScale)
        }
        RendererNative.setVisible(renderer, effectivelyVisible)
        RendererNative.setFocused(renderer, terminalFocused)
        RendererNative.setPreedit(renderer, preeditText, preeditCursor)
        RendererNative.setViewportShift(renderer, viewportShiftPx)
        RendererNative.setFrameRatePolicy(renderer, false, maxFrameRate())
    }

    // InternalSurfaceView is about to destroy the renderer.
    internal fun onRendererDestroying() {
        removeCallbacks(selectionRefreshCallback)
        selectionRefreshScheduled = false
        lastSelectionScrollGeneration = 0
    }

    private inline fun withRenderer(block: (Long) -> Unit) {
        val renderer = surfaceView.renderer
        if (renderer != 0L) block(renderer)
    }

    override fun onWindowVisibilityChanged(visibility: Int) {
        super.onWindowVisibilityChanged(visibility)
        updateEffectiveVisibility()
    }

    override fun onVisibilityChanged(changedView: View, visibility: Int) {
        super.onVisibilityChanged(changedView, visibility)
        updateEffectiveVisibility()
    }

    private fun updateEffectiveVisibility() {
        val visible = attached && windowVisibility == VISIBLE && isShown
        if (visible == effectivelyVisible) return
        effectivelyVisible = visible
        if (!visible) {
            if (imeHostView.isFocused) hideIme() else cancelImeShow()
            session?.cancelClipboardPrompt()
            dismissInteraction()
        } else {
            consumePendingImeShow()
        }
        withRenderer { RendererNative.setVisible(it, visible) }
    }

    // Ends every transient interaction: selection, menu, magnifier, scrolling.
    private fun dismissInteraction() {
        cancelGesture()
        stopKeyFling()
        withRenderer(RendererNative::stopScroll)
        clearSelection()
    }

    // Focus.

    internal fun onImeHostFocusChanged(focused: Boolean) {
        updateTerminalFocus()
        if (focused) consumePendingImeShow() else cancelImeShow()
    }

    internal fun onImeHostWindowFocusChanged(hasWindowFocus: Boolean) {
        updateTerminalFocus()
        if (hasWindowFocus) consumePendingImeShow()
    }

    private fun updateTerminalFocus() {
        val focused = imeHostView.isFocused && imeHostView.hasWindowFocus()
        if (focused == terminalFocused) return
        terminalFocused = focused
        withRenderer { RendererNative.setFocused(it, focused) }
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return
        SessionNative.encodeFocus(handle, focused)?.takeIf { it.isNotEmpty() }?.let { session?.sendInput(it) }
    }

    private fun canShowIme(): Boolean = effectivelyVisible && !readOnly && isAttachedToWindow &&
        imeHostView.isFocused && imeHostView.hasWindowFocus()

    private fun consumePendingImeShow() {
        if (!pendingImeShow || !canShowIme()) return
        pendingImeShow = false
        postOnAnimation(showImeRunnable)
    }

    private fun cancelImeShow() {
        pendingImeShow = false
        removeCallbacks(showImeRunnable)
        removeCallbacks(retryImeShow)
    }

    private fun hideIme() {
        cancelImeShow()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            imeHostView.windowInsetsController?.hide(WindowInsets.Type.ime())
        } else {
            imm.hideSoftInputFromWindow(windowToken, 0)
        }
    }

    private fun isImeVisible(): Boolean {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            return rootWindowInsets?.isVisible(WindowInsets.Type.ime()) == true
        }
        val frame = Rect()
        getWindowVisibleDisplayFrame(frame)
        val root = rootView
        val location = IntArray(2)
        root.getLocationOnScreen(location)
        return location[1] + root.height - frame.bottom > root.height / 5
    }

    private fun toggleIme() {
        if (readOnly) return
        if (isImeVisible() && imeHostView.isFocused) hideIme() else requestIme(tapped = true)
    }

    private fun hasHardwareKeyboard(): Boolean {
        val configuration = resources.configuration
        return configuration.keyboard == Configuration.KEYBOARD_QWERTY &&
            configuration.hardKeyboardHidden == Configuration.HARDKEYBOARDHIDDEN_NO
    }

    // Geometry and keyboard insets.

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        scheduleGridLayout()
    }

    override fun onApplyWindowInsets(insets: WindowInsets): WindowInsets {
        val overlap = imeOverlap(insets)
        if (overlap != imeOverlapPx) {
            imeOverlapPx = overlap
            scheduleGridLayout()
        }
        return super.onApplyWindowInsets(insets)
    }

    @RequiresApi(Build.VERSION_CODES.R)
    private fun installImeAnimationCallback() {
        setWindowInsetsAnimationCallback(
            object : WindowInsetsAnimation.Callback(DISPATCH_MODE_CONTINUE_ON_SUBTREE) {
                private var currentImeAnimation: WindowInsetsAnimation? = null

                override fun onPrepare(animation: WindowInsetsAnimation) {
                    if (animation.typeMask and WindowInsets.Type.ime() == 0) return
                    cancelImeLayout()
                    currentImeAnimation = animation
                    imeAnimating = true
                }

                override fun onProgress(
                    insets: WindowInsets,
                    runningAnimations: MutableList<WindowInsetsAnimation>,
                ): WindowInsets {
                    if (imeAnimating) {
                        imeOverlapPx = imeOverlap(insets)
                        updateViewportShift()
                    }
                    return insets
                }

                override fun onEnd(animation: WindowInsetsAnimation) {
                    if (animation !== currentImeAnimation || !imeAnimating) return
                    currentImeAnimation = null
                    imeAnimating = false
                    awaitingImeLayout = true
                    postOnAnimation(scheduleImeLayout)
                }
            },
        )
    }

    // How far the keyboard reaches into this view from the bottom of the window.
    private fun imeOverlap(insets: WindowInsets): Int {
        val bottom = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            insets.getInsets(WindowInsets.Type.ime()).bottom
        } else {
            @Suppress("DEPRECATION")
            insets.systemWindowInsetBottom
        }
        if (bottom == 0 || !isAttachedToWindow) return 0
        val location = IntArray(2)
        getLocationInWindow(location)
        val belowView = rootView.height - (location[1] + height)
        return (bottom - belowView).coerceIn(0, height)
    }

    private fun cancelImeLayout() {
        if (!awaitingImeLayout) return
        awaitingImeLayout = false
        removeCallbacks(scheduleImeLayout)
        viewTreeObserver.removeOnPreDrawListener(imeLayoutListener)
    }

    private fun scheduleGridLayout() {
        if (gridLayout != null && (imeAnimating || awaitingImeLayout)) {
            updateViewportShift()
        } else {
            applyGridLayout()
        }
    }

    private fun onFontChanged() {
        if (gesture == Gesture.PINCH) {
            pinchScale = 1f
            resetGestureState()
        }
        rasterizer = null
        clearSelection()
        scheduleGridLayout()
    }

    private fun applyGridLayout() {
        if (width == 0 || height == 0) return
        val fontChanged = rasterizer == null
        val rasterizer = rasterizer ?: GlyphRasterizer.obtain(
            typeface,
            TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_SP, fontSizeSp, resources.displayMetrics),
        ).also { this.rasterizer = it }
        val cellWidth = rasterizer.cellWidthPx.coerceAtLeast(1)
        val cellHeight = rasterizer.cellHeightPx.coerceAtLeast(1)
        val columns = (width / cellWidth).coerceAtLeast(1)
        val rows = ((height - imeOverlapPx) / cellHeight).coerceAtLeast(1)
        val layout = TerminalGridLayout(columns, rows, cellWidth, cellHeight, (width - columns * cellWidth) / 2, 0)
        val previous = gridLayout
        if (fontChanged) {
            withRenderer { RendererNative.setFont(it, rasterizer, layout.originX, layout.originY, pinchScale) }
        } else if (layout != previous) {
            withRenderer { RendererNative.setPadding(it, layout.originX, layout.originY) }
        }
        if (previous == null || layout != previous) {
            if (previous != null &&
                (previous.columns != columns || previous.cellWidthPx != cellWidth || previous.cellHeightPx != cellHeight)
            ) {
                clearSelection()
            }
            gridLayout = layout
            session?.resize(columns, rows, cellWidth, cellHeight)
            onGridLayoutChanged(layout)
        }
        updateViewportShift()
    }

    // While a resize is held back, the grid keeps its rows and the cursor line
    // is lifted above the keyboard.
    private fun updateViewportShift() {
        val layout = gridLayout
        val handle = session?.nativeHandle?.takeIf { it != 0L }
        var shift = 0
        if ((imeAnimating || awaitingImeLayout) && layout != null && handle != null &&
            !SessionNative.modes(handle).isAlternateScreen
        ) {
            val cursor = SessionNative.cursorViewport(handle)
            val cursorBottom = layout.originY + (SessionNative.cursorRow(cursor) + 1) * layout.cellHeightPx
            shift = (cursorBottom - (height - imeOverlapPx)).coerceAtLeast(0)
        }
        if (shift == viewportShiftPx) return
        viewportShiftPx = shift
        withRenderer { RendererNative.setViewportShift(it, shift) }
        selectionOverlayView.refresh(selectionRangeOrNull())
    }

    // Called by the view layer whenever the grid geometry changes.
    internal fun onGridLayoutChanged(layout: TerminalGridLayout) {
        gridLayout = layout
        accessibilityProvider?.onLayoutChanged()
        imeHostView.onCursorGeometryChanged()
        if (selectionActive) selectionOverlayView.refresh(selectionRangeOrNull())
    }

    // Grid coordinates.

    private fun scrollState(): RendererScrollState {
        val renderer = surfaceView.renderer
        return RendererScrollState(if (renderer != 0L) RendererNative.scrollState(renderer) else 0L)
    }

    // Top of a viewport row in view pixels as currently drawn.
    internal fun rowTopPx(row: Int): Float {
        val layout = gridLayout ?: return 0f
        return layout.originY + row * layout.cellHeightPx - viewportShiftPx - scrollState().offsetPx
    }

    internal fun cellRect(column: Int, row: Int): RectF {
        val layout = gridLayout ?: return RectF()
        val left = (layout.originX + column * layout.cellWidthPx).toFloat()
        val top = rowTopPx(row)
        return RectF(left, top, left + layout.cellWidthPx, top + layout.cellHeightPx)
    }

    private fun columnAt(x: Float): Int {
        val layout = gridLayout ?: return 0
        return floor((x - layout.originX) / layout.cellWidthPx).toInt().coerceIn(0, layout.columns - 1)
    }

    // Unclamped, so drags past the edges can be detected.
    private fun rawRowAt(y: Float): Int {
        val layout = gridLayout ?: return 0
        return floor((y - layout.originY + viewportShiftPx + scrollState().offsetPx) / layout.cellHeightPx).toInt()
    }

    private fun rowAt(y: Float): Int = rawRowAt(y).coerceIn(0, (gridLayout?.rows ?: 1) - 1)

    // Pixels relative to the grid origin, for mouse reports.
    private fun gridX(x: Float): Float = x - (gridLayout?.originX ?: 0)

    private fun gridY(y: Float): Float = y - (gridLayout?.originY ?: 0) + viewportShiftPx + scrollState().offsetPx

    internal fun cursorViewportRow(): Int? {
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return null
        val cursor = SessionNative.cursorViewport(handle)
        return if (SessionNative.cursorVisible(cursor)) SessionNative.cursorRow(cursor) else null
    }

    // Input.

    internal fun inputHandle(): Long? {
        if (readOnly) return null
        return session?.nativeHandle?.takeIf { it != 0L }
    }

    internal fun sendInputBytes(bytes: ByteArray) {
        val session = session ?: return
        if (session.isFinished) {
            listener?.onFinishedSessionKey(this)
            return
        }
        clearSelection()
        val handle = session.nativeHandle
        if (handle != 0L && !SessionNative.modes(handle).isViewportAtBottom) {
            withRenderer(RendererNative::stopScroll)
            stopKeyFling()
            SessionNative.scrollToBottom(handle)
        }
        lastInputTime = SystemClock.uptimeMillis()
        session.sendInput(bytes)
    }

    internal fun typedRecently(withinMs: Long): Boolean = SystemClock.uptimeMillis() - lastInputTime < withinMs

    internal fun setPreedit(text: String?, cursor: Int) {
        preeditText = text
        preeditCursor = cursor
        withRenderer { RendererNative.setPreedit(it, text, cursor) }
    }

    // Shortcuts the view handles itself; key down events only.
    internal fun handleLocalShortcut(event: KeyEvent): Boolean {
        val keyCode = event.keyCode
        val meta = event.isMetaPressed
        val ctrlShift = event.isCtrlPressed && event.isShiftPressed && !event.isAltPressed && !meta
        when {
            (meta || ctrlShift) && keyCode == KeyEvent.KEYCODE_C -> {
                if (!selectionActive) return false
                copySelection()
                return true
            }
            (meta || ctrlShift) && keyCode == KeyEvent.KEYCODE_V -> {
                if (readOnly) return false
                pasteFromClipboard()
                return true
            }
            meta && (keyCode == KeyEvent.KEYCODE_EQUALS || keyCode == KeyEvent.KEYCODE_PLUS ||
                keyCode == KeyEvent.KEYCODE_NUMPAD_ADD) -> {
                changeFontSizeByUser(fontSizeSp + 1f)
                return true
            }
            meta && (keyCode == KeyEvent.KEYCODE_MINUS || keyCode == KeyEvent.KEYCODE_NUMPAD_SUBTRACT) -> {
                changeFontSizeByUser(fontSizeSp - 1f)
                return true
            }
            event.isShiftPressed && !event.isCtrlPressed && !event.isAltPressed && !meta &&
                (keyCode == KeyEvent.KEYCODE_PAGE_UP || keyCode == KeyEvent.KEYCODE_PAGE_DOWN) -> {
                val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return false
                val rows = gridLayout?.rows ?: return false
                withRenderer(RendererNative::stopScroll)
                SessionNative.scrollViewport(handle, if (keyCode == KeyEvent.KEYCODE_PAGE_UP) -rows else rows)
                imeHostView.onCursorGeometryChanged()
                if (selectionActive) onSelectionChanged(selectionRangeOrNull())
                return true
            }
        }
        return false
    }

    private fun changeFontSizeByUser(sizeSp: Float) {
        val previous = fontSizeSp
        fontSizeSp = sizeSp
        if (fontSizeSp != previous) listener?.onFontSizeChanged(this, fontSizeSp)
    }

    // Selection.

    internal fun hasSelection(): Boolean = selectionActive || selectionOverlayView.isMenuShown

    private fun selectionRangeOrNull(): SelectionRange? {
        if (!selectionActive) return null
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return null
        return SessionNative.selectionRange(handle)
    }

    private fun onSelectionChanged(range: SelectionRange?) {
        val selected = range != null
        if (selectionActive != selected) {
            selectionActive = selected
            if (selected) lastSelectionScrollGeneration = scrollState().generation
            updateContentEvents()
        }
        selectionOverlayView.refresh(range)
        if (!selected) selectionOverlayView.dismissMenu()
    }

    internal fun clearSelection() {
        selectionOverlayView.dismissMenu()
        selectionOverlayView.dismissMagnifier()
        if (!selectionActive) return
        session?.nativeHandle?.takeIf { it != 0L }?.let(SessionNative::clearSelection)
        onSelectionChanged(null)
    }

    internal fun selectAll() {
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return
        onSelectionChanged(SessionNative.selectAll(handle))
        showSelectionMenu()
    }

    internal fun copySelection() {
        val text = selectedText()
        if (!text.isNullOrEmpty()) {
            session?.writeClipboardText(text)
        }
        clearSelection()
    }

    private fun selectWordOrLine(column: Int, row: Int, line: Boolean): Boolean {
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return false
        withRenderer(RendererNative::stopScroll)
        val selected = if (line) {
            SessionNative.selectLine(handle, column, row)
        } else {
            SessionNative.selectWord(handle, column, row, drag = false) ?: SessionNative.selectLine(handle, column, row)
        }
        onSelectionChanged(selected)
        return selected != null
    }

    private fun showSelectionMenu() {
        val layout = gridLayout ?: return
        val range = selectionRangeOrNull() ?: return
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return
        val items = ArrayList<SelectionOverlayView.MenuItemSpec>()
        if (range.startRow in 0 until layout.rows) {
            linkAt(handle, range.startColumn, range.startRow, httpOnly = false)?.let { url ->
                items += SelectionOverlayView.MenuItemSpec(context.getString(R.string.ghostty_open_link)) {
                    clearSelection()
                    uiHandler.openUrl(context, url)
                }
            }
        }
        items += SelectionOverlayView.MenuItemSpec(context.getString(android.R.string.copy)) { copySelection() }
        addPasteItem(items)
        items += SelectionOverlayView.MenuItemSpec(context.getString(android.R.string.selectAll)) { selectAll() }
        selectionOverlayView.showMenu(selectionOverlayView.selectionAnchor(layout, range), items)
    }

    private fun showPointMenu(x: Float, y: Float) {
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return
        val column = columnAt(x)
        val row = rowAt(y)
        val items = ArrayList<SelectionOverlayView.MenuItemSpec>()
        if (!SessionNative.modes(handle).isMouseTracking) {
            linkAt(handle, column, row, httpOnly = false)?.let { url ->
                items += SelectionOverlayView.MenuItemSpec(context.getString(R.string.ghostty_open_link)) {
                    uiHandler.openUrl(context, url)
                }
            }
        }
        addPasteItem(items)
        items += SelectionOverlayView.MenuItemSpec(context.getString(R.string.ghostty_select)) {
            if (selectWordOrLine(column, row, line = false)) showSelectionMenu()
        }
        items += SelectionOverlayView.MenuItemSpec(context.getString(android.R.string.selectAll)) { selectAll() }
        val cell = cellRect(column, row)
        selectionOverlayView.showMenu(Rect(cell.left.toInt(), cell.top.toInt(), cell.right.toInt(), cell.bottom.toInt()), items)
    }

    private fun addPasteItem(items: MutableList<SelectionOverlayView.MenuItemSpec>) {
        if (readOnly || session?.hasClipboardContent() != true) return
        items += SelectionOverlayView.MenuItemSpec(context.getString(android.R.string.paste)) {
            clearSelection()
            pasteFromClipboard()
        }
    }

    // OSC 8 hyperlink, or a URL in the row text, at a cell.
    private fun linkAt(handle: Long, column: Int, row: Int, httpOnly: Boolean): String? {
        val url = SessionNative.hyperlinkAt(handle, column, row) ?: detectUrl(handle, column, row) ?: return null
        if (httpOnly && !(url.startsWith("http://", ignoreCase = true) || url.startsWith("https://", ignoreCase = true))) {
            return null
        }
        return url
    }

    private fun detectUrl(handle: Long, column: Int, row: Int): String? {
        val text = SessionNative.rowText(handle, row) ?: return null
        // Index into the text of every column start.
        var index = 0
        var currentColumn = 0
        while (index < text.length && currentColumn < column) {
            val codePoint = text.codePointAt(index)
            currentColumn += if (isWideCodePoint(codePoint)) 2 else 1
            index += Character.charCount(codePoint)
        }
        if (currentColumn > column) return null
        for (match in URL_PATTERN.findAll(text)) {
            if (index in match.range) return match.value.trimEnd('.', ',', ';', ':', '!', '?', ')', ']', '}', '>', '"', '\'')
        }
        return null
    }

    private fun onViewportScrolled() {
        if (selectionRefreshScheduled || (!selectionActive && !imeHostView.cursorUpdatesMonitor)) return
        selectionRefreshScheduled = true
        postOnAnimation(selectionRefreshCallback)
    }

    private fun refreshSelectionDuringScroll() {
        selectionRefreshScheduled = false
        if (!effectivelyVisible) return
        val state = scrollState()
        if (state.generation != lastSelectionScrollGeneration) {
            lastSelectionScrollGeneration = state.generation
            imeHostView.onCursorGeometryChanged()
            if (selectionActive) onSelectionChanged(selectionRangeOrNull())
        }
        if (state.isAnimating) onViewportScrolled()
    }

    // Touch.

    override fun onTouchEvent(event: MotionEvent): Boolean {
        if (!effectivelyVisible || session == null || gridLayout == null) return false
        if (event.isFromSource(InputDevice.SOURCE_MOUSE) &&
            event.getToolType(event.actionIndex) == MotionEvent.TOOL_TYPE_MOUSE
        ) {
            return onMouseTouchEvent(event)
        }
        val tracker = velocityTracker ?: VelocityTracker.obtain().also { velocityTracker = it }
        tracker.addMovement(event)
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> onTouchDown(event)
            MotionEvent.ACTION_POINTER_DOWN -> onSecondPointerDown(event)
            MotionEvent.ACTION_MOVE -> onTouchMove(event)
            MotionEvent.ACTION_POINTER_UP -> onPointerUp(event)
            MotionEvent.ACTION_UP -> onTouchUp(event)
            MotionEvent.ACTION_CANCEL -> cancelGesture()
        }
        return true
    }

    private fun onTouchDown(event: MotionEvent) {
        parent?.requestDisallowInterceptTouchEvent(true)
        downX = event.x
        downY = event.y
        lastX = event.x
        lastY = event.y
        scrollRemainderPx = 0f
        menuWasShown = selectionOverlayView.isMenuShown
        val flinging = keyFlingVelocity != 0f || scrollState().isFlinging
        withRenderer(RendererNative::stopScroll)
        stopKeyFling()
        if (flinging) {
            gesture = Gesture.STOPPER
            return
        }
        gesture = Gesture.PENDING
        if (selectionActive) {
            selectionOverlayView.handleAt(event.x, event.y)?.let { (handle, offset) ->
                if (beginEndpointDrag(handle == SelectionOverlayView.Handle.START, offset)) return
            }
        }
        postDelayed(longPressRunnable, ViewConfiguration.getLongPressTimeout().toLong())
    }

    private fun onSecondPointerDown(event: MotionEvent) {
        removeCallbacks(longPressRunnable)
        when (gesture) {
            Gesture.SELECTION_DRAG, Gesture.LONG_PRESS_PENDING -> finishSelectionDrag()
            Gesture.LOCAL_SCROLL -> releaseScroll()
            Gesture.PINCH, Gesture.TWO_FINGER_SCROLL, Gesture.TWO_FINGER_PENDING -> return
            else -> Unit
        }
        if (event.pointerCount != 2) return
        gesture = Gesture.TWO_FINGER_PENDING
        startSpan = span(event)
        startFocusY = focusY(event)
        lastFocusY = startFocusY
        setInteracting(true)
    }

    private fun onTouchMove(event: MotionEvent) {
        val x = event.x
        val y = event.y
        when (gesture) {
            Gesture.PENDING, Gesture.STOPPER -> {
                if (hypot(x - downX, y - downY) < touchSlop) return
                removeCallbacks(longPressRunnable)
                beginDrag()
                lastY = y
                onTouchMove(event)
                return
            }
            Gesture.LOCAL_SCROLL -> {
                withRenderer { RendererNative.scrollBy(it, lastY - y) }
                onViewportScrolled()
            }
            Gesture.WHEEL_SCROLL, Gesture.KEY_SCROLL -> scrollByRows(lastY - y, wheel = gesture == Gesture.WHEEL_SCROLL, x)
            Gesture.LONG_PRESS_PENDING -> {
                if (hypot(x - downX, y - downY) < touchSlop) return
                gesture = Gesture.SELECTION_DRAG
                selectionOverlayView.dismissMenu()
                updateSelectionDrag(x, y)
            }
            Gesture.SELECTION_DRAG -> updateSelectionDrag(x, y)
            Gesture.TWO_FINGER_PENDING, Gesture.TWO_FINGER_SCROLL, Gesture.PINCH -> onTwoFingerMove(event)
            else -> Unit
        }
        lastX = x
        lastY = y
    }

    private fun beginDrag() {
        gesture = Gesture.NONE
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return
        if (selectionActive && beginSelectionDragFromTouch()) return
        val modes = SessionNative.modes(handle)
        gesture = when {
            modes.isMouseTracking -> Gesture.WHEEL_SCROLL
            modes.isAlternateScreen ->
                if (modes.isMouseAlternateScroll) Gesture.KEY_SCROLL else Gesture.NONE
            else -> Gesture.LOCAL_SCROLL
        }
        if (gesture == Gesture.LOCAL_SCROLL) setInteracting(true)
    }

    private fun onPointerUp(event: MotionEvent) {
        when (gesture) {
            Gesture.PINCH -> finishPinch()
            Gesture.TWO_FINGER_SCROLL -> {
                val tracker = velocityTracker
                var velocityY = 0f
                if (tracker != null && event.pointerCount >= 2) {
                    tracker.computeCurrentVelocity(1000, maxFlingVelocity)
                    velocityY = (tracker.getYVelocity(event.getPointerId(0)) + tracker.getYVelocity(event.getPointerId(1))) / 2f
                }
                if (abs(velocityY) > minFlingVelocity) startFling(-velocityY) else releaseScroll()
            }
            else -> Unit
        }
        if (gesture == Gesture.PINCH || gesture == Gesture.TWO_FINGER_SCROLL || gesture == Gesture.TWO_FINGER_PENDING) {
            gesture = Gesture.NONE
            setInteracting(false)
        }
        val remaining = if (event.actionIndex == 0) 1 else 0
        lastX = event.getX(remaining)
        lastY = event.getY(remaining)
    }

    private fun onTouchUp(event: MotionEvent) {
        removeCallbacks(longPressRunnable)
        val tracker = velocityTracker
        tracker?.computeCurrentVelocity(1000, maxFlingVelocity)
        val velocityY = tracker?.yVelocity ?: 0f
        when (gesture) {
            Gesture.STOPPER -> releaseScroll()
            Gesture.PENDING -> onTap(event.x, event.y)
            Gesture.LOCAL_SCROLL -> {
                if (abs(velocityY) > minFlingVelocity) startFling(-velocityY) else releaseScroll()
            }
            Gesture.KEY_SCROLL -> if (abs(velocityY) > minFlingVelocity) startKeyFling(-velocityY)
            Gesture.LONG_PRESS_PENDING, Gesture.SELECTION_DRAG -> finishSelectionDrag()
            else -> Unit
        }
        resetGestureState()
    }

    private fun cancelGesture() {
        removeCallbacks(longPressRunnable)
        if (gesture == Gesture.SELECTION_DRAG || gesture == Gesture.LONG_PRESS_PENDING) {
            endSelectionDrag()
            selectionOverlayView.dismissMagnifier()
        }
        if (gesture == Gesture.PINCH) {
            pinchScale = 1f
            withRenderer { RendererNative.setPinchScale(it, 1f) }
        }
        if (gesture == Gesture.LOCAL_SCROLL || gesture == Gesture.TWO_FINGER_SCROLL) releaseScroll()
        if (mouseSelecting) endSelectionDrag()
        if (gesture == Gesture.MOUSE && mouseButton != SessionAbi.MOUSE_BUTTON_NONE) {
            sendMouse(SessionAbi.MOUSE_ACTION_RELEASE, mouseButton, lastX, lastY, 0)
            mouseButton = SessionAbi.MOUSE_BUTTON_NONE
        }
        resetGestureState()
    }

    private fun resetGestureState() {
        if (gesture != Gesture.NONE) setInteracting(false)
        gesture = Gesture.NONE
        velocityTracker?.recycle()
        velocityTracker = null
        mouseSelecting = false
    }

    private fun setInteracting(interacting: Boolean) {
        withRenderer { RendererNative.setFrameRatePolicy(it, interacting, maxFrameRate()) }
    }

    private fun maxFrameRate(): Float {
        val power = context.getSystemService(Context.POWER_SERVICE) as PowerManager
        if (power.isPowerSaveMode) return 60f
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q &&
            power.currentThermalStatus >= PowerManager.THERMAL_STATUS_MODERATE
        ) {
            return 60f
        }
        return 120f
    }

    private fun startFling(velocityPxPerSecond: Float) {
        withRenderer { RendererNative.fling(it, velocityPxPerSecond) }
        onViewportScrolled()
    }

    private fun releaseScroll() {
        withRenderer(RendererNative::releaseScroll)
        onViewportScrolled()
    }

    // Single finger drags with mouse tracking send wheel events; on the
    // alternate screen they send arrow keys through alternate scroll mode.
    private fun scrollByRows(deltaPx: Float, wheel: Boolean, x: Float) {
        val cellHeight = gridLayout?.cellHeightPx ?: return
        scrollRemainderPx += deltaPx
        val rows = (scrollRemainderPx / cellHeight).toInt()
        if (rows == 0) return
        scrollRemainderPx -= rows * cellHeight
        if (wheel) sendWheel(rows, x, lastY) else sendScrollKeys(rows)
    }

    // Positive rows move towards newer output.
    private fun sendWheel(rows: Int, x: Float, y: Float) {
        val button = if (rows > 0) SessionAbi.MOUSE_BUTTON_WHEEL_DOWN else SessionAbi.MOUSE_BUTTON_WHEEL_UP
        repeat(abs(rows)) { sendMouse(SessionAbi.MOUSE_ACTION_PRESS, button, x, y, 0) }
    }

    private fun sendScrollKeys(rows: Int) {
        val handle = inputHandle() ?: return
        val keyCode = if (rows > 0) KeyEvent.KEYCODE_DPAD_DOWN else KeyEvent.KEYCODE_DPAD_UP
        val output = ByteArrayOutputStream()
        repeat(abs(rows)) {
            SessionNative.encodeKey(handle, keyCode, SessionAbi.KEY_ACTION_PRESS, 0, 0, null, false)?.let { output.write(it) }
            SessionNative.encodeKey(handle, keyCode, SessionAbi.KEY_ACTION_RELEASE, 0, 0, null, false)?.let { output.write(it) }
        }
        if (output.size() > 0) session?.sendInput(output.toByteArray())
    }

    private fun startKeyFling(velocityPxPerSecond: Float) {
        val cellHeight = gridLayout?.cellHeightPx ?: return
        keyFlingVelocity = velocityPxPerSecond
        keyFlingLastTime = SystemClock.uptimeMillis()
        scrollRemainderPx = 0f
        postOnAnimation(keyFlingCallback)
        if (cellHeight == 0) stopKeyFling()
    }

    private fun stepKeyFling() {
        if (keyFlingVelocity == 0f) return
        val now = SystemClock.uptimeMillis()
        val seconds = (now - keyFlingLastTime) / 1000f
        keyFlingLastTime = now
        scrollRemainderPx += keyFlingVelocity * seconds
        keyFlingVelocity *= exp(KEY_FLING_FRAME_RATE * seconds * ln(KEY_FLING_DECAY_PER_FRAME))
        val cellHeight = gridLayout?.cellHeightPx ?: 0
        if (cellHeight > 0) {
            val rows = (scrollRemainderPx / cellHeight).toInt()
            if (rows != 0) {
                scrollRemainderPx -= rows * cellHeight
                sendScrollKeys(rows)
            }
        }
        if (abs(keyFlingVelocity) < KEY_FLING_STOP_DP_PER_SECOND * resources.displayMetrics.density) {
            stopKeyFling()
        } else {
            postOnAnimation(keyFlingCallback)
        }
    }

    private fun stopKeyFling() {
        keyFlingVelocity = 0f
        removeCallbacks(keyFlingCallback)
    }

    // Two fingers: pinch to zoom, or drag to scroll the scrollback even when
    // the program tracks the mouse.
    private fun onTwoFingerMove(event: MotionEvent) {
        if (event.pointerCount < 2) return
        val span = span(event)
        val focus = focusY(event)
        when (gesture) {
            Gesture.TWO_FINGER_PENDING -> {
                if (abs(span - startSpan) > touchSlop * 2) {
                    gesture = Gesture.PINCH
                    clearSelection()
                    pinchStartFontSizeSp = fontSizeSp
                    startSpan = span
                } else if (abs(focus - startFocusY) > touchSlop) {
                    gesture = Gesture.TWO_FINGER_SCROLL
                    lastFocusY = focus
                }
            }
            Gesture.TWO_FINGER_SCROLL -> {
                withRenderer { RendererNative.scrollBy(it, lastFocusY - focus) }
                lastFocusY = focus
                onViewportScrolled()
            }
            Gesture.PINCH -> {
                if (startSpan <= 0f) return
                val range = fontSizeRangeSp
                val targetSize = (pinchStartFontSizeSp * span / startSpan).coerceIn(range.start, range.endInclusive)
                pinchScale = targetSize / pinchStartFontSizeSp
                withRenderer { RendererNative.setPinchScale(it, pinchScale) }
            }
            else -> Unit
        }
    }

    private fun finishPinch() {
        val size = (pinchStartFontSizeSp * pinchScale * 2f).roundToInt() / 2f
        changeFontSizeByUser(size)
        if (gesture == Gesture.PINCH) {
            pinchScale = 1f
            withRenderer { RendererNative.setPinchScale(it, 1f) }
        }
    }

    private fun span(event: MotionEvent): Float =
        hypot(event.getX(0) - event.getX(1), event.getY(0) - event.getY(1))

    private fun focusY(event: MotionEvent): Float = (event.getY(0) + event.getY(1)) / 2f

    // Taps. A single tap waits for a double tap, and a double tap for a triple.

    private fun onTap(x: Float, y: Float) {
        val now = SystemClock.uptimeMillis()
        if (tapCount > 0 && now - lastTapUpTime <= ViewConfiguration.getDoubleTapTimeout() &&
            hypot(x - lastTapX, y - lastTapY) <= doubleTapSlop
        ) {
            tapCount++
        } else {
            tapCount = 1
            menuWasShownAtFirstTap = menuWasShown
        }
        lastTapUpTime = now
        lastTapX = x
        lastTapY = y
        removeCallbacks(tapRunnable)
        if (tapCount >= 3) {
            dispatchTaps()
        } else {
            postDelayed(tapRunnable, ViewConfiguration.getDoubleTapTimeout().toLong())
        }
    }

    private var menuWasShownAtFirstTap = false

    private fun dispatchTaps() {
        removeCallbacks(tapRunnable)
        val count = tapCount
        tapCount = 0
        if (session?.nativeHandle?.takeIf { it != 0L } == null) return
        val column = columnAt(lastTapX)
        val row = rowAt(lastTapY)
        when (count) {
            1 -> onSingleTap(column, row)
            2 -> if (selectWordOrLine(column, row, line = false)) showSelectionMenu()
            else -> if (selectWordOrLine(column, row, line = true)) showSelectionMenu()
        }
    }

    private fun onSingleTap(column: Int, row: Int) {
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return
        if (selectionActive) {
            clearSelection()
            return
        }
        if (menuWasShownAtFirstTap || selectionOverlayView.isMenuShown) {
            selectionOverlayView.dismissMenu()
            return
        }
        val stickyMeta = extraKeysState?.currentMetaState() ?: 0
        if (stickyMeta != 0) extraKeysState?.consumeModifiers()
        val superKey = stickyMeta and KeyEvent.META_META_ON != 0
        val tracking = SessionNative.modes(handle).isMouseTracking
        if (tracking) {
            sendMouse(SessionAbi.MOUSE_ACTION_PRESS, SessionAbi.MOUSE_BUTTON_LEFT, lastTapX, lastTapY, stickyMeta)
            sendMouse(SessionAbi.MOUSE_ACTION_RELEASE, SessionAbi.MOUSE_BUTTON_LEFT, lastTapX, lastTapY, stickyMeta)
            if (superKey) return
            if (row == cursorViewportRow()) {
                if (!readOnly && !(isImeVisible() && imeHostView.isFocused)) requestIme(tapped = true)
                return
            }
        } else if (superKey) {
            linkAt(handle, column, row, httpOnly = false)?.let { uiHandler.openUrl(context, it) }
            return
        } else if (stickyMeta == 0) {
            linkAt(handle, column, row, httpOnly = true)?.let {
                uiHandler.openUrl(context, it)
                return
            }
        }
        toggleIme()
    }

    // Long press: select the word under the finger and keep extending the
    // selection while the finger moves; on blank cells show the menu.
    private fun onLongPress() {
        if (gesture != Gesture.PENDING) return
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return
        val column = columnAt(downX)
        val row = rowAt(downY)
        withRenderer(RendererNative::stopScroll)
        performHapticFeedback(HapticFeedbackConstants.LONG_PRESS)
        val range = SessionNative.selectWord(handle, column, row, drag = true)
        onSelectionChanged(range)
        if (range != null) {
            dragOffsetY = 0f
            gesture = Gesture.LONG_PRESS_PENDING
            selectionOverlayView.showMagnifier(downX, downY)
        } else {
            gesture = Gesture.NONE
            showPointMenu(downX, downY)
        }
    }

    private fun beginEndpointDrag(moveStart: Boolean, offsetY: Float): Boolean {
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return false
        val range = SessionNative.beginSelectionDrag(handle, moveStart) ?: return false
        onSelectionChanged(range)
        dragOffsetY = offsetY
        gesture = Gesture.SELECTION_DRAG
        selectionOverlayView.dismissMenu()
        setInteracting(true)
        return true
    }

    private fun beginSelectionDragFromTouch(): Boolean {
        val range = selectionOverlayView.range ?: return false
        val column = columnAt(downX)
        val row = rawRowAt(downY).toLong()
        val nearStart = abs(column - range.startColumn) <= 3 && abs(row - range.startRow) <= 1
        val nearEnd = abs(column - range.endColumn) <= 3 && abs(row - range.endRow) <= 1
        return beginEndpointDrag(nearStart && !nearEnd, 0f)
    }

    private fun updateSelectionDrag(x: Float, y: Float) {
        val layout = gridLayout ?: return
        val targetY = y + dragOffsetY
        val rawRow = rawRowAt(targetY)
        val direction = when {
            rawRow < 0 || targetY < layout.originY + layout.cellHeightPx / 2f -> -1
            rawRow >= layout.rows || targetY > rowTopPx(layout.rows) - layout.cellHeightPx / 2f -> 1
            else -> 0
        }
        if (direction != edgeScrollDirection) {
            edgeScrollDirection = direction
            removeCallbacks(edgeScrollRunnable)
            if (direction != 0) postDelayed(edgeScrollRunnable, EDGE_SCROLL_INTERVAL_MS)
        }
        extendSelectionTo(columnAt(x), rawRow.coerceIn(0, layout.rows - 1))
        selectionOverlayView.showMagnifier(x, cellRect(0, rawRow.coerceIn(0, layout.rows - 1)).centerY())
    }

    private fun extendSelectionTo(column: Int, row: Int, scrollRows: Int = 0) {
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return
        onSelectionChanged(SessionNative.extendSelectionDrag(handle, column, row, scrollRows))
    }

    private fun edgeScroll() {
        val direction = edgeScrollDirection
        if (direction == 0 || gesture != Gesture.SELECTION_DRAG) return
        val layout = gridLayout ?: return
        extendSelectionTo(columnAt(lastX), if (direction < 0) 0 else layout.rows - 1, direction)
        if (selectionActive) postDelayed(edgeScrollRunnable, EDGE_SCROLL_INTERVAL_MS)
    }

    private fun endSelectionDrag() {
        edgeScrollDirection = 0
        removeCallbacks(edgeScrollRunnable)
        session?.nativeHandle?.takeIf { it != 0L }?.let(SessionNative::endSelectionDrag)
    }

    private fun finishSelectionDrag() {
        endSelectionDrag()
        selectionOverlayView.dismissMagnifier()
        if (selectionActive) showSelectionMenu()
    }

    // Mouse and touchpad.

    private fun onMouseTouchEvent(event: MotionEvent): Boolean {
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return false
        val tracking = SessionNative.modes(handle).isMouseTracking
        val x = event.x
        val y = event.y
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                gesture = Gesture.MOUSE
                lastX = x
                lastY = y
                imeHostView.requestFocus()
                selectionOverlayView.dismissMenu()
                withRenderer(RendererNative::stopScroll)
                val button = mouseButtonOf(event)
                if (tracking && !readOnly) {
                    clearSelection()
                    mouseButton = button
                    sendMouse(SessionAbi.MOUSE_ACTION_PRESS, button, x, y, event.metaState)
                    return true
                }
                when (button) {
                    SessionAbi.MOUSE_BUTTON_RIGHT -> {
                        if (selectionActive) showSelectionMenu() else showPointMenu(x, y)
                    }
                    SessionAbi.MOUSE_BUTTON_LEFT -> {
                        val now = SystemClock.uptimeMillis()
                        mouseClickCount = if (now - lastMouseDownTime <= ViewConfiguration.getDoubleTapTimeout()) {
                            mouseClickCount + 1
                        } else {
                            1
                        }
                        lastMouseDownTime = now
                        val column = columnAt(x)
                        val row = rowAt(y)
                        when (mouseClickCount) {
                            1 -> {
                                clearSelection()
                                mouseSelecting = SessionNative.beginCellSelectionDrag(handle, column, row)
                                if (event.metaState and (KeyEvent.META_META_ON or KeyEvent.META_CTRL_ON) != 0) {
                                    linkAt(handle, column, row, httpOnly = false)?.let { uiHandler.openUrl(context, it) }
                                }
                            }
                            2 -> selectWordOrLine(column, row, line = false)
                            else -> selectWordOrLine(column, row, line = true)
                        }
                    }
                }
            }
            MotionEvent.ACTION_MOVE -> {
                lastX = x
                lastY = y
                if (mouseButton != SessionAbi.MOUSE_BUTTON_NONE) {
                    sendMouse(SessionAbi.MOUSE_ACTION_MOTION, mouseButton, x, y, event.metaState)
                } else if (mouseSelecting) {
                    val column = columnAt(x)
                    val row = rowAt(y)
                    extendSelectionTo(column, row)
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                if (mouseButton != SessionAbi.MOUSE_BUTTON_NONE) {
                    sendMouse(SessionAbi.MOUSE_ACTION_RELEASE, mouseButton, x, y, event.metaState)
                    mouseButton = SessionAbi.MOUSE_BUTTON_NONE
                }
                if (mouseSelecting) endSelectionDrag()
                mouseSelecting = false
                gesture = Gesture.NONE
            }
        }
        return true
    }

    private fun mouseButtonOf(event: MotionEvent): Int {
        val buttons = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) event.actionButton else 0
        val state = if (buttons != 0) buttons else event.buttonState
        return when {
            state and MotionEvent.BUTTON_SECONDARY != 0 -> SessionAbi.MOUSE_BUTTON_RIGHT
            state and MotionEvent.BUTTON_TERTIARY != 0 -> SessionAbi.MOUSE_BUTTON_MIDDLE
            else -> SessionAbi.MOUSE_BUTTON_LEFT
        }
    }

    override fun onGenericMotionEvent(event: MotionEvent): Boolean {
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return super.onGenericMotionEvent(event)
        if (!event.isFromSource(InputDevice.SOURCE_CLASS_POINTER) || gridLayout == null) {
            return super.onGenericMotionEvent(event)
        }
        val modes = SessionNative.modes(handle)
        when (event.actionMasked) {
            MotionEvent.ACTION_SCROLL -> {
                val amount = event.getAxisValue(MotionEvent.AXIS_VSCROLL)
                if (amount == 0f) return false
                clearSelection()
                val cellHeight = gridLayout!!.cellHeightPx
                // Positive AXIS_VSCROLL scrolls towards older output.
                val deltaPx = -amount * scrollFactorPx(cellHeight)
                when {
                    modes.isMouseTracking -> {
                        wheelRemainder += deltaPx
                        val rows = (wheelRemainder / cellHeight).toInt()
                        wheelRemainder -= rows * cellHeight
                        if (!readOnly && rows != 0) sendWheel(rows, event.x, event.y)
                    }
                    modes.isAlternateScreen -> {
                        if (!modes.isMouseAlternateScroll || readOnly) return true
                        wheelRemainder += deltaPx
                        val rows = (wheelRemainder / cellHeight).toInt()
                        wheelRemainder -= rows * cellHeight
                        if (rows != 0) sendScrollKeys(rows)
                    }
                    else -> {
                        withRenderer { RendererNative.scrollBy(it, deltaPx) }
                        removeCallbacks(wheelSettleRunnable)
                        postDelayed(wheelSettleRunnable, WHEEL_SETTLE_MS)
                        onViewportScrolled()
                    }
                }
                return true
            }
            MotionEvent.ACTION_HOVER_MOVE -> {
                if (modes.isMouseTracking && !readOnly) {
                    sendMouse(SessionAbi.MOUSE_ACTION_MOTION, SessionAbi.MOUSE_BUTTON_NONE, event.x, event.y, event.metaState)
                    return true
                }
            }
        }
        return super.onGenericMotionEvent(event)
    }

    private fun scrollFactorPx(cellHeight: Int): Float =
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            viewConfiguration.scaledVerticalScrollFactor
        } else {
            cellHeight * 3f
        }

    @RequiresApi(Build.VERSION_CODES.N)
    override fun onResolvePointerIcon(event: MotionEvent, pointerIndex: Int): PointerIcon? {
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return super.onResolvePointerIcon(event, pointerIndex)
        if (SessionNative.modes(handle).isMouseTracking) {
            return super.onResolvePointerIcon(event, pointerIndex)
        }
        return PointerIcon.getSystemIcon(context, PointerIcon.TYPE_TEXT)
    }

    private fun sendMouse(action: Int, button: Int, x: Float, y: Float, metaState: Int) {
        val handle = inputHandle() ?: return
        val bytes = SessionNative.encodeMouse(handle, action, button, gridX(x), gridY(y), metaState) ?: return
        if (bytes.isNotEmpty()) session?.sendInput(bytes)
    }

    // Accessibility.

    override fun getAccessibilityNodeProvider(): AccessibilityNodeProvider? =
        accessibilityProvider ?: super.getAccessibilityNodeProvider()

    private fun updateAccessibilityProvider() {
        val enabled = attached && accessibilityManager.isTouchExplorationEnabled
        if (enabled == (accessibilityProvider != null)) return
        accessibilityProvider?.dispose()
        accessibilityProvider = if (enabled) TerminalAccessibilityProvider(this) else null
        updateContentEvents()
    }

    private fun updateContentEvents() {
        session?.nativeHandle?.takeIf { it != 0L }?.let {
            SessionNative.setContentEventsEnabled(it, accessibilityContentEventsEnabled)
        }
    }

    // Called by GhosttyTerminalSession on the main thread.

    internal fun onSessionBell() {
        if (bellHapticEnabled) performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
    }

    internal fun onSessionContentChanged() {
        accessibilityProvider?.onContentChanged()
        imeHostView.onCursorGeometryChanged()
        if (selectionActive) {
            onSelectionChanged(selectionRangeOrNull())
        }
    }

    // The session is about to free its native state; detach from it now.
    internal fun onSessionClosing(session: GhosttyTerminalSession) {
        if (this.session === session) this.session = null
    }

    public companion object {
        public const val DEFAULT_FONT_SIZE_SP: Float = 14f

        private const val EDGE_SCROLL_INTERVAL_MS = 80L
        private const val WHEEL_SETTLE_MS = 150L
        private const val KEY_FLING_FRAME_RATE = 60f
        private const val KEY_FLING_DECAY_PER_FRAME = 0.92f
        private const val KEY_FLING_STOP_DP_PER_SECOND = 50f
        private val URL_PATTERN = Regex("""(?:https?|ftp|file)://[^\s<>"'`]+""", RegexOption.IGNORE_CASE)
    }
}

// Grid placement inside the view, in pixels.
internal data class TerminalGridLayout(
    val columns: Int,
    val rows: Int,
    val cellWidthPx: Int,
    val cellHeightPx: Int,
    val originX: Int,
    val originY: Int,
)

internal fun isWideCodePoint(codePoint: Int): Boolean =
    codePoint in 0x1100..0x115F || codePoint in 0x2E80..0x303E || codePoint in 0x3041..0x33FF ||
        codePoint in 0x3400..0x4DBF || codePoint in 0x4E00..0x9FFF || codePoint in 0xA000..0xA4CF ||
        codePoint in 0xAC00..0xD7A3 || codePoint in 0xF900..0xFAFF || codePoint in 0xFE30..0xFE4F ||
        codePoint in 0xFF00..0xFF60 || codePoint in 0xFFE0..0xFFE6 || codePoint in 0x1F300..0x1F64F ||
        codePoint in 0x1F900..0x1F9FF || codePoint in 0x20000..0x3FFFD
