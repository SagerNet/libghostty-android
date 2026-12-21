package io.github.sagernet.libghostty.compose

import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.ui.res.stringResource
import io.github.sagernet.libghostty.R

@Composable
public fun GhosttyDialogs(state: GhosttyTerminalState) {
    DisposableEffect(state) {
        state.dialogsAttached = true
        onDispose {
            state.dialogsAttached = false
            state.dismissDialog()
        }
    }
    val request = state.dialogRequest ?: return
    val clipboard = request is GhosttyTerminalState.DialogRequest.ClipboardRead
    AlertDialog(
        onDismissRequest = state::dismissDialog,
        title = { Text(stringResource(if (clipboard) R.string.ghostty_clipboard_read_title else R.string.ghostty_paste_unsafe_title)) },
        text = { Text(stringResource(if (clipboard) R.string.ghostty_clipboard_read_message else R.string.ghostty_paste_unsafe_message)) },
        confirmButton = {
            TextButton(onClick = { state.confirm(request) }) {
                Text(stringResource(if (clipboard) R.string.ghostty_clipboard_read_allow else android.R.string.paste))
            }
        },
        dismissButton = {
            TextButton(onClick = state::dismissDialog) {
                Text(stringResource(android.R.string.cancel))
            }
        },
    )
}
