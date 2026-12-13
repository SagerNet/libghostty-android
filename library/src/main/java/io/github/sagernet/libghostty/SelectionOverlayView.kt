package io.github.sagernet.libghostty

import android.content.Context
import android.graphics.Canvas
import android.graphics.Rect
import android.graphics.drawable.Drawable
import android.os.Build
import android.view.ActionMode
import android.view.Menu
import android.view.MenuItem
import android.view.View
import android.widget.Magnifier
import androidx.annotation.RequiresApi

// Selection handles, magnifier and floating ActionMode anchor above the
// terminal surface; draws nothing without a selection. Touches go to the
// GhosttyTerminalView underneath, which asks handleAt() for hits.
internal class SelectionOverlayView(
    context: Context,
    private val terminalView: GhosttyTerminalView,
) : View(context) {

    enum class Handle { START, END }

    class MenuItemSpec(val title: CharSequence, val action: () -> Unit)

    private val startHandle: Drawable?
    private val endHandle: Drawable?
    private val startBounds = Rect()
    private val endBounds = Rect()
    private var startVisible = false
    private var endVisible = false
    private val handleSlopPx = (HANDLE_SLOP_DP * resources.displayMetrics.density).toInt()

    // [startColumn, startRow, endColumn, endRow] of the selection last shown.
    var range: IntArray? = null
        private set

    private var actionMode: ActionMode? = null
    private var menuAnchor = Rect()
    private var menuItems: List<MenuItemSpec> = emptyList()
    private var magnifier: Any? = null

    init {
        val attributes = context.obtainStyledAttributes(
            intArrayOf(android.R.attr.textSelectHandleLeft, android.R.attr.textSelectHandleRight),
        )
        startHandle = attributes.getDrawable(0)
        endHandle = attributes.getDrawable(1)
        attributes.recycle()
        isClickable = false
        isFocusable = false
        importantForAccessibility = IMPORTANT_FOR_ACCESSIBILITY_NO
        visibility = GONE
    }

    val isMenuShown: Boolean
        get() = actionMode != null

    // Re-reads the selection and moves the handles and the menu with it.
    fun refresh(range: IntArray?) {
        this.range = range
        val layout = terminalView.gridLayout
        if (range == null || layout == null) {
            startVisible = false
            endVisible = false
            visibility = GONE
            return
        }
        val (startColumn, startRow, endColumn, endRow) = range.toList()
        startVisible = startRow in 0 until layout.rows && startHandle != null
        endVisible = endRow in 0 until layout.rows && endHandle != null
        if (startVisible) {
            val cell = terminalView.cellRect(startColumn, startRow)
            placeHandle(startHandle!!, startBounds, cell.left, cell.bottom, hotspotFraction = 0.75f)
        }
        if (endVisible) {
            val cell = terminalView.cellRect(endColumn, endRow)
            placeHandle(endHandle!!, endBounds, cell.right, cell.bottom, hotspotFraction = 0.25f)
        }
        visibility = VISIBLE
        invalidate()
        if (actionMode != null && Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
            menuAnchor = selectionAnchor(layout, range)
            actionMode?.invalidateContentRect()
        }
    }

    private fun placeHandle(drawable: Drawable, bounds: Rect, x: Float, y: Float, hotspotFraction: Float) {
        val width = drawable.intrinsicWidth
        val height = drawable.intrinsicHeight
        val left = (x - width * hotspotFraction).toInt()
        val top = y.toInt()
        bounds.set(left, top, left + width, top + height)
    }

    // The handle under a touch, with the vertical distance from the touch to
    // the text line the handle marks.
    fun handleAt(x: Float, y: Float): Pair<Handle, Float>? {
        val startHit = startVisible && hits(startBounds, x, y)
        val endHit = endVisible && hits(endBounds, x, y)
        val handle = when {
            startHit && endHit -> if (distance(startBounds, x, y) <= distance(endBounds, x, y)) Handle.START else Handle.END
            startHit -> Handle.START
            endHit -> Handle.END
            else -> return null
        }
        val bounds = if (handle == Handle.START) startBounds else endBounds
        val cellHeight = terminalView.gridLayout?.cellHeightPx ?: 0
        return handle to (bounds.top - cellHeight / 2f - y)
    }

    private fun hits(bounds: Rect, x: Float, y: Float): Boolean =
        x >= bounds.left - handleSlopPx && x <= bounds.right + handleSlopPx &&
            y >= bounds.top - handleSlopPx && y <= bounds.bottom + handleSlopPx

    private fun distance(bounds: Rect, x: Float, y: Float): Float {
        val dx = x - bounds.exactCenterX()
        val dy = y - bounds.exactCenterY()
        return dx * dx + dy * dy
    }

    override fun onDraw(canvas: Canvas) {
        if (startVisible) startHandle?.let {
            it.bounds = startBounds
            it.draw(canvas)
        }
        if (endVisible) endHandle?.let {
            it.bounds = endBounds
            it.draw(canvas)
        }
    }

    // Magnifier.

    fun showMagnifier(x: Float, y: Float) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.P) return
        showMagnifierP(x, y)
    }

    @RequiresApi(Build.VERSION_CODES.P)
    private fun showMagnifierP(x: Float, y: Float) {
        val current = (magnifier as? Magnifier) ?: Magnifier(terminalView.surfaceView).also { magnifier = it }
        current.show(x, y)
    }

    fun dismissMagnifier() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.P) return
        (magnifier as? Magnifier)?.dismiss()
    }

    // Menu.

    fun showMenu(anchor: Rect, items: List<MenuItemSpec>) {
        dismissMenu()
        if (items.isEmpty()) return
        menuAnchor = Rect(anchor)
        menuItems = items
        actionMode = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
            terminalView.startActionMode(FloatingCallback(), ActionMode.TYPE_FLOATING)
        } else {
            terminalView.startActionMode(MenuCallback())
        }
    }

    fun dismissMenu() {
        val mode = actionMode ?: return
        actionMode = null
        mode.finish()
    }

    fun selectionAnchor(layout: TerminalGridLayout, range: IntArray): Rect {
        val firstRow = range[1].coerceIn(0, layout.rows - 1)
        val lastRow = range[3].coerceIn(0, layout.rows - 1)
        val top = terminalView.cellRect(0, firstRow)
        val bottom = terminalView.cellRect(layout.columns - 1, lastRow)
        val rect = Rect(top.left.toInt(), top.top.toInt(), bottom.right.toInt(), bottom.bottom.toInt())
        if (range[1] == range[3]) {
            rect.left = terminalView.cellRect(range[0], firstRow).left.toInt()
            rect.right = terminalView.cellRect(range[2], lastRow).right.toInt()
        }
        if (startVisible) rect.union(startBounds)
        if (endVisible) rect.union(endBounds)
        return rect
    }

    private open inner class MenuCallback : ActionMode.Callback {
        override fun onCreateActionMode(mode: ActionMode, menu: Menu): Boolean {
            menuItems.forEachIndexed { index, item ->
                menu.add(Menu.NONE, index, index, item.title).setShowAsAction(MenuItem.SHOW_AS_ACTION_IF_ROOM)
            }
            return true
        }

        override fun onPrepareActionMode(mode: ActionMode, menu: Menu): Boolean = false

        override fun onActionItemClicked(mode: ActionMode, item: MenuItem): Boolean {
            val action = menuItems.getOrNull(item.itemId)?.action ?: return false
            dismissMenu()
            action()
            return true
        }

        override fun onDestroyActionMode(mode: ActionMode) {
            if (actionMode === mode) actionMode = null
        }
    }

    @RequiresApi(Build.VERSION_CODES.M)
    private inner class FloatingCallback : ActionMode.Callback2() {
        private val delegate = MenuCallback()

        override fun onCreateActionMode(mode: ActionMode, menu: Menu): Boolean = delegate.onCreateActionMode(mode, menu)

        override fun onPrepareActionMode(mode: ActionMode, menu: Menu): Boolean = delegate.onPrepareActionMode(mode, menu)

        override fun onActionItemClicked(mode: ActionMode, item: MenuItem): Boolean = delegate.onActionItemClicked(mode, item)

        override fun onDestroyActionMode(mode: ActionMode) = delegate.onDestroyActionMode(mode)

        override fun onGetContentRect(mode: ActionMode, view: View, outRect: Rect) {
            outRect.set(menuAnchor)
        }
    }

    private companion object {
        const val HANDLE_SLOP_DP = 8f
    }
}
