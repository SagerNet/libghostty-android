package io.github.sagernet.libghostty

import android.content.ClipData
import android.content.ClipboardManager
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
            if (value && imeHostView.isFocused) hideIme()
            imeHostView.onReadOnlyChanged()
        }

    /** Sees hardware key events before the terminal; returning true consumes the event. */
    public var onHardwareKeyShortcut: ((KeyEvent) -> Boolean)? = null

    /** False while the host keeps the view attached but out of sight, such as an inactive tab. */
    public var isTerminalVisible: Boolean = true
        set(value) {
            if (field == value) return
            field = value
            if (!value && imeHostView.isFocused) hideIme()
            imeHostView.isFocusable = value
            imeHostView.isFocusableInTouchMode = value
            surfaceView.visibility = if (value) VISIBLE else INVISIBLE
            updateEffectiveVisibility()
        }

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
        pasteText(text, fromClipboard = true)
    }

    internal fun pasteText(text: CharSequence, fromClipboard: Boolean) {
        if (inputHandle() == null || text.isEmpty()) return
        imeHostView.breakComposition()
        val string = text.toString()
        val send = {
            inputHandle()?.let { handle ->
                SessionNative.encodePaste(handle, string, fromClipboard)?.let(::sendInputBytes)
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
        session?.readClipboardText()?.takeIf { it.isNotEmpty() }?.let(::paste)
    }

    /** Focuses the terminal and shows the soft keyboard unless a hardware keyboard is connected or [readOnly] is set. */
    public fun showIme() {
        requestIme(tapped = false)
    }

    private fun requestIme(tapped: Boolean) {
        imeHostView.requestFocus()
        if (readOnly || (!tapped && hasHardwareKeyboard())) return
        imeRequestedUntil = SystemClock.uptimeMillis() + IME_REQUEST_TIMEOUT_MS
        applyImeRequest()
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
    private val relayoutRunnable = Runnable { applyGridLayout() }
    private var relayoutPending = false

    // Visibility and focus.
    private var attached = false
    private var effectivelyVisible = false
    private var terminalFocused = false
    private var imeRequestedUntil = 0L

    // Preedit forwarded to the renderer; kept for renderer recreation.
    private var preeditText: String? = null
    private var preeditCursor = 0

    private var lastInputTime = 0L

    // Selection.
    private var selectionActive = false
    private var selectionRefreshUntil = 0L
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
    private var flingEndTime = 0L
    private var flingTowardsBottom = false
    private val longPressRunnable = Runnable { onLongPress() }

    // Tap counting.
    private var tapCount = 0
    private var lastTapUpTime = 0L
    private var lastTapX = 0f
    private var lastTapY = 0f
    private val tapRunnable = Runnable { dispatchTaps() }

    // Selection dragging: the fixed endpoint in viewport cells, adjusted when
    // the view scrolls under the drag.
    private var fixedColumn = 0
    private var fixedRow = 0
    private var wordStartColumn = 0
    private var wordStartRow = 0
    private var wordEndColumn = 0
    private var wordEndRow = 0
    private var dragFromWord = false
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
    private var mouseButton = SessionNative.MOUSE_BUTTON_NONE
    private var mouseClickCount = 0
    private var lastMouseDownTime = 0L
    private var mouseSelecting = false
    private var mouseAnchorColumn = 0
    private var mouseAnchorRow = 0
    private var wheelRemainder = 0f
    private val wheelSettleRunnable = Runnable { withRenderer(RendererNative::releaseScroll) }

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
        requestApplyInsets()
    }

    override fun onDetachedFromWindow() {
        if (relayoutPending) applyGridLayout()
        attached = false
        dismissInteraction()
        accessibilityManager.removeTouchExplorationStateChangeListener(touchExplorationListener)
        updateAccessibilityProvider()
        removeCallbacks(tapRunnable)
        removeCallbacks(wheelSettleRunnable)
        imeRequestedUntil = 0L
        super.onDetachedFromWindow()
        updateEffectiveVisibility()
    }

    // InternalSurfaceView created a NativeRenderer for this view.
    internal fun onRendererCreated() {
        val renderer = surfaceView.renderer.takeIf { it != 0L } ?: return
        RendererNative.setSession(renderer, session?.nativeHandle ?: 0L)
        rasterizer?.let { RendererNative.setFont(renderer, it) }
        gridLayout?.let { RendererNative.setPadding(renderer, it.originX, it.originY) }
        RendererNative.setVisible(renderer, effectivelyVisible)
        RendererNative.setFocused(renderer, terminalFocused)
        RendererNative.setPreedit(renderer, preeditText, preeditCursor)
        RendererNative.setViewportShift(renderer, viewportShiftPx)
        RendererNative.setFrameRatePolicy(renderer, false, maxFrameRate())
    }

    // InternalSurfaceView is about to destroy the renderer.
    internal fun onRendererDestroying() {
        flingEndTime = 0L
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
        val visible = attached && windowVisibility == VISIBLE && isShown && isTerminalVisible
        if (visible == effectivelyVisible) return
        effectivelyVisible = visible
        if (!visible) dismissInteraction()
        withRenderer { RendererNative.setVisible(it, visible) }
        importantForAccessibility = if (isTerminalVisible) {
            IMPORTANT_FOR_ACCESSIBILITY_AUTO
        } else {
            IMPORTANT_FOR_ACCESSIBILITY_NO_HIDE_DESCENDANTS
        }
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
        if (focused) applyImeRequest()
    }

    internal fun onImeHostWindowFocusChanged(hasWindowFocus: Boolean) {
        updateTerminalFocus()
        if (hasWindowFocus) applyImeRequest()
    }

    private fun updateTerminalFocus() {
        val focused = imeHostView.isFocused && imeHostView.hasWindowFocus()
        if (focused == terminalFocused) return
        terminalFocused = focused
        withRenderer { RendererNative.setFocused(it, focused) }
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return
        SessionNative.encodeFocus(handle, focused)?.takeIf { it.isNotEmpty() }?.let { session?.sendInput(it) }
    }

    // A show request survives a hide issued in the same frame by the previous
    // focus owner, such as a screen being popped.
    private fun applyImeRequest() {
        if (SystemClock.uptimeMillis() > imeRequestedUntil) return
        if (!isAttachedToWindow || !imeHostView.isFocused || !imeHostView.hasWindowFocus()) return
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            imeHostView.windowInsetsController?.show(WindowInsets.Type.ime())
        } else {
            imm.showSoftInput(imeHostView, 0)
        }
    }

    private fun hideIme() {
        imeRequestedUntil = 0L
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
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && insets.isVisible(WindowInsets.Type.ime())) {
            imeRequestedUntil = 0L
        } else {
            applyImeRequest()
        }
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
                override fun onPrepare(animation: WindowInsetsAnimation) {
                    if (animation.typeMask and WindowInsets.Type.ime() != 0) imeAnimating = true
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
                    if (animation.typeMask and WindowInsets.Type.ime() == 0 || !imeAnimating) return
                    imeAnimating = false
                    rootWindowInsets?.let { imeOverlapPx = imeOverlap(it) }
                    // A host padding for the keyboard lays out its final size
                    // after this callback.
                    scheduleGridLayout()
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

    // The first layout applies at once; later geometry changes wait for the
    // keyboard animation to end, or for the size to settle, so a moving
    // keyboard resizes the terminal once.
    private fun scheduleGridLayout() {
        if (gridLayout == null) {
            applyGridLayout()
            return
        }
        relayoutPending = true
        removeCallbacks(relayoutRunnable)
        if (!imeAnimating) postDelayed(relayoutRunnable, RELAYOUT_SETTLE_MS)
        updateViewportShift()
    }

    private fun onFontChanged() {
        rasterizer = null
        clearSelection()
        applyGridLayout()
    }

    private fun applyGridLayout() {
        relayoutPending = false
        removeCallbacks(relayoutRunnable)
        if (width == 0 || height == 0) return
        val rasterizer = rasterizer ?: GlyphRasterizer.obtain(
            typeface,
            TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_SP, fontSizeSp, resources.displayMetrics),
        ).also {
            rasterizer = it
            withRenderer { renderer -> RendererNative.setFont(renderer, it) }
        }
        val cellWidth = rasterizer.cellWidthPx.coerceAtLeast(1)
        val cellHeight = rasterizer.cellHeightPx.coerceAtLeast(1)
        val columns = (width / cellWidth).coerceAtLeast(1)
        val rows = ((height - imeOverlapPx) / cellHeight).coerceAtLeast(1)
        val layout = TerminalGridLayout(columns, rows, cellWidth, cellHeight, (width - columns * cellWidth) / 2, 0)
        val previous = gridLayout
        if (previous == null || layout != previous) {
            if (previous != null &&
                (previous.columns != columns || previous.cellWidthPx != cellWidth || previous.cellHeightPx != cellHeight)
            ) {
                clearSelection()
            }
            gridLayout = layout
            withRenderer { RendererNative.setPadding(it, layout.originX, layout.originY) }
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
        if (relayoutPending && layout != null && handle != null &&
            SessionNative.modeFlags(handle) and SessionNative.MODE_ALTERNATE_SCREEN == 0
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

    private fun scrollOffsetPx(): Float {
        val renderer = surfaceView.renderer
        return if (renderer != 0L) RendererNative.scrollOffset(renderer) else 0f
    }

    // Top of a viewport row in view pixels as currently drawn.
    internal fun rowTopPx(row: Int): Float {
        val layout = gridLayout ?: return 0f
        return layout.originY + row * layout.cellHeightPx - viewportShiftPx - scrollOffsetPx()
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
        return floor((y - layout.originY + viewportShiftPx + scrollOffsetPx()) / layout.cellHeightPx).toInt()
    }

    private fun rowAt(y: Float): Int = rawRowAt(y).coerceIn(0, (gridLayout?.rows ?: 1) - 1)

    // Pixels relative to the grid origin, for mouse reports.
    private fun gridX(x: Float): Float = x - (gridLayout?.originX ?: 0)

    private fun gridY(y: Float): Float = y - (gridLayout?.originY ?: 0) + viewportShiftPx + scrollOffsetPx()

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
        if (handle != 0L && SessionNative.modeFlags(handle) and SessionNative.MODE_VIEWPORT_AT_BOTTOM == 0) {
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
                onViewportScrolled()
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

    private fun selectionRangeOrNull(): IntArray? {
        if (!selectionActive) return null
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return null
        return SessionNative.selectionRange(handle)
    }

    private fun onSelectionChanged(selected: Boolean) {
        if (selectionActive != selected) {
            selectionActive = selected
            updateContentEvents()
        }
        selectionOverlayView.refresh(selectionRangeOrNull())
        if (!selected) selectionOverlayView.dismissMenu()
    }

    internal fun clearSelection() {
        selectionOverlayView.dismissMenu()
        selectionOverlayView.dismissMagnifier()
        if (!selectionActive) return
        session?.nativeHandle?.takeIf { it != 0L }?.let(SessionNative::clearSelection)
        onSelectionChanged(false)
    }

    internal fun selectAll() {
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return
        onSelectionChanged(SessionNative.selectAll(handle))
        showSelectionMenu()
    }

    internal fun copySelection() {
        val text = selectedText()
        if (!text.isNullOrEmpty()) {
            (context.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager)
                .setPrimaryClip(ClipData.newPlainText(null, text))
        }
        clearSelection()
    }

    private fun selectWordOrLine(column: Int, row: Int, line: Boolean): Boolean {
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return false
        withRenderer(RendererNative::stopScroll)
        val selected = if (line) {
            SessionNative.selectLine(handle, column, row)
        } else {
            selectWordAt(handle, column, row) || SessionNative.selectLine(handle, column, row)
        }
        onSelectionChanged(selected)
        return selected
    }

    // Blanks around the cell are not a word.
    private fun selectWordAt(handle: Long, column: Int, row: Int): Boolean {
        if (SessionNative.selectWord(handle, column, row) && !SessionNative.selectionText(handle).isNullOrBlank()) {
            return true
        }
        SessionNative.clearSelection(handle)
        return false
    }

    private fun showSelectionMenu() {
        val layout = gridLayout ?: return
        val range = selectionRangeOrNull() ?: return
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return
        val items = ArrayList<SelectionOverlayView.MenuItemSpec>()
        if (range[1] in 0 until layout.rows) {
            linkAt(handle, range[0], range[1], httpOnly = false)?.let { url ->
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
        if (SessionNative.modeFlags(handle) and SessionNative.MODE_MOUSE_TRACKING == 0) {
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
        if (readOnly) return
        val clipboard = context.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
        if (!clipboard.hasPrimaryClip()) return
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

    // Moves the handles and the menu along when the viewport scrolls while a
    // selection exists; the renderer scrolls on its own thread.
    private fun onViewportScrolled() {
        imeHostView.onCursorGeometryChanged()
        if (!selectionActive) return
        selectionRefreshUntil = SystemClock.uptimeMillis() + SELECTION_REFRESH_MS
        if (!selectionRefreshScheduled) {
            selectionRefreshScheduled = true
            postOnAnimation(selectionRefreshCallback)
        }
    }

    private fun refreshSelectionDuringScroll() {
        selectionRefreshScheduled = false
        if (!selectionActive) return
        selectionOverlayView.refresh(selectionRangeOrNull())
        if (SystemClock.uptimeMillis() < maxOf(selectionRefreshUntil, flingEndTime)) {
            selectionRefreshScheduled = true
            postOnAnimation(selectionRefreshCallback)
        }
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
        val flinging = keyFlingVelocity != 0f || (
            SystemClock.uptimeMillis() < flingEndTime &&
                !(flingTowardsBottom && session?.nativeHandle?.let(::viewportAtBottom) == true)
            )
        withRenderer(RendererNative::stopScroll)
        stopKeyFling()
        flingEndTime = 0L
        if (flinging) {
            gesture = Gesture.STOPPER
            return
        }
        gesture = Gesture.PENDING
        if (selectionActive) {
            selectionOverlayView.handleAt(event.x, event.y)?.let { (handle, offset) ->
                beginEndpointDrag(handle, offset)
                return
            }
        }
        postDelayed(longPressRunnable, ViewConfiguration.getLongPressTimeout().toLong())
    }

    private fun onSecondPointerDown(event: MotionEvent) {
        removeCallbacks(longPressRunnable)
        when (gesture) {
            Gesture.SELECTION_DRAG, Gesture.LONG_PRESS_PENDING -> finishSelectionDrag()
            Gesture.LOCAL_SCROLL -> withRenderer(RendererNative::releaseScroll)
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
                if (!dragFromWord || hypot(x - downX, y - downY) < touchSlop) return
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
        val flags = SessionNative.modeFlags(handle)
        gesture = when {
            flags and SessionNative.MODE_MOUSE_TRACKING != 0 -> Gesture.WHEEL_SCROLL
            flags and SessionNative.MODE_ALTERNATE_SCREEN != 0 ->
                if (flags and SessionNative.MODE_MOUSE_ALTERNATE_SCROLL != 0) Gesture.KEY_SCROLL else Gesture.NONE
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
                if (abs(velocityY) > minFlingVelocity) startFling(-velocityY) else withRenderer(RendererNative::releaseScroll)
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
            Gesture.STOPPER -> withRenderer(RendererNative::releaseScroll)
            Gesture.PENDING -> onTap(event.x, event.y)
            Gesture.LOCAL_SCROLL -> {
                if (abs(velocityY) > minFlingVelocity) startFling(-velocityY) else withRenderer(RendererNative::releaseScroll)
            }
            Gesture.KEY_SCROLL -> if (abs(velocityY) > minFlingVelocity) startKeyFling(-velocityY)
            Gesture.LONG_PRESS_PENDING -> {
                selectionOverlayView.dismissMagnifier()
                if (selectionActive) showSelectionMenu()
            }
            Gesture.SELECTION_DRAG -> finishSelectionDrag()
            else -> Unit
        }
        resetGestureState()
    }

    private fun cancelGesture() {
        removeCallbacks(longPressRunnable)
        if (gesture == Gesture.SELECTION_DRAG || gesture == Gesture.LONG_PRESS_PENDING) {
            stopEdgeScroll()
            selectionOverlayView.dismissMagnifier()
        }
        if (gesture == Gesture.PINCH) {
            pinchScale = 1f
            withRenderer { RendererNative.setPinchScale(it, 1f) }
        }
        if (gesture == Gesture.LOCAL_SCROLL || gesture == Gesture.TWO_FINGER_SCROLL) withRenderer(RendererNative::releaseScroll)
        if (gesture == Gesture.MOUSE && mouseButton != SessionNative.MOUSE_BUTTON_NONE) {
            sendMouse(SessionNative.MOUSE_ACTION_RELEASE, mouseButton, lastX, lastY, 0)
            mouseButton = SessionNative.MOUSE_BUTTON_NONE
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
        // Duration of the renderer's decay from this velocity to its stop threshold.
        val speed = abs(velocityPxPerSecond)
        val stop = RENDERER_FLING_STOP_ROWS_PER_SECOND * (gridLayout?.cellHeightPx ?: 0)
        val seconds = if (speed > stop && stop > 0f) ln(speed / stop) / RENDERER_FLING_DECAY_PER_SECOND else 0f
        flingEndTime = SystemClock.uptimeMillis() + (seconds * 1000).toLong() + RENDERER_SETTLE_MS
        flingTowardsBottom = velocityPxPerSecond > 0f
        onViewportScrolled()
    }

    private fun viewportAtBottom(handle: Long): Boolean =
        handle != 0L && SessionNative.modeFlags(handle) and SessionNative.MODE_VIEWPORT_AT_BOTTOM != 0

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
        val button = if (rows > 0) SessionNative.MOUSE_BUTTON_WHEEL_DOWN else SessionNative.MOUSE_BUTTON_WHEEL_UP
        repeat(abs(rows)) { sendMouse(SessionNative.MOUSE_ACTION_PRESS, button, x, y, 0) }
    }

    private fun sendScrollKeys(rows: Int) {
        val handle = inputHandle() ?: return
        val keyCode = if (rows > 0) KeyEvent.KEYCODE_DPAD_DOWN else KeyEvent.KEYCODE_DPAD_UP
        val output = ByteArrayOutputStream()
        repeat(abs(rows)) {
            SessionNative.encodeKey(handle, keyCode, SessionNative.KEY_ACTION_PRESS, 0, 0, null, false)?.let { output.write(it) }
            SessionNative.encodeKey(handle, keyCode, SessionNative.KEY_ACTION_RELEASE, 0, 0, null, false)?.let { output.write(it) }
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
        pinchScale = 1f
        withRenderer { RendererNative.setPinchScale(it, 1f) }
        changeFontSizeByUser(size)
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
        val tracking = SessionNative.modeFlags(handle) and SessionNative.MODE_MOUSE_TRACKING != 0
        if (tracking) {
            sendMouse(SessionNative.MOUSE_ACTION_PRESS, SessionNative.MOUSE_BUTTON_LEFT, lastTapX, lastTapY, stickyMeta)
            sendMouse(SessionNative.MOUSE_ACTION_RELEASE, SessionNative.MOUSE_BUTTON_LEFT, lastTapX, lastTapY, stickyMeta)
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
        if (selectWordAt(handle, column, row)) {
            onSelectionChanged(true)
            val range = selectionRangeOrNull()
            if (range != null) {
                wordStartColumn = range[0]
                wordStartRow = range[1]
                wordEndColumn = range[2]
                wordEndRow = range[3]
            }
            dragFromWord = true
            dragOffsetY = 0f
            gesture = Gesture.LONG_PRESS_PENDING
            selectionOverlayView.showMagnifier(downX, downY)
        } else {
            gesture = Gesture.NONE
            onSelectionChanged(false)
            showPointMenu(downX, downY)
        }
    }

    private fun beginEndpointDrag(handle: SelectionOverlayView.Handle, offsetY: Float) {
        val range = selectionRangeOrNull() ?: return
        if (handle == SelectionOverlayView.Handle.START) {
            fixedColumn = range[2]
            fixedRow = range[3]
        } else {
            fixedColumn = range[0]
            fixedRow = range[1]
        }
        dragFromWord = false
        dragOffsetY = offsetY
        gesture = Gesture.SELECTION_DRAG
        selectionOverlayView.dismissMenu()
        setInteracting(true)
    }

    // A drag with a selection extends it: from the endpoint the drag starts
    // near, otherwise from the selection start.
    private fun beginSelectionDragFromTouch(): Boolean {
        val range = selectionRangeOrNull()
        if (range == null) {
            onSelectionChanged(false)
            return false
        }
        val column = columnAt(downX)
        val row = rawRowAt(downY)
        val nearStart = abs(column - range[0]) <= 3 && abs(row - range[1]) <= 1
        val nearEnd = abs(column - range[2]) <= 3 && abs(row - range[3]) <= 1
        if (nearStart && !nearEnd) {
            fixedColumn = range[2]
            fixedRow = range[3]
        } else {
            fixedColumn = range[0]
            fixedRow = range[1]
        }
        dragFromWord = false
        dragOffsetY = 0f
        gesture = Gesture.SELECTION_DRAG
        selectionOverlayView.dismissMenu()
        setInteracting(true)
        return true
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

    private fun extendSelectionTo(column: Int, row: Int) {
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return
        val selected = if (dragFromWord) {
            val beforeWord = row < wordStartRow || (row == wordStartRow && column < wordStartColumn)
            if (beforeWord) {
                SessionNative.setSelection(handle, wordEndColumn, wordEndRow, column, row)
            } else {
                SessionNative.setSelection(handle, wordStartColumn, wordStartRow, column, row)
            }
        } else {
            SessionNative.setSelection(handle, fixedColumn, fixedRow, column, row)
        }
        onSelectionChanged(selected)
    }

    private fun edgeScroll() {
        val direction = edgeScrollDirection
        if (direction == 0 || gesture != Gesture.SELECTION_DRAG) return
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return
        val layout = gridLayout ?: return
        // Viewport rows of the fixed endpoints move with the content; at
        // either end of the scrollback the viewport stays.
        val before = SessionNative.selectionRange(handle)
        SessionNative.scrollViewport(handle, direction)
        val after = SessionNative.selectionRange(handle)
        val moved = if (before != null && after != null) after[1] - before[1] else 0
        fixedRow += moved
        wordStartRow += moved
        wordEndRow += moved
        extendSelectionTo(columnAt(lastX), if (direction < 0) 0 else layout.rows - 1)
        postDelayed(edgeScrollRunnable, EDGE_SCROLL_INTERVAL_MS)
    }

    private fun stopEdgeScroll() {
        edgeScrollDirection = 0
        removeCallbacks(edgeScrollRunnable)
    }

    private fun finishSelectionDrag() {
        stopEdgeScroll()
        selectionOverlayView.dismissMagnifier()
        if (selectionActive) showSelectionMenu()
    }

    // Mouse and touchpad.

    private fun onMouseTouchEvent(event: MotionEvent): Boolean {
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return false
        val tracking = SessionNative.modeFlags(handle) and SessionNative.MODE_MOUSE_TRACKING != 0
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
                    sendMouse(SessionNative.MOUSE_ACTION_PRESS, button, x, y, event.metaState)
                    return true
                }
                when (button) {
                    SessionNative.MOUSE_BUTTON_RIGHT -> {
                        if (selectionActive) showSelectionMenu() else showPointMenu(x, y)
                    }
                    SessionNative.MOUSE_BUTTON_LEFT -> {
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
                                mouseAnchorColumn = column
                                mouseAnchorRow = row
                                mouseSelecting = true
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
                if (mouseButton != SessionNative.MOUSE_BUTTON_NONE) {
                    sendMouse(SessionNative.MOUSE_ACTION_MOTION, mouseButton, x, y, event.metaState)
                } else if (mouseSelecting) {
                    val column = columnAt(x)
                    val row = rowAt(y)
                    if (selectionActive || column != mouseAnchorColumn || row != mouseAnchorRow) {
                        onSelectionChanged(SessionNative.setSelection(handle, mouseAnchorColumn, mouseAnchorRow, column, row))
                    }
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                if (mouseButton != SessionNative.MOUSE_BUTTON_NONE) {
                    sendMouse(SessionNative.MOUSE_ACTION_RELEASE, mouseButton, x, y, event.metaState)
                    mouseButton = SessionNative.MOUSE_BUTTON_NONE
                }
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
            state and MotionEvent.BUTTON_SECONDARY != 0 -> SessionNative.MOUSE_BUTTON_RIGHT
            state and MotionEvent.BUTTON_TERTIARY != 0 -> SessionNative.MOUSE_BUTTON_MIDDLE
            else -> SessionNative.MOUSE_BUTTON_LEFT
        }
    }

    override fun onGenericMotionEvent(event: MotionEvent): Boolean {
        val handle = session?.nativeHandle?.takeIf { it != 0L } ?: return super.onGenericMotionEvent(event)
        if (!event.isFromSource(InputDevice.SOURCE_CLASS_POINTER) || gridLayout == null) {
            return super.onGenericMotionEvent(event)
        }
        val flags = SessionNative.modeFlags(handle)
        when (event.actionMasked) {
            MotionEvent.ACTION_SCROLL -> {
                val amount = event.getAxisValue(MotionEvent.AXIS_VSCROLL)
                if (amount == 0f) return false
                clearSelection()
                val cellHeight = gridLayout!!.cellHeightPx
                // Positive AXIS_VSCROLL scrolls towards older output.
                val deltaPx = -amount * scrollFactorPx(cellHeight)
                when {
                    flags and SessionNative.MODE_MOUSE_TRACKING != 0 -> {
                        wheelRemainder += deltaPx
                        val rows = (wheelRemainder / cellHeight).toInt()
                        wheelRemainder -= rows * cellHeight
                        if (!readOnly && rows != 0) sendWheel(rows, event.x, event.y)
                    }
                    flags and SessionNative.MODE_ALTERNATE_SCREEN != 0 -> {
                        if (flags and SessionNative.MODE_MOUSE_ALTERNATE_SCROLL == 0 || readOnly) return true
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
                if (flags and SessionNative.MODE_MOUSE_TRACKING != 0 && !readOnly) {
                    sendMouse(SessionNative.MOUSE_ACTION_MOTION, SessionNative.MOUSE_BUTTON_NONE, event.x, event.y, event.metaState)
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
        if (SessionNative.modeFlags(handle) and SessionNative.MODE_MOUSE_TRACKING != 0) {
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
            val range = selectionRangeOrNull()
            if (range == null) onSelectionChanged(false) else selectionOverlayView.refresh(range)
        }
    }

    // The session is about to free its native state; detach from it now.
    internal fun onSessionClosing(session: GhosttyTerminalSession) {
        if (this.session === session) this.session = null
    }

    public companion object {
        public const val DEFAULT_FONT_SIZE_SP: Float = 14f

        private const val IME_REQUEST_TIMEOUT_MS = 1000L
        private const val RELAYOUT_SETTLE_MS = 48L
        private const val EDGE_SCROLL_INTERVAL_MS = 80L
        private const val SELECTION_REFRESH_MS = 300L
        private const val WHEEL_SETTLE_MS = 150L
        private const val RENDERER_FLING_DECAY_PER_SECOND = 2f
        private const val RENDERER_FLING_STOP_ROWS_PER_SECOND = 1.5f
        private const val RENDERER_SETTLE_MS = 120L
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
