package io.github.sagernet.libghostty.compose

import android.content.Context
import androidx.compose.runtime.Composable
import androidx.compose.runtime.Stable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import io.github.sagernet.libghostty.GhosttyExtraKeysState
import io.github.sagernet.libghostty.GhosttyTerminalView
import io.github.sagernet.libghostty.GhosttyUiHandler

@Stable
public class GhosttyTerminalState : GhosttyUiHandler {

    public val extraKeys: GhosttyExtraKeysState = GhosttyExtraKeysState()

    public var view: GhosttyTerminalView? by mutableStateOf(null)
        internal set

    internal var onOpenUrl: ((String) -> Unit)? = null

    internal var onPasteRequested: ((GhosttyTerminalView) -> Boolean)? = null

    internal sealed interface DialogRequest {
        class UnsafePaste(val paste: () -> Unit) : DialogRequest

        class ClipboardRead(val respond: (approved: Boolean) -> Unit) : DialogRequest
    }

    internal var dialogsAttached = false
    internal var dialogRequest: DialogRequest? by mutableStateOf(null)
        private set

    internal fun dismissDialog() {
        val request = dialogRequest
        dialogRequest = null
        if (request is DialogRequest.ClipboardRead) request.respond(false)
    }

    internal fun confirm(request: DialogRequest) {
        if (dialogRequest !== request) return
        dialogRequest = null
        when (request) {
            is DialogRequest.UnsafePaste -> request.paste()
            is DialogRequest.ClipboardRead -> request.respond(true)
        }
    }

    override fun confirmUnsafePaste(context: Context, paste: () -> Unit) {
        dismissDialog()
        dialogRequest = DialogRequest.UnsafePaste(paste)
    }

    override fun requestClipboardRead(context: Context, respond: (approved: Boolean) -> Unit) {
        if (!dialogsAttached) return respond(false)
        dismissDialog()
        dialogRequest = DialogRequest.ClipboardRead(respond)
    }

    override fun openUrl(context: Context, url: String) {
        val onOpenUrl = onOpenUrl
        if (onOpenUrl != null) onOpenUrl(url) else super.openUrl(context, url)
    }

    override fun onPasteRequested(view: GhosttyTerminalView): Boolean = onPasteRequested?.invoke(view) ?: false
}

@Composable
public fun rememberGhosttyTerminalState(): GhosttyTerminalState = remember { GhosttyTerminalState() }
