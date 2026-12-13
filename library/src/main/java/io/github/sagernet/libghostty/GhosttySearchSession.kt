package io.github.sagernet.libghostty

import androidx.annotation.MainThread
import java.io.Closeable
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

/** Matching is ASCII case-insensitive. */
public data class GhosttySearchState(
    public val needle: String,
    public val totalMatches: Int,
    public val selectedIndex: Int?,
    public val isComplete: Boolean,
)

/**
 * Searches the screen and scrollback of a session; matches are highlighted in its view. Results
 * arrive incrementally while [GhosttySearchState.isComplete] is false.
 */
@MainThread
public class GhosttySearchSession internal constructor(
    private val session: GhosttyTerminalSession,
) : Closeable {

    private val _state = MutableStateFlow(GhosttySearchState("", 0, null, true))
    public val state: StateFlow<GhosttySearchState> = _state.asStateFlow()

    private val handle: Long
        get() = if (session.activeSearch === this) session.nativeHandle else 0L

    public fun setNeedle(needle: String) {
        val handle = handle.takeIf { it != 0L } ?: return
        if (needle == _state.value.needle) return
        SessionNative.setSearchNeedle(handle, needle)
        _state.value = stateOf(handle, needle)
    }

    /** Selects the next match and scrolls it into view. */
    public fun selectNext() {
        select(next = true)
    }

    public fun selectPrevious() {
        select(next = false)
    }

    override fun close() {
        if (session.activeSearch !== this) return
        session.nativeHandle.takeIf { it != 0L }?.let { SessionNative.setSearchNeedle(it, null) }
        session.activeSearch = null
        _state.value = GhosttySearchState(_state.value.needle, 0, null, true)
    }

    // GhosttyTerminalSession saw SessionNative.UI_EVENT_SEARCH.
    internal fun refresh() {
        val handle = handle.takeIf { it != 0L } ?: return
        _state.value = stateOf(handle, _state.value.needle)
    }

    private fun select(next: Boolean) {
        val handle = handle.takeIf { it != 0L } ?: return
        if (_state.value.needle.isEmpty()) return
        SessionNative.selectSearchMatch(handle, next)
        _state.value = stateOf(handle, _state.value.needle)
    }

    private fun stateOf(handle: Long, needle: String): GhosttySearchState {
        val packed = SessionNative.searchState(handle)
        return GhosttySearchState(
            needle,
            SessionNative.searchTotal(packed),
            SessionNative.searchSelectedIndex(packed),
            SessionNative.searchComplete(packed),
        )
    }
}
