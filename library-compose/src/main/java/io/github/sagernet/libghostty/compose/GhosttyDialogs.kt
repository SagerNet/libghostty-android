package io.github.sagernet.libghostty.compose

import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.ui.res.stringResource
import io.github.sagernet.libghostty.R

@Composable
public fun GhosttyDialogs(state: GhosttyTerminalState) {
    when (val request = state.dialogRequest) {
        null -> {}

        is GhosttyTerminalState.DialogRequest.UnsafePaste -> AlertDialog(
            onDismissRequest = { state.dialogRequest = null },
            title = { Text(stringResource(R.string.ghostty_paste_unsafe_title)) },
            text = { Text(stringResource(R.string.ghostty_paste_unsafe_message)) },
            confirmButton = {
                TextButton(onClick = {
                    state.dialogRequest = null
                    request.paste()
                }) {
                    Text(stringResource(android.R.string.paste))
                }
            },
            dismissButton = {
                TextButton(onClick = { state.dialogRequest = null }) {
                    Text(stringResource(android.R.string.cancel))
                }
            },
        )

        is GhosttyTerminalState.DialogRequest.ClipboardRead -> AlertDialog(
            onDismissRequest = {
                state.dialogRequest = null
                request.respond(false)
            },
            title = { Text(stringResource(R.string.ghostty_clipboard_read_title)) },
            text = { Text(stringResource(R.string.ghostty_clipboard_read_message)) },
            confirmButton = {
                TextButton(onClick = {
                    state.dialogRequest = null
                    request.respond(true)
                }) {
                    Text(stringResource(R.string.ghostty_clipboard_read_allow))
                }
            },
            dismissButton = {
                TextButton(onClick = {
                    state.dialogRequest = null
                    request.respond(false)
                }) {
                    Text(stringResource(android.R.string.cancel))
                }
            },
        )
    }
}
