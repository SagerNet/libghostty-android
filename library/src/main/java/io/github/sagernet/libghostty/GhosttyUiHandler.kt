package io.github.sagernet.libghostty

import android.content.ActivityNotFoundException
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.util.Log

public interface GhosttyUiHandler {

    public fun confirmUnsafePaste(context: Context, paste: () -> Unit) {
        paste()
    }

    /** [respond] must be called exactly once. */
    public fun requestClipboardRead(context: Context, respond: (approved: Boolean) -> Unit) {
        respond(false)
    }

    public fun openUrl(context: Context, url: String) {
        try {
            context.startActivity(Intent(Intent.ACTION_VIEW, Uri.parse(url)).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
        } catch (e: ActivityNotFoundException) {
            Log.w("GhosttyUiHandler", "no activity for $url", e)
        }
    }

    /**
     * Called for every paste the user starts. Return true after handling the clipboard yourself,
     * for example by pasting through [GhosttyTerminalView.paste]; false pastes the clipboard text.
     */
    public fun onPasteRequested(view: GhosttyTerminalView): Boolean = false
}
