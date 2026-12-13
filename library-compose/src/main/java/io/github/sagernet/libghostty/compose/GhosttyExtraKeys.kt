package io.github.sagernet.libghostty.compose

import android.content.res.Configuration
import android.view.KeyEvent
import androidx.annotation.StringRes
import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.gestures.waitForUpOrCancellation
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.indication
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.interaction.PressInteraction
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.defaultMinSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.ripple
import androidx.compose.runtime.Composable
import androidx.compose.runtime.Immutable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.graphics.vector.addPathNodes
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.clearAndSetSemantics
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.onClick
import androidx.compose.ui.semantics.role
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import io.github.sagernet.libghostty.GhosttyExtraKeysState.StickyState
import io.github.sagernet.libghostty.GhosttyTerminalView
import io.github.sagernet.libghostty.R
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch

public sealed interface GhosttyExtraKey {
    public data object Esc : GhosttyExtraKey

    public data object Tab : GhosttyExtraKey

    public data object Ctrl : GhosttyExtraKey

    public data object Alt : GhosttyExtraKey

    public data object Super : GhosttyExtraKey

    public data object ArrowLeft : GhosttyExtraKey

    public data object ArrowUp : GhosttyExtraKey

    public data object ArrowDown : GhosttyExtraKey

    public data object ArrowRight : GhosttyExtraKey

    public data class Symbol(public val text: String) : GhosttyExtraKey

    public data object Paste : GhosttyExtraKey

    public data object Divider : GhosttyExtraKey
}

@Immutable
public class GhosttyExtraKeysColors(
    public val container: Color,
    public val keyContainer: Color,
    public val keyContent: Color,
    public val armedKeyContainer: Color,
    public val armedKeyContent: Color,
    public val lockedKeyContainer: Color,
    public val lockedKeyContent: Color,
)

public object GhosttyExtraKeysDefaults {

    public val keys: List<GhosttyExtraKey> = listOf(
        GhosttyExtraKey.Esc,
        GhosttyExtraKey.Tab,
        GhosttyExtraKey.Ctrl,
        GhosttyExtraKey.Alt,
        GhosttyExtraKey.Divider,
        GhosttyExtraKey.ArrowLeft,
        GhosttyExtraKey.ArrowUp,
        GhosttyExtraKey.ArrowDown,
        GhosttyExtraKey.ArrowRight,
        GhosttyExtraKey.Divider,
        GhosttyExtraKey.Symbol("|"),
        GhosttyExtraKey.Symbol("/"),
        GhosttyExtraKey.Symbol("~"),
        GhosttyExtraKey.Symbol("-"),
        GhosttyExtraKey.Symbol("_"),
        GhosttyExtraKey.Symbol("`"),
        GhosttyExtraKey.Symbol("'"),
        GhosttyExtraKey.Symbol("\""),
        GhosttyExtraKey.Paste,
    )

    @Composable
    public fun colors(): GhosttyExtraKeysColors = GhosttyExtraKeysColors(
        container = MaterialTheme.colorScheme.surfaceContainerHigh,
        keyContainer = MaterialTheme.colorScheme.surfaceContainerHighest,
        keyContent = MaterialTheme.colorScheme.onSurface,
        armedKeyContainer = MaterialTheme.colorScheme.primaryContainer,
        armedKeyContent = MaterialTheme.colorScheme.onPrimaryContainer,
        lockedKeyContainer = MaterialTheme.colorScheme.primary,
        lockedKeyContent = MaterialTheme.colorScheme.onPrimary,
    )
}

