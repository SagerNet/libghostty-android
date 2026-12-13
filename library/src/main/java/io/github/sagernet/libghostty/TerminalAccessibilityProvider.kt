package io.github.sagernet.libghostty

import android.graphics.Rect
import android.os.Bundle
import android.os.SystemClock
import android.view.View
import android.view.accessibility.AccessibilityEvent
import android.view.accessibility.AccessibilityNodeInfo
import android.view.accessibility.AccessibilityNodeProvider

// Virtual node per viewport row; exists only while touch exploration is enabled.
internal class TerminalAccessibilityProvider(
    private val terminalView: GhosttyTerminalView,
) : AccessibilityNodeProvider() {

    private var focusedRow = View.NO_ID
    private var announcedRows: List<String> = emptyList()
    private var announcePending = false
    private var lastAnnounceTime = 0L

    private val announceRunnable = Runnable {
        announcePending = false
        lastAnnounceTime = SystemClock.uptimeMillis()
        announceNewRows()
    }

    init {
        announcedRows = readRows()
    }

    override fun createAccessibilityNodeInfo(virtualViewId: Int): AccessibilityNodeInfo? {
        val layout = terminalView.gridLayout
        if (virtualViewId == View.NO_ID) {
            val info = AccessibilityNodeInfo.obtain(terminalView)
            terminalView.onInitializeAccessibilityNodeInfo(info)
            if (layout != null) {
                for (row in 0 until layout.rows) info.addChild(terminalView, row)
            }
            return info
        }
        if (layout == null || virtualViewId !in 0 until layout.rows) return null
        val info = AccessibilityNodeInfo.obtain(terminalView, virtualViewId)
        info.packageName = terminalView.context.packageName
        info.className = ROW_CLASS_NAME
        info.setParent(terminalView)
        info.text = rowText(virtualViewId)
        info.isEnabled = true
        info.isVisibleToUser = true
        info.isAccessibilityFocused = focusedRow == virtualViewId
        info.addAction(
            if (focusedRow == virtualViewId) {
                AccessibilityNodeInfo.AccessibilityAction.ACTION_CLEAR_ACCESSIBILITY_FOCUS
            } else {
                AccessibilityNodeInfo.AccessibilityAction.ACTION_ACCESSIBILITY_FOCUS
            },
        )
        val bounds = rowBounds(layout, virtualViewId)
        @Suppress("DEPRECATION")
        info.setBoundsInParent(bounds)
        val location = IntArray(2)
        terminalView.getLocationOnScreen(location)
        bounds.offset(location[0], location[1])
        info.setBoundsInScreen(bounds)
        return info
    }

    override fun performAction(virtualViewId: Int, action: Int, arguments: Bundle?): Boolean {
        if (virtualViewId == View.NO_ID) return terminalView.performAccessibilityAction(action, arguments)
        when (action) {
            AccessibilityNodeInfo.ACTION_ACCESSIBILITY_FOCUS -> {
                if (focusedRow == virtualViewId) return false
                focusedRow = virtualViewId
                sendRowEvent(virtualViewId, AccessibilityEvent.TYPE_VIEW_ACCESSIBILITY_FOCUSED)
                return true
            }
            AccessibilityNodeInfo.ACTION_CLEAR_ACCESSIBILITY_FOCUS -> {
                if (focusedRow != virtualViewId) return false
                focusedRow = View.NO_ID
                sendRowEvent(virtualViewId, AccessibilityEvent.TYPE_VIEW_ACCESSIBILITY_FOCUS_CLEARED)
                return true
            }
        }
        return false
    }

    override fun findFocus(focus: Int): AccessibilityNodeInfo? {
        if (focus != AccessibilityNodeInfo.FOCUS_ACCESSIBILITY || focusedRow == View.NO_ID) return null
        return createAccessibilityNodeInfo(focusedRow)
    }

    // New output was parsed (SessionNative.UI_EVENT_CONTENT).
    fun onContentChanged() {
        if (announcePending) return
        announcePending = true
        val delay = (lastAnnounceTime + ANNOUNCE_INTERVAL_MS - SystemClock.uptimeMillis()).coerceAtLeast(0)
        terminalView.postDelayed(announceRunnable, delay)
    }

    // GhosttyTerminalView.gridLayout changed.
    fun onLayoutChanged() {
        val rows = terminalView.gridLayout?.rows ?: 0
        if (focusedRow >= rows) focusedRow = View.NO_ID
        announcedRows = readRows()
        sendHostContentChanged()
    }

    fun dispose() {
        terminalView.removeCallbacks(announceRunnable)
    }

    private fun announceNewRows() {
        val rows = readRows()
        val previous = announcedRows
        announcedRows = rows
        sendHostContentChanged()
        val firstNew = firstNewRow(previous, rows)
        var lastNew = rows.size
        // Lines being typed are echoed by the keyboard already.
        if (terminalView.typedRecently(ANNOUNCE_INTERVAL_MS * 2)) {
            terminalView.cursorViewportRow()?.let { lastNew = minOf(lastNew, it) }
        }
        if (firstNew >= lastNew) return
        val text = rows.subList(firstNew, lastNew).filter { it.isNotBlank() }.joinToString("\n")
        if (text.isEmpty()) return
        terminalView.announceForAccessibility(
            if (text.length > MAX_ANNOUNCEMENT_LENGTH) text.takeLast(MAX_ANNOUNCEMENT_LENGTH) else text,
        )
    }

    private fun firstNewRow(previous: List<String>, current: List<String>): Int {
        val size = current.size
        if (previous.size != size) return 0
        var firstChanged = 0
        while (firstChanged < size && previous[firstChanged] == current[firstChanged]) firstChanged++
        if (firstChanged != 0) return firstChanged
        for (shift in 1 until size) {
            if ((0 until size - shift).all { previous[it + shift] == current[it] }) return size - shift
        }
        return 0
    }

    private fun readRows(): List<String> {
        val rows = terminalView.gridLayout?.rows ?: return emptyList()
        return List(rows) { rowText(it) }
    }

    private fun rowText(row: Int): String {
        val handle = terminalView.session?.nativeHandle?.takeIf { it != 0L } ?: return ""
        return SessionNative.rowText(handle, row)?.trimEnd().orEmpty()
    }

    private fun rowBounds(layout: TerminalGridLayout, row: Int): Rect {
        val top = terminalView.rowTopPx(row).toInt()
        return Rect(0, top, terminalView.width, top + layout.cellHeightPx)
    }

    private fun sendRowEvent(row: Int, type: Int) {
        val event = AccessibilityEvent.obtain(type)
        event.setSource(terminalView, row)
        event.packageName = terminalView.context.packageName
        event.className = ROW_CLASS_NAME
        terminalView.parent?.requestSendAccessibilityEvent(terminalView, event)
    }

    private fun sendHostContentChanged() {
        val event = AccessibilityEvent.obtain(AccessibilityEvent.TYPE_WINDOW_CONTENT_CHANGED)
        event.contentChangeTypes = AccessibilityEvent.CONTENT_CHANGE_TYPE_SUBTREE
        event.setSource(terminalView)
        event.packageName = terminalView.context.packageName
        terminalView.parent?.requestSendAccessibilityEvent(terminalView, event)
    }

    private companion object {
        const val ROW_CLASS_NAME = "android.widget.TextView"
        const val ANNOUNCE_INTERVAL_MS = 250L
        const val MAX_ANNOUNCEMENT_LENGTH = 200
    }
}
