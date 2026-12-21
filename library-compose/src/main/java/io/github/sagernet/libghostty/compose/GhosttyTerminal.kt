package io.github.sagernet.libghostty.compose

import android.graphics.Typeface
import android.view.KeyEvent
import android.view.View
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.ui.Modifier
import androidx.compose.ui.viewinterop.AndroidView
import io.github.sagernet.libghostty.GhosttyTerminalSession
import io.github.sagernet.libghostty.GhosttyTerminalView
import io.github.sagernet.libghostty.GhosttyTheme

@Composable
public fun GhosttyTerminal(
    session: GhosttyTerminalSession?,
    state: GhosttyTerminalState = rememberGhosttyTerminalState(),
    modifier: Modifier = Modifier,
    theme: GhosttyTheme? = null,
    darkColorScheme: Boolean = isSystemInDarkTheme(),
    typeface: Typeface = Typeface.MONOSPACE,
    fontSizeSp: Float = GhosttyTerminalView.DEFAULT_FONT_SIZE_SP,
    focusOnAttach: Boolean = true,
    isVisible: Boolean = true,
    readOnly: Boolean = false,
    onFontSizeChanged: (Float) -> Unit = {},
    onFinishedSessionKey: () -> Unit = {},
    onHardwareKeyShortcut: ((KeyEvent) -> Boolean)? = null,
    onOpenUrl: ((String) -> Unit)? = null,
    onPasteRequested: ((GhosttyTerminalView) -> Boolean)? = null,
    configure: (GhosttyTerminalView) -> Unit = {},
) {
    val currentOnFontSizeChanged = rememberUpdatedState(onFontSizeChanged)
    val currentOnFinishedSessionKey = rememberUpdatedState(onFinishedSessionKey)
    val appliedFontSize = remember { FloatHolder() }

    AndroidView(
        factory = { context ->
            GhosttyTerminalView(context).also { view ->
                view.listener = object : GhosttyTerminalView.Listener {
                    override fun onFontSizeChanged(view: GhosttyTerminalView, fontSizeSp: Float) {
                        currentOnFontSizeChanged.value(fontSizeSp)
                    }

                    override fun onFinishedSessionKey(view: GhosttyTerminalView) {
                        currentOnFinishedSessionKey.value()
                    }
                }
            }
        },
        modifier = modifier,
        update = { view ->
            val becameVisible = isVisible && (state.view !== view || view.visibility != View.VISIBLE)
            state.view = view
            state.onOpenUrl = onOpenUrl
            state.onPasteRequested = onPasteRequested
            view.extraKeysState = state.extraKeys
            view.uiHandler = state
            if (view.session !== session) state.dismissDialog()
            view.session = session
            view.typeface = typeface
            view.visibility = if (isVisible) View.VISIBLE else View.INVISIBLE
            view.readOnly = readOnly
            view.onHardwareKeyShortcut = onHardwareKeyShortcut
            if (becameVisible && focusOnAttach) view.showIme()
            if (appliedFontSize.value != fontSizeSp) {
                appliedFontSize.value = fontSizeSp
                view.fontSizeSp = fontSizeSp
            }
            configure(view)
        },
        onRelease = { view ->
            view.session = null
            if (state.view === view) {
                state.dismissDialog()
                state.view = null
            }
        },
    )

    LaunchedEffect(session, theme, darkColorScheme) {
        if (session != null) {
            theme?.let(session::setTheme)
            session.setColorScheme(darkColorScheme)
        }
    }
}

private class FloatHolder {
    var value = Float.NaN
}
