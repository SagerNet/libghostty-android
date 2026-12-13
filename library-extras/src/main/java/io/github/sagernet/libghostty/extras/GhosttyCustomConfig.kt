package io.github.sagernet.libghostty.extras

import io.github.sagernet.libghostty.GhosttyColors
import io.github.sagernet.libghostty.GhosttyCursorStyle
import io.github.sagernet.libghostty.GhosttyTheme

/** The settings of ghostty configuration text that this library applies; empty and null values were not set. */
public data class GhosttyCustomConfig(
    val theme: GhosttyTheme,
    val fontFamily: String,
    val cursorStyle: GhosttyCursorStyle?,
    val cursorBlink: Boolean?,
) {
    public companion object {
        public fun parse(text: String): GhosttyCustomConfig {
            var foreground: Int? = null
            var background: Int? = null
            var cursorColor: Int? = null
            var selectionBackground: Int? = null
            var selectionForeground: Int? = null
            val palette = arrayOfNulls<Int>(256)
            var fontFamily = ""
            var cursorStyle: GhosttyCursorStyle? = null
            var cursorBlink: Boolean? = null
            for (rawLine in text.lineSequence()) {
                val line = rawLine.trim()
                if (line.startsWith("#")) continue
                val separator = line.indexOf('=')
                if (separator < 0) continue
                val key = line.substring(0, separator).trim()
                val value = line.substring(separator + 1).trim().removeSurrounding("\"")
                when (key) {
                    "palette" -> {
                        val entry = value.split('=', limit = 2)
                        val index = if (entry.size < 2) null else entry[0].trim().toIntOrNull()
                        if (index != null && index in 0..255) {
                            palette[index] = GhosttyColors.parse(entry[1].trim())
                        }
                    }

                    "foreground" -> foreground = GhosttyColors.parse(value)

                    "background" -> background = GhosttyColors.parse(value)

                    "cursor-color" -> cursorColor = GhosttyColors.parse(value)

                    "selection-background" -> selectionBackground = GhosttyColors.parse(value)

                    "selection-foreground" -> selectionForeground = GhosttyColors.parse(value)

                    "font-family" -> if (value.isEmpty() || fontFamily.isEmpty()) fontFamily = value

                    "cursor-style" -> cursorStyle = when (value) {
                        "block" -> GhosttyCursorStyle.BLOCK
                        "bar" -> GhosttyCursorStyle.BAR
                        "underline" -> GhosttyCursorStyle.UNDERLINE
                        "block_hollow" -> GhosttyCursorStyle.BLOCK_HOLLOW
                        else -> null
                    }

                    "cursor-style-blink" -> cursorBlink = value.toBooleanStrictOrNull()
                }
            }
            return GhosttyCustomConfig(
                theme = GhosttyTheme(
                    foreground,
                    background,
                    cursorColor,
                    selectionBackground,
                    selectionForeground,
                    palette.toList(),
                ),
                fontFamily = fontFamily,
                cursorStyle = cursorStyle,
                cursorBlink = cursorBlink,
            )
        }
    }
}
