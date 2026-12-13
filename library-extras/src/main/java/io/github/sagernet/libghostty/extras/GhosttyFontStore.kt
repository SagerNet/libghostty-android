package io.github.sagernet.libghostty.extras

import android.content.Context
import android.graphics.Typeface
import android.graphics.fonts.Font
import android.graphics.fonts.FontFamily
import android.net.Uri
import android.os.Build
import android.provider.OpenableColumns
import java.io.File

public data class GhosttyImportedFont(
    val name: String,
    val path: String,
)

public object GhosttyFontStore {

    private val FONT_EXTENSIONS = setOf("ttf", "otf", "ttc", "otc")

    private fun fontsDir(context: Context): File = File(context.filesDir, "fonts").also { it.mkdirs() }

    public fun listImportedFonts(context: Context): List<GhosttyImportedFont> = fontsDir(context).listFiles()
        ?.filter { it.extension in FONT_EXTENSIONS }
        ?.mapNotNull { file ->
            loadTypeface(file.absolutePath)
                ?.let { GhosttyImportedFont(name = file.nameWithoutExtension, path = file.absolutePath) }
        }
        ?.sortedBy { it.name }
        ?: emptyList()

    /** Copies the font at [uri] into the store, replacing an imported font of the same name; null if it is not a font. */
    public fun importFont(context: Context, uri: Uri): GhosttyImportedFont? {
        val resolver = context.contentResolver
        val displayName = resolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { cursor ->
            if (cursor.moveToFirst()) cursor.getString(0) else null
        } ?: uri.lastPathSegment
        var fileName = displayName
            ?.substringAfterLast('/')
            ?.takeIf { it.isNotEmpty() && it != "." && it != ".." }
            ?: "font.ttf"
        if (File(fileName).extension.lowercase() !in FONT_EXTENSIONS) fileName += ".ttf"
        val dir = fontsDir(context)
        val tempFile = File.createTempFile("import", ".tmp", dir)
        try {
            val input = resolver.openInputStream(uri) ?: return null
            input.use { tempFile.outputStream().use { output -> it.copyTo(output) } }
            if (loadTypeface(tempFile.absolutePath) == null) return null
            val destFile = File(dir, fileName)
            deleteFont(context, destFile.nameWithoutExtension)
            if (!tempFile.renameTo(destFile)) return null
            return GhosttyImportedFont(name = destFile.nameWithoutExtension, path = destFile.absolutePath)
        } finally {
            tempFile.delete()
        }
    }

    public fun deleteFont(context: Context, name: String) {
        val dir = fontsDir(context)
        dir.listFiles()
            ?.filter { it.nameWithoutExtension == name }
            ?.forEach { it.delete() }
    }

    public fun loadTypeface(path: String): Typeface? = try {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            Typeface.CustomFallbackBuilder(FontFamily.Builder(Font.Builder(File(path)).build()).build())
                .setSystemFallback("monospace")
                .build()
        } else {
            Typeface.createFromFile(path).takeIf { it != Typeface.DEFAULT }
        }
    } catch (_: Exception) {
        null
    }

    /** Null when neither the imported font at [customFontPath] nor the system font family [fontFamily] exists. */
    public fun resolveTypeface(fontFamily: String, customFontPath: String): Typeface? {
        if (customFontPath.isNotBlank()) {
            val typeface = loadTypeface(customFontPath)
            if (typeface != null) return typeface
        }
        if (fontFamily.isNotBlank()) {
            return Typeface.create(fontFamily, Typeface.NORMAL).takeIf { it != Typeface.DEFAULT }
        }
        return null
    }
}
