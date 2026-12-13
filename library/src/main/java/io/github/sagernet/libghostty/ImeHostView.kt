package io.github.sagernet.libghostty

import android.content.Context
import android.graphics.Matrix
import android.graphics.RectF
import android.os.Build
import android.os.SystemClock
import android.text.Editable
import android.text.Selection
import android.text.SpannableStringBuilder
import android.text.InputType
import android.view.KeyCharacterMap
import android.view.KeyEvent
import android.view.View
import android.view.inputmethod.BaseInputConnection
import android.view.inputmethod.CursorAnchorInfo
import android.view.inputmethod.EditorBoundsInfo
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.ExtractedText
import android.view.inputmethod.ExtractedTextRequest
import android.view.inputmethod.InputConnection
import android.view.inputmethod.InputMethodManager
import android.view.inputmethod.TextAttribute
import androidx.annotation.RequiresApi
import java.io.ByteArrayOutputStream
import java.text.BreakIterator

// 1x1 focus target holding the InputConnection and hardware key dispatch for
// its GhosttyTerminalView.
//
// The editable is a real buffer the IME reads back: a sentinel followed by the
// text typed since the last line break, plus the composing text. After every
// edit batch the part of it the terminal has (the whole buffer, minus a local
// preedit) is diffed against what was sent before, and the difference is sent
// as backspaces followed by typed text, so any IME edit pattern (commit,
// streamed composing, autocorrect replacement, word deletion) reaches the
// shell's line editor as the same edit.
internal class ImeHostView(
    context: Context,
    private val terminalView: GhosttyTerminalView,
) : View(context) {

    private val imm = context.getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager

    private val editable = SpannableStringBuilder(SENTINEL)

    // The part of `editable` the terminal has received.
    private var sent = SENTINEL

    private var composing = false
    private var preeditMode = false
    private var composingCodePoints = 0
    private var preeditShown = false
    private var composingFromRegion = false

    private var batchDepth = 0
    private val output = ByteArrayOutputStream()
    private var resetAfterBatch = false
    private var restartAfterBatch = false

    private var extractedTextToken = -1
    private var cursorUpdatesMonitor = false

    private var deadChar = 0
    private val consumedShortcutKeys = HashSet<Int>()

    // Recent single characters sent from hardware key events and from IME commits,
    // with their uptime, to drop the copy some IMEs deliver through the other path.
    private val recentKeyChars = ArrayDeque<Long>()
    private val recentCommitChars = ArrayDeque<Long>()

    init {
        isFocusable = true
        isFocusableInTouchMode = true
        importantForAccessibility = IMPORTANT_FOR_ACCESSIBILITY_NO
    }

    override fun onCheckIsTextEditor(): Boolean = !terminalView.readOnly

    override fun onCreateInputConnection(outAttrs: EditorInfo): InputConnection? {
        if (terminalView.readOnly) return null
        outAttrs.inputType = InputType.TYPE_CLASS_TEXT or
            InputType.TYPE_TEXT_FLAG_MULTI_LINE or
            InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
        outAttrs.imeOptions = EditorInfo.IME_FLAG_NO_FULLSCREEN or EditorInfo.IME_FLAG_NO_EXTRACT_UI
        if (batchDepth > 0) {
            batchDepth = 0
            reconcile()
            flushOutput()
        }
        resetAfterBatch = false
        restartAfterBatch = false
        endComposition()
        resetEditable()
        outAttrs.initialSelStart = Selection.getSelectionStart(editable)
        outAttrs.initialSelEnd = Selection.getSelectionEnd(editable)
        extractedTextToken = -1
        cursorUpdatesMonitor = false
        return TerminalInputConnection()
    }

    override fun onFocusChanged(gainFocus: Boolean, direction: Int, previouslyFocusedRect: android.graphics.Rect?) {
        super.onFocusChanged(gainFocus, direction, previouslyFocusedRect)
        terminalView.onImeHostFocusChanged(gainFocus)
    }

    override fun onWindowFocusChanged(hasWindowFocus: Boolean) {
        super.onWindowFocusChanged(hasWindowFocus)
        terminalView.onImeHostWindowFocusChanged(hasWindowFocus)
    }

    // Input the user starts outside the IME (extra keys, paste, a hardware
    // shortcut) ends the composition: a local preedit is sent first, and the IME
    // is restarted so it drops the composition it still holds.
    fun breakComposition() {
        // Within an IME batch the IME itself is the source of the input.
        if (batchDepth > 0) return
        if (!composing) {
            resetEditableIfDirty()
            return
        }
        edit {
            BaseInputConnection.removeComposingSpans(editable)
            resetAfterBatch = true
            restartAfterBatch = true
        }
    }

    fun onReadOnlyChanged() {
        endComposition()
        resetEditable()
        imm.restartInput(this)
    }

    fun onSessionChanged() {
        endComposition()
        resetEditable()
        output.reset()
        imm.restartInput(this)
    }

    // Grid geometry, scroll position or the cursor moved.
    fun onCursorGeometryChanged() {
        if (cursorUpdatesMonitor) sendCursorAnchorInfo()
    }

    // Key handling.

    override fun onKeyPreIme(keyCode: Int, event: KeyEvent): Boolean {
        if (event.action == KeyEvent.ACTION_DOWN) {
            if (terminalView.onHardwareKeyShortcut?.invoke(event) == true) {
                consumedShortcutKeys.add(keyCode)
                return true
            }
        } else if (event.action == KeyEvent.ACTION_UP && consumedShortcutKeys.remove(keyCode)) {
            return true
        }
        if (keyCode == KeyEvent.KEYCODE_BACK) {
            if (!terminalView.hasSelection()) return false
            if (event.action == KeyEvent.ACTION_UP) terminalView.clearSelection()
            return true
        }
        if (isSystemKey(event)) return false
        val bypassIme = event.isCtrlPressed || event.isAltPressed || event.isMetaPressed ||
            (!composing && (keyCode == KeyEvent.KEYCODE_ESCAPE || isFunctionKey(keyCode)))
        return bypassIme && handleKey(event, fromIme = false)
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean =
        handleKey(event, fromIme = false) || super.onKeyDown(keyCode, event)

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean =
        handleKey(event, fromIme = false) || super.onKeyUp(keyCode, event)

    override fun onKeyMultiple(keyCode: Int, repeatCount: Int, event: KeyEvent): Boolean =
        handleKey(event, fromIme = false) || super.onKeyMultiple(keyCode, repeatCount, event)

    private fun handleKey(event: KeyEvent, fromIme: Boolean): Boolean {
        if (isSystemKey(event)) return false
        val session = terminalView.session ?: return false
        val handle = session.nativeHandle.takeIf { it != 0L } ?: return false
        if (session.isFinished) {
            if (event.action == KeyEvent.ACTION_DOWN) terminalView.listener?.onFinishedSessionKey(terminalView)
            return true
        }
        @Suppress("DEPRECATION")
        if (event.action == KeyEvent.ACTION_MULTIPLE) {
            val characters = event.characters ?: return false
            if (terminalView.readOnly) return true
            endLine()
            edit { sendTyped(characters) }
            return true
        }
        val action = when (event.action) {
            KeyEvent.ACTION_DOWN -> if (event.repeatCount > 0) SessionNative.KEY_ACTION_REPEAT else SessionNative.KEY_ACTION_PRESS
            KeyEvent.ACTION_UP -> SessionNative.KEY_ACTION_RELEASE
            else -> return false
        }
        if (action != SessionNative.KEY_ACTION_RELEASE && terminalView.handleLocalShortcut(event)) {
            consumedShortcutKeys.add(event.keyCode)
            return true
        }
        if (terminalView.readOnly) return false
        val modifierKey = isModifierKey(event.keyCode)
        val stickyMeta = if (action == SessionNative.KEY_ACTION_PRESS && !modifierKey) {
            terminalView.extraKeysState?.currentMetaState() ?: 0
        } else {
            0
        }
        val metaState = event.metaState or stickyMeta
        // Right Alt is AltGr and selects layout characters; left Alt is sent as
        // an ESC prefix over the base character.
        var unicodeMask = KeyEvent.META_CTRL_MASK or KeyEvent.META_META_MASK
        if (metaState and KeyEvent.META_ALT_RIGHT_ON == 0) {
            unicodeMask = unicodeMask or KeyEvent.META_ALT_ON or KeyEvent.META_ALT_LEFT_ON
        }
        var unicode = event.getUnicodeChar(metaState and unicodeMask.inv())
        var deadKey = false
        if (unicode and KeyCharacterMap.COMBINING_ACCENT != 0) {
            if (action == SessionNative.KEY_ACTION_PRESS) deadChar = unicode and KeyCharacterMap.COMBINING_ACCENT_MASK
            deadKey = true
            unicode = 0
        } else if (deadChar != 0 && action == SessionNative.KEY_ACTION_PRESS && unicode != 0) {
            val combined = KeyCharacterMap.getDeadChar(deadChar, unicode)
            if (combined > 0) unicode = combined
            deadChar = 0
        }
        val hardware = !fromIme && isHardwareEvent(event)
        if (hardware && action == SessionNative.KEY_ACTION_PRESS && unicode != 0 && stickyMeta == 0 &&
            metaState and (KeyEvent.META_CTRL_MASK or KeyEvent.META_META_MASK) == 0
        ) {
            if (takeRecent(recentCommitChars, unicode)) return true
            remember(recentKeyChars, unicode)
        }
        if (action == SessionNative.KEY_ACTION_PRESS && !modifierKey && !deadKey) endLine()
        val bytes = SessionNative.encodeKey(
            handle,
            event.keyCode,
            action,
            metaState,
            event.getUnicodeChar(0),
            if (unicode != 0) String(Character.toChars(unicode)) else null,
            deadKey,
        )
        if (bytes == null || bytes.isEmpty()) return deadKey
        if (stickyMeta != 0) terminalView.extraKeysState?.consumeModifiers()
        queueOutput(bytes)
        return true
    }

    // Public input entry points of GhosttyTerminalView.

    fun sendKey(keyCode: Int) {
        val handle = terminalView.inputHandle() ?: return
        breakComposition()
        val meta = terminalView.extraKeysState?.currentMetaState() ?: 0
        sendKeyPress(handle, keyCode, meta, 0, null)
        if (meta != 0) terminalView.extraKeysState?.consumeModifiers()
    }

    fun sendText(text: CharSequence) {
        if (terminalView.inputHandle() == null || text.isEmpty()) return
        breakComposition()
        val string = text.toString()
        edit { if (!sendWithStickyModifiers(string)) sendTyped(string) }
    }

    // Typed text: a lone line break is the Enter key, other text with line
    // breaks is a paste, anything else is typed key by key.
    private fun sendTyped(text: String) {
        val handle = terminalView.inputHandle() ?: return
        when {
            text == "\n" || text == "\r" || text == "\r\n" -> {
                sendKeyPress(handle, KeyEvent.KEYCODE_ENTER, 0, '\r'.code, "\r")
                resetAfterBatch = true
            }
            text.indexOf('\n') >= 0 || text.indexOf('\r') >= 0 -> {
                flushOutput()
                terminalView.pasteText(text, fromClipboard = false)
                resetAfterBatch = true
            }
            else -> {
                val iterator = BreakIterator.getCharacterInstance()
                iterator.setText(text)
                var start = iterator.first()
                var end = iterator.next()
                while (end != BreakIterator.DONE) {
                    val grapheme = text.substring(start, end)
                    val codePoint = grapheme.codePointAt(0)
                    if (Character.charCount(codePoint) == grapheme.length) {
                        val (keyCode, shift) = keyCodeForCodePoint(codePoint)
                        sendKeyPress(
                            handle,
                            keyCode,
                            if (shift) KeyEvent.META_SHIFT_ON else 0,
                            Character.toLowerCase(codePoint),
                            grapheme,
                        )
                    } else {
                        sendKeyPress(handle, KeyEvent.KEYCODE_UNKNOWN, 0, 0, grapheme)
                    }
                    start = end
                    end = iterator.next()
                }
            }
        }
    }

    private fun sendBackspaces(count: Int) {
        val handle = terminalView.inputHandle() ?: return
        repeat(count) { sendKeyPress(handle, KeyEvent.KEYCODE_DEL, 0, 0, null) }
    }

    // A single character typed while a sticky modifier is armed or locked is
    // sent as that key with the modifiers; Hangul jamo of the 2-set layout are
    // sent as the Latin letter on the same key.
    private fun sendWithStickyModifiers(text: String): Boolean {
        val extraKeys = terminalView.extraKeysState ?: return false
        val meta = extraKeys.currentMetaState()
        if (meta == 0 || text.isEmpty() || text.codePointCount(0, text.length) != 1) return false
        val handle = terminalView.inputHandle() ?: return false
        val codePoint = hangulToQwerty(text.codePointAt(0))
        val (keyCode, shift) = keyCodeForCodePoint(codePoint)
        sendKeyPress(
            handle,
            keyCode,
            meta or if (shift) KeyEvent.META_SHIFT_ON else 0,
            Character.toLowerCase(codePoint),
            String(Character.toChars(codePoint)),
        )
        extraKeys.consumeModifiers()
        return true
    }

    private fun sendKeyPress(handle: Long, keyCode: Int, metaState: Int, unshifted: Int, text: String?) {
        SessionNative.encodeKey(handle, keyCode, SessionNative.KEY_ACTION_PRESS, metaState, unshifted, text, false)
            ?.let(::queueOutput)
        SessionNative.encodeKey(handle, keyCode, SessionNative.KEY_ACTION_RELEASE, metaState, unshifted, text, false)
            ?.let(::queueOutput)
    }

    private fun queueOutput(bytes: ByteArray) {
        if (bytes.isEmpty()) return
        if (batchDepth > 0) {
            output.write(bytes)
        } else {
            terminalView.sendInputBytes(bytes)
        }
    }

    private fun flushOutput() {
        if (output.size() == 0) return
        val bytes = output.toByteArray()
        output.reset()
        terminalView.sendInputBytes(bytes)
    }

    // Editable state.

    private inline fun edit(block: () -> Unit) {
        batchDepth++
        try {
            block()
        } finally {
            if (--batchDepth == 0) finishBatch()
        }
    }

    private fun finishBatch() {
        reconcile()
        flushOutput()
        if (resetAfterBatch) {
            resetAfterBatch = false
            endComposition()
            resetEditable()
        }
        if (restartAfterBatch) {
            restartAfterBatch = false
            imm.restartInput(this)
            return
        }
        reportState()
    }

    // Sends the difference between what the terminal has and what the
    // editable now holds, and updates the preedit.
    private fun reconcile() {
        if (editable.isEmpty() || editable[0] != SENTINEL[0]) {
            // The sentinel was deleted: that is one backspace, then it comes back.
            editable.insert(0, SENTINEL)
            sent = SENTINEL + sent
        }
        val text = editable.toString()
        val composingStart = BaseInputConnection.getComposingSpanStart(editable)
        val composingEnd = BaseInputConnection.getComposingSpanEnd(editable)
        val hasComposing = composingStart in 0 until composingEnd
        if (hasComposing) {
            val composingText = text.substring(composingStart, composingEnd)
            val codePoints = composingText.codePointCount(0, composingText.length)
            if (!composing) {
                terminalView.clearSelection()
                preeditMode = imeUsesPreedit() || containsCjk(composingText) || (!composingFromRegion && codePoints >= 2)
            } else if (!preeditMode) {
                preeditMode = containsCjk(composingText) || codePoints - composingCodePoints >= 2
            }
            composing = true
            composingCodePoints = codePoints
        } else {
            composing = false
            preeditMode = false
            composingCodePoints = 0
        }
        composingFromRegion = false
        val target = if (composing && preeditMode) text.removeRange(composingStart, composingEnd) else text
        if (target != sent) {
            var common = 0
            val limit = minOf(target.length, sent.length)
            while (common < limit && target[common] == sent[common]) common++
            if (common > 0 && Character.isHighSurrogate(target[common - 1])) common--
            sendBackspaces(sent.codePointCount(common, sent.length))
            val inserted = target.substring(common)
            sent = target
            if (inserted.isNotEmpty()) sendTyped(inserted)
        }
        if (composing && preeditMode) {
            val cursor = Selection.getSelectionEnd(editable).coerceIn(composingStart, composingEnd)
            terminalView.setPreedit(
                text.substring(composingStart, composingEnd),
                text.codePointCount(composingStart, cursor),
            )
            preeditShown = true
        } else if (preeditShown) {
            terminalView.setPreedit(null, 0)
            preeditShown = false
        }
        if (editable.length > MAX_EDITABLE_LENGTH && !composing) resetAfterBatch = true
    }

    private fun endComposition() {
        BaseInputConnection.removeComposingSpans(editable)
        composing = false
        preeditMode = false
        composingCodePoints = 0
        if (preeditShown) {
            terminalView.setPreedit(null, 0)
            preeditShown = false
        }
    }

    private fun resetEditable() {
        editable.clear()
        editable.append(SENTINEL)
        Selection.setSelection(editable, SENTINEL.length)
        sent = SENTINEL
    }

    // Keys the IME does not see end the line it was editing. Within an IME
    // batch, the edits made before the key reach the terminal before it.
    private fun endLine() {
        if (batchDepth == 0) {
            if (composing) breakComposition() else resetEditableIfDirty()
            return
        }
        if (BaseInputConnection.getComposingSpanStart(editable) >= 0) {
            BaseInputConnection.removeComposingSpans(editable)
            restartAfterBatch = true
        }
        reconcile()
        resetAfterBatch = true
    }

    private fun resetEditableIfDirty() {
        if (editable.length == SENTINEL.length && sent == SENTINEL) return
        resetEditable()
        reportState()
    }

    private fun reportState() {
        val selectionStart = Selection.getSelectionStart(editable)
        val selectionEnd = Selection.getSelectionEnd(editable)
        imm.updateSelection(
            this,
            selectionStart,
            selectionEnd,
            BaseInputConnection.getComposingSpanStart(editable),
            BaseInputConnection.getComposingSpanEnd(editable),
        )
        if (extractedTextToken >= 0) {
            imm.updateExtractedText(this, extractedTextToken, extractedText())
        }
        if (cursorUpdatesMonitor) sendCursorAnchorInfo()
    }

    private fun extractedText(): ExtractedText = ExtractedText().apply {
        text = editable.toString()
        startOffset = 0
        partialStartOffset = -1
        partialEndOffset = -1
        selectionStart = Selection.getSelectionStart(editable)
        selectionEnd = Selection.getSelectionEnd(editable)
    }

    private fun sendCursorAnchorInfo() {
        val handle = terminalView.inputHandle() ?: return
        val layout = terminalView.gridLayout ?: return
        val cursor = SessionNative.cursorViewport(handle)
        val column = SessionNative.cursorColumn(cursor)
        val row = SessionNative.cursorRow(cursor)
        val cell = terminalView.cellRect(column, row)
        val location = IntArray(2)
        terminalView.getLocationOnScreen(location)
        val matrix = Matrix().apply { setTranslate(location[0].toFloat(), location[1].toFloat()) }
        val builder = CursorAnchorInfo.Builder()
            .setMatrix(matrix)
            .setSelectionRange(Selection.getSelectionStart(editable), Selection.getSelectionEnd(editable))
        val markerFlags = if (SessionNative.cursorVisible(cursor)) CursorAnchorInfo.FLAG_HAS_VISIBLE_REGION else 0
        builder.setInsertionMarkerLocation(cell.left, cell.top, cell.bottom, cell.bottom, markerFlags)
        val composingStart = BaseInputConnection.getComposingSpanStart(editable)
        val composingEnd = BaseInputConnection.getComposingSpanEnd(editable)
        if (composingStart in 0 until composingEnd) {
            builder.setComposingText(composingStart, editable.subSequence(composingStart, composingEnd))
            var cellColumn = column
            var cellRow = row
            if (!preeditMode) {
                // Streamed composing text is on screen before the cursor.
                var index = composingStart
                while (index < composingEnd) {
                    val codePoint = Character.codePointAt(editable, index)
                    cellColumn -= if (isWideCodePoint(codePoint)) 2 else 1
                    index += Character.charCount(codePoint)
                }
                while (cellColumn < 0) {
                    cellColumn += layout.columns
                    cellRow--
                }
            }
            var index = composingStart
            while (index < composingEnd) {
                val codePoint = Character.codePointAt(editable, index)
                val width = if (isWideCodePoint(codePoint)) 2 else 1
                if (cellColumn + width > layout.columns) {
                    cellColumn = 0
                    cellRow++
                }
                val left = terminalView.cellRect(cellColumn, cellRow)
                val right = terminalView.cellRect(cellColumn + width - 1, cellRow)
                val count = Character.charCount(codePoint)
                for (unit in 0 until count) {
                    builder.addCharacterBounds(
                        index + unit,
                        left.left,
                        left.top,
                        right.right,
                        left.bottom,
                        CursorAnchorInfo.FLAG_HAS_VISIBLE_REGION,
                    )
                }
                cellColumn += width
                index += count
            }
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            val bounds = RectF(0f, 0f, terminalView.width.toFloat(), terminalView.height.toFloat())
            builder.setEditorBoundsInfo(
                EditorBoundsInfo.Builder().setEditorBounds(bounds).setHandwritingBounds(bounds).build(),
            )
        }
        imm.updateCursorAnchorInfo(this, builder.build())
    }

    private fun imeUsesPreedit(): Boolean {
        val subtype = imm.currentInputMethodSubtype ?: return false
        val language = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N) {
            subtype.languageTag.ifEmpty { @Suppress("DEPRECATION") subtype.locale }
        } else {
            @Suppress("DEPRECATION")
            subtype.locale
        }
        return PREEDIT_LANGUAGES.any { language.startsWith(it) }
    }

    private fun remember(queue: ArrayDeque<Long>, codePoint: Int) {
        val now = SystemClock.uptimeMillis()
        while (queue.isNotEmpty() && now - (queue.first() ushr 32) > DUPLICATE_WINDOW_MS) queue.removeFirst()
        queue.addLast((now shl 32) or (codePoint.toLong() and 0xFFFFFFFFL))
    }

    private fun takeRecent(queue: ArrayDeque<Long>, codePoint: Int): Boolean {
        val now = SystemClock.uptimeMillis()
        while (queue.isNotEmpty() && now - (queue.first() ushr 32) > DUPLICATE_WINDOW_MS) queue.removeFirst()
        val iterator = queue.iterator()
        while (iterator.hasNext()) {
            if (iterator.next().toInt() == codePoint) {
                iterator.remove()
                return true
            }
        }
        return false
    }

    private inner class TerminalInputConnection : BaseInputConnection(this@ImeHostView, true) {
        var active = true

        override fun getEditable(): Editable = this@ImeHostView.editable

        override fun beginBatchEdit(): Boolean {
            if (!active) return false
            batchDepth++
            return true
        }

        override fun endBatchEdit(): Boolean {
            if (!active || batchDepth == 0) return false
            if (--batchDepth == 0) finishBatch()
            return batchDepth > 0
        }

        override fun commitText(text: CharSequence, newCursorPosition: Int): Boolean {
            if (!active) return false
            val string = text.toString()
            if (!composing && string.codePointCount(0, string.length) == 1) {
                val codePoint = string.codePointAt(0)
                if (takeRecent(recentKeyChars, codePoint)) return true
                if (sendWithStickyModifiers(string)) return true
                remember(recentCommitChars, codePoint)
            }
            edit { super.commitText(text, newCursorPosition) }
            return true
        }

        override fun setComposingText(text: CharSequence, newCursorPosition: Int): Boolean {
            if (!active) return false
            if (!composing && sendWithStickyModifiers(text.toString())) {
                restartAfterBatch = true
                edit {}
                return true
            }
            edit { super.setComposingText(text, newCursorPosition) }
            return true
        }

        override fun setComposingRegion(start: Int, end: Int): Boolean {
            if (!active) return false
            // The sentinel is never part of a composition.
            val from = maxOf(minOf(start, end), SENTINEL.length)
            val to = maxOf(start, end)
            if (from >= to) return false
            composingFromRegion = true
            edit { super.setComposingRegion(from, to) }
            return true
        }

        override fun finishComposingText(): Boolean {
            if (!active) return false
            edit { super.finishComposingText() }
            return true
        }

        override fun deleteSurroundingText(beforeLength: Int, afterLength: Int): Boolean {
            if (!active) return false
            edit {
                super.deleteSurroundingText(beforeLength.coerceIn(0, MAX_DELETE), afterLength.coerceIn(0, MAX_DELETE))
            }
            return true
        }

        override fun deleteSurroundingTextInCodePoints(beforeLength: Int, afterLength: Int): Boolean {
            if (!active) return false
            edit {
                super.deleteSurroundingTextInCodePoints(
                    beforeLength.coerceIn(0, MAX_DELETE),
                    afterLength.coerceIn(0, MAX_DELETE),
                )
            }
            return true
        }

        @RequiresApi(Build.VERSION_CODES.UPSIDE_DOWN_CAKE)
        override fun replaceText(
            start: Int,
            end: Int,
            text: CharSequence,
            newCursorPosition: Int,
            textAttribute: TextAttribute?,
        ): Boolean {
            if (!active) return false
            edit { super.replaceText(start, end, text, newCursorPosition, textAttribute) }
            return true
        }

        override fun setSelection(start: Int, end: Int): Boolean {
            if (!active) return false
            edit { super.setSelection(maxOf(start, SENTINEL.length), maxOf(end, SENTINEL.length)) }
            return true
        }

        override fun getTextBeforeCursor(length: Int, flags: Int): CharSequence? {
            val end = Selection.getSelectionStart(editable).coerceAtLeast(0)
            var start = (end - length.coerceAtLeast(0)).coerceAtLeast(0)
            if (start > 0 && Character.isLowSurrogate(editable[start])) start++
            return editable.subSequence(start, end).toString()
        }

        override fun getTextAfterCursor(length: Int, flags: Int): CharSequence? {
            val start = Selection.getSelectionEnd(editable).coerceAtLeast(0)
            var end = (start + length.coerceAtLeast(0)).coerceAtMost(editable.length)
            if (end < editable.length && end > start && Character.isHighSurrogate(editable[end - 1])) end--
            return editable.subSequence(start, end).toString()
        }

        override fun getSelectedText(flags: Int): CharSequence? {
            val start = Selection.getSelectionStart(editable)
            val end = Selection.getSelectionEnd(editable)
            if (start < 0 || start == end) return null
            return editable.subSequence(minOf(start, end), maxOf(start, end)).toString()
        }

        override fun getCursorCapsMode(reqModes: Int): Int = 0

        override fun getExtractedText(request: ExtractedTextRequest?, flags: Int): ExtractedText {
            if (flags and GET_EXTRACTED_TEXT_MONITOR != 0) extractedTextToken = request?.token ?: 0
            return extractedText()
        }

        override fun requestCursorUpdates(cursorUpdateMode: Int): Boolean {
            if (!active) return false
            cursorUpdatesMonitor = cursorUpdateMode and CURSOR_UPDATE_MONITOR != 0
            if (cursorUpdateMode and CURSOR_UPDATE_IMMEDIATE != 0) sendCursorAnchorInfo()
            return true
        }

        override fun performEditorAction(actionCode: Int): Boolean {
            if (!active) return false
            edit {
                endLine()
                sendTyped("\r")
            }
            return true
        }

        override fun performContextMenuAction(id: Int): Boolean {
            if (!active) return false
            when (id) {
                android.R.id.paste, android.R.id.pasteAsPlainText -> terminalView.pasteFromClipboard()
                android.R.id.copy, android.R.id.cut -> terminalView.copySelection()
                android.R.id.selectAll -> terminalView.selectAll()
                else -> return false
            }
            return true
        }

        override fun sendKeyEvent(event: KeyEvent): Boolean {
            if (!active) return false
            if (handleKey(event, fromIme = true)) return true
            return super.sendKeyEvent(event)
        }

        override fun closeConnection() {
            if (active) {
                while (batchDepth > 0) endBatchEdit()
                super.closeConnection()
            }
            active = false
        }
    }

    private companion object {
        const val SENTINEL = "​"
        const val MAX_DELETE = 256
        const val MAX_EDITABLE_LENGTH = 1024
        const val DUPLICATE_WINDOW_MS = 200L
        val PREEDIT_LANGUAGES = arrayOf("zh", "ja", "ko", "yue")

        fun isSystemKey(event: KeyEvent): Boolean =
            event.isSystem || event.keyCode == KeyEvent.KEYCODE_LANGUAGE_SWITCH ||
                event.keyCode == KeyEvent.KEYCODE_SWITCH_CHARSET

        fun isHardwareEvent(event: KeyEvent): Boolean =
            event.deviceId != KeyCharacterMap.VIRTUAL_KEYBOARD &&
                event.flags and KeyEvent.FLAG_SOFT_KEYBOARD == 0

        fun isModifierKey(keyCode: Int): Boolean = when (keyCode) {
            KeyEvent.KEYCODE_SHIFT_LEFT, KeyEvent.KEYCODE_SHIFT_RIGHT,
            KeyEvent.KEYCODE_CTRL_LEFT, KeyEvent.KEYCODE_CTRL_RIGHT,
            KeyEvent.KEYCODE_ALT_LEFT, KeyEvent.KEYCODE_ALT_RIGHT,
            KeyEvent.KEYCODE_META_LEFT, KeyEvent.KEYCODE_META_RIGHT,
            KeyEvent.KEYCODE_CAPS_LOCK, KeyEvent.KEYCODE_FUNCTION,
            -> true
            else -> false
        }

        fun isFunctionKey(keyCode: Int): Boolean = keyCode in KeyEvent.KEYCODE_F1..KeyEvent.KEYCODE_F12

        fun containsCjk(text: String): Boolean {
            var index = 0
            while (index < text.length) {
                val codePoint = text.codePointAt(index)
                when (Character.UnicodeScript.of(codePoint)) {
                    Character.UnicodeScript.HAN,
                    Character.UnicodeScript.HIRAGANA,
                    Character.UnicodeScript.KATAKANA,
                    Character.UnicodeScript.BOPOMOFO,
                    Character.UnicodeScript.HANGUL,
                    -> return true
                    else -> Unit
                }
                if (codePoint in 0x3000..0x303F || codePoint in 0xFF00..0xFFEF) return true
                index += Character.charCount(codePoint)
            }
            return false
        }

        // Android key code and whether Shift produces the character, for
        // characters that have a key of their own on a US layout.
        fun keyCodeForCodePoint(codePoint: Int): Pair<Int, Boolean> = when (codePoint) {
            in 'a'.code..'z'.code -> KeyEvent.KEYCODE_A + (codePoint - 'a'.code) to false
            in 'A'.code..'Z'.code -> KeyEvent.KEYCODE_A + (codePoint - 'A'.code) to true
            in '0'.code..'9'.code -> KeyEvent.KEYCODE_0 + (codePoint - '0'.code) to false
            ' '.code -> KeyEvent.KEYCODE_SPACE to false
            '\t'.code -> KeyEvent.KEYCODE_TAB to false
            '-'.code -> KeyEvent.KEYCODE_MINUS to false
            '='.code -> KeyEvent.KEYCODE_EQUALS to false
            '['.code -> KeyEvent.KEYCODE_LEFT_BRACKET to false
            ']'.code -> KeyEvent.KEYCODE_RIGHT_BRACKET to false
            '\\'.code -> KeyEvent.KEYCODE_BACKSLASH to false
            ';'.code -> KeyEvent.KEYCODE_SEMICOLON to false
            '\''.code -> KeyEvent.KEYCODE_APOSTROPHE to false
            ','.code -> KeyEvent.KEYCODE_COMMA to false
            '.'.code -> KeyEvent.KEYCODE_PERIOD to false
            '/'.code -> KeyEvent.KEYCODE_SLASH to false
            '`'.code -> KeyEvent.KEYCODE_GRAVE to false
            else -> KeyEvent.KEYCODE_UNKNOWN to false
        }

        private const val HANGUL_2SET = "ㅂqㅈwㄷeㄱrㅅtㅛyㅕuㅑiㅐoㅔpㅁaㄴsㅇdㄹfㅎgㅗhㅓjㅏkㅣlㅋzㅌxㅊcㅍvㅠbㅜnㅡm" +
            "ㅃqㅉwㄸeㄲrㅆtㅒoㅖp"

        fun hangulToQwerty(codePoint: Int): Int {
            var index = 0
            while (index < HANGUL_2SET.length) {
                if (HANGUL_2SET[index].code == codePoint) return HANGUL_2SET[index + 1].code
                index += 2
            }
            return codePoint
        }
    }
}
