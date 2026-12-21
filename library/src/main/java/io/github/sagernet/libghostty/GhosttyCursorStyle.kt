package io.github.sagernet.libghostty

public enum class GhosttyCursorStyle(internal val nativeValue: Int) {
    BAR(SessionAbi.CURSOR_STYLE_BAR),
    BLOCK(SessionAbi.CURSOR_STYLE_BLOCK),
    UNDERLINE(SessionAbi.CURSOR_STYLE_UNDERLINE),
    BLOCK_HOLLOW(SessionAbi.CURSOR_STYLE_BLOCK_HOLLOW),
}
