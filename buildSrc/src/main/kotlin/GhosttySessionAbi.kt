import org.gradle.api.DefaultTask
import org.gradle.api.file.DirectoryProperty
import org.gradle.api.file.RegularFileProperty
import org.gradle.api.tasks.InputFile
import org.gradle.api.tasks.OutputDirectory
import org.gradle.api.tasks.TaskAction

abstract class GhosttySessionAbi : DefaultTask() {
    @get:InputFile
    abstract val header: RegularFileProperty

    @get:OutputDirectory
    abstract val sources: DirectoryProperty

    @TaskAction
    fun generate() {
        val constant = Regex("""([A-Z][A-Z_]+) = (\d+),""")
        val source = buildString {
            appendLine("package io.github.sagernet.libghostty")
            appendLine()
            appendLine("internal object SessionAbi {")
            header.get().asFile.forEachLine { line ->
                val (name, value) = constant.matchEntire(line.trim())?.destructured ?: return@forEachLine
                appendLine("    const val $name = $value")
            }
            appendLine("}")
        }
        val target = sources.file("io/github/sagernet/libghostty/SessionAbi.kt").get().asFile
        target.parentFile.mkdirs()
        target.writeText(source)
    }
}