/** Hidden while a hardware keyboard is connected. */
@Composable
public fun GhosttyExtraKeysBar(
    state: GhosttyTerminalState,
    modifier: Modifier = Modifier,
    keys: List<GhosttyExtraKey> = GhosttyExtraKeysDefaults.keys,
    colors: GhosttyExtraKeysColors = GhosttyExtraKeysDefaults.colors(),
) {
    val configuration = LocalConfiguration.current
    if (configuration.keyboard == Configuration.KEYBOARD_QWERTY &&
        configuration.hardKeyboardHidden == Configuration.HARDKEYBOARDHIDDEN_NO
    ) {
        return
    }
    val view = state.view
    val extraKeys = state.extraKeys
    val ctrlState by extraKeys.ctrl.collectAsState()
    val altState by extraKeys.alt.collectAsState()
    val superState by extraKeys.superKey.collectAsState()

    Surface(
        modifier = modifier.fillMaxWidth(),
        color = colors.container,
        tonalElevation = 2.dp,
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState())
                .padding(horizontal = 6.dp, vertical = 4.dp),
            horizontalArrangement = Arrangement.spacedBy(4.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            for (key in keys) when (key) {
                GhosttyExtraKey.Esc -> TextKey(view, colors, "ESC") {
                    view?.sendKey(KeyEvent.KEYCODE_ESCAPE)
                }

                GhosttyExtraKey.Tab -> TextKey(view, colors, "TAB") {
                    view?.sendKey(KeyEvent.KEYCODE_TAB)
                }

                GhosttyExtraKey.Ctrl -> TextKey(view, colors, "CTRL", ctrlState, extraKeys::toggleCtrl)

                GhosttyExtraKey.Alt -> TextKey(view, colors, "ALT", altState, extraKeys::toggleAlt)

                GhosttyExtraKey.Super -> TextKey(view, colors, "SUPER", superState, extraKeys::toggleSuper)

                GhosttyExtraKey.ArrowLeft -> ArrowKey(view, colors, "◀", R.string.ghostty_key_left) {
                    view?.sendKey(KeyEvent.KEYCODE_DPAD_LEFT)
                }

                GhosttyExtraKey.ArrowUp -> ArrowKey(view, colors, "▲", R.string.ghostty_key_up) {
                    view?.sendKey(KeyEvent.KEYCODE_DPAD_UP)
                }

                GhosttyExtraKey.ArrowDown -> ArrowKey(view, colors, "▼", R.string.ghostty_key_down) {
                    view?.sendKey(KeyEvent.KEYCODE_DPAD_DOWN)
                }

                GhosttyExtraKey.ArrowRight -> ArrowKey(view, colors, "▶", R.string.ghostty_key_right) {
                    view?.sendKey(KeyEvent.KEYCODE_DPAD_RIGHT)
                }

                is GhosttyExtraKey.Symbol -> TextKey(view, colors, key.text) {
                    view?.sendText(key.text)
                }

                GhosttyExtraKey.Paste -> KeyButton(
                    view,
                    Modifier.size(KEY_HEIGHT),
                    colors.keyContainer,
                    stringResource(android.R.string.paste),
                    onPress = {
                        extraKeys.consumeModifiers()
                        view?.pasteFromClipboard()
                    },
                ) {
                    Icon(
                        imageVector = pasteIcon,
                        contentDescription = null,
                        modifier = Modifier.size(18.dp),
                        tint = colors.keyContent,
                    )
                }

                GhosttyExtraKey.Divider -> KeyDivider(colors)
            }
        }
    }
}

private val KEY_HEIGHT = 36.dp
private val keyShape = RoundedCornerShape(8.dp)

@Composable
private fun TextKey(
    view: GhosttyTerminalView?,
    colors: GhosttyExtraKeysColors,
    label: String,
    sticky: StickyState = StickyState.INACTIVE,
    onPress: () -> Unit,
) {
    val containerColor = when (sticky) {
        StickyState.INACTIVE -> colors.keyContainer
        StickyState.ARMED -> colors.armedKeyContainer
        StickyState.LOCKED -> colors.lockedKeyContainer
    }
    val contentColor = when (sticky) {
        StickyState.INACTIVE -> colors.keyContent
        StickyState.ARMED -> colors.armedKeyContent
        StickyState.LOCKED -> colors.lockedKeyContent
    }
    KeyButton(
        view,
        Modifier.defaultMinSize(minWidth = 42.dp).height(KEY_HEIGHT),
        containerColor,
        label,
        onPress = onPress,
    ) {
        Text(
            text = label,
            modifier = Modifier.padding(horizontal = 4.dp),
            fontSize = if (label.length > 1) 10.sp else 14.sp,
            fontWeight = FontWeight.SemiBold,
            fontFamily = FontFamily.Monospace,
            color = contentColor,
            maxLines = 1,
        )
    }
}

@Composable
private fun ArrowKey(
    view: GhosttyTerminalView?,
    colors: GhosttyExtraKeysColors,
    glyph: String,
    @StringRes description: Int,
    onPress: () -> Unit,
) {
    KeyButton(
        view,
        Modifier.size(KEY_HEIGHT),
        colors.keyContainer,
        stringResource(description),
        repeatable = true,
        onPress = onPress,
    ) {
        Text(
            text = glyph,
            fontSize = 12.sp,
            color = colors.keyContent,
            maxLines = 1,
        )
    }
}

@Composable
private fun KeyButton(
    view: GhosttyTerminalView?,
    modifier: Modifier,
    containerColor: Color,
    description: String,
    repeatable: Boolean = false,
    onPress: () -> Unit,
    content: @Composable () -> Unit,
) {
    val currentView by rememberUpdatedState(view)
    val currentOnPress by rememberUpdatedState(onPress)
    val interactionSource = remember { MutableInteractionSource() }
    Surface(
        modifier = modifier
            .clip(keyShape)
            .indication(interactionSource, ripple())
            .pointerInput(repeatable) {
                coroutineScope {
                    awaitEachGesture {
                        val down = awaitFirstDown()
                        val press = PressInteraction.Press(down.position)
                        launch { interactionSource.emit(press) }
                        var repeated = false
                        val repeatJob = if (repeatable) {
                            launch {
                                delay(REPEAT_START_DELAY_MS)
                                repeated = true
                                while (true) {
                                    currentOnPress()
                                    delay(REPEAT_INTERVAL_MS)
                                }
                            }
                        } else {
                            null
                        }
                        val up = waitForUpOrCancellation()
                        repeatJob?.cancel()
                        launch {
                            interactionSource.emit(
                                if (up != null) PressInteraction.Release(press) else PressInteraction.Cancel(press),
                            )
                        }
                        if (up != null) {
                            up.consume()
                            if (!repeated) currentOnPress()
                            currentView?.requestFocus()
                        }
                    }
                }
            }
            .clearAndSetSemantics {
                role = Role.Button
                contentDescription = description
                onClick {
                    currentOnPress()
                    true
                }
            },
        shape = keyShape,
        color = containerColor,
    ) {
        Box(contentAlignment = Alignment.Center) {
            content()
        }
    }
}

@Composable
private fun KeyDivider(colors: GhosttyExtraKeysColors) {
    Box(
        modifier = Modifier
            .padding(horizontal = 2.dp)
            .size(5.dp)
            .clip(CircleShape)
            .background(colors.keyContent.copy(alpha = 0.3f)),
    )
}

private val pasteIcon: ImageVector = ImageVector.Builder(
    name = "Paste",
    defaultWidth = 24.dp,
    defaultHeight = 24.dp,
    viewportWidth = 24f,
    viewportHeight = 24f,
).addPath(
    pathData = addPathNodes(
        "M19,2h-4.18C14.4,0.84 13.3,0 12,0c-1.3,0 -2.4,0.84 -2.82,2L5,2C3.9,2 3,2.9 3,4v16c0,1.1 " +
            "0.9,2 2,2h14c1.1,0 2,-0.9 2,-2L21,4c0,-1.1 -0.9,-2 -2,-2zM12,2c0.55,0 1,0.45 1,1s-0.45,1 " +
            "-1,1 -1,-0.45 -1,-1 0.45,-1 1,-1zM19,20L5,20L5,4h2v3h10L17,4h2v16z",
    ),
    fill = SolidColor(Color.Black),
).build()

private const val REPEAT_START_DELAY_MS = 350L
private const val REPEAT_INTERVAL_MS = 50L
