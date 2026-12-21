package io.github.sagernet.libghostty

import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.PorterDuff
import android.graphics.Rect
import android.graphics.Typeface
import android.graphics.text.TextRunShaper
import android.os.Build
import androidx.annotation.RequiresApi
import java.lang.ref.WeakReference
import java.util.concurrent.atomic.AtomicInteger
import kotlin.math.ceil
import kotlin.math.floor
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt

// Paint-based rasterizer for one typeface and size, shared by every view using
// them. The render thread calls its onNative* methods through
// GlyphRasterizerBridge; the view reads the cell metrics to lay out the grid.
internal class GlyphRasterizer private constructor(
    val typeface: Typeface,
    val textSizePx: Float,
) {
    val fontKey = nextFontKey.incrementAndGet()

    private val typefaces = Array(4) { style -> if (style == 0) typeface else Typeface.create(typeface, style) }

    val cellWidthPx: Int

    val cellHeightPx: Int

    val baselinePx: Int

    val underlinePositionPx: Int

    val underlineThicknessPx: Int

    val strikethroughPositionPx: Int

    val strikethroughThicknessPx: Int

    val capHeightPx: Float

    private val scratchWidth: Int

    init {
        val paint = newPaint(Typeface.NORMAL)
        val ascii = CharArray(0x7F - 0x20) { (0x20 + it).toChar() }
        val advances = FloatArray(ascii.size)
        paint.getTextWidths(ascii, 0, ascii.size, advances)
        cellWidthPx = max(1, ceil(advances.max() - EPSILON).toInt())
        val fontMetrics = paint.fontMetrics
        val lineHeight = fontMetrics.descent - fontMetrics.ascent + fontMetrics.leading
        cellHeightPx = max(1, ceil(lineHeight - EPSILON).toInt())
        baselinePx = (fontMetrics.leading / 2 - fontMetrics.ascent + (cellHeightPx - lineHeight) / 2).roundToInt()

        val underlinePosition: Float
        val underlineThickness: Float
        val strikethroughPosition: Float
        val strikethroughThickness: Float
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            underlinePosition = paint.underlinePosition
            underlineThickness = paint.underlineThickness
            strikethroughPosition = paint.strikeThruPosition
            strikethroughThickness = paint.strikeThruThickness
        } else {
            underlinePosition = textSizePx / 9
            underlineThickness = textSizePx / 18
            strikethroughPosition = -textSizePx * 6 / 21
            strikethroughThickness = textSizePx / 18
        }
        underlineThicknessPx = max(1, underlineThickness.roundToInt())
        underlinePositionPx = (baselinePx + underlinePosition).roundToInt()
            .coerceIn(0, max(0, cellHeightPx - underlineThicknessPx))
        strikethroughThicknessPx = max(1, strikethroughThickness.roundToInt())
        strikethroughPositionPx = (baselinePx + strikethroughPosition).roundToInt()
            .coerceIn(0, max(0, cellHeightPx - strikethroughThicknessPx))

        val bounds = Rect()
        paint.getTextBounds(charArrayOf('H'), 0, 1, bounds)
        capHeightPx = if (bounds.isEmpty) -fontMetrics.ascent * 0.7f else -bounds.top.toFloat()

        val blocks = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) 1 else 2
        scratchWidth = max(MIN_SCRATCH_WIDTH, blocks * (MAX_CELL_SPAN * cellWidthPx + cellHeightPx))
    }

    private fun newPaint(style: Int): Paint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        typeface = typefaces[style]
        textSize = textSizePx
        color = Color.WHITE
    }

    private class Worker(val paints: Array<Paint>) {
        val canvas = Canvas()
        val bounds = Rect()
        var bitmap: Bitmap? = null
        var advances = FloatArray(16)
        var xs = IntArray(0)
        var ys = IntArray(0)
        var widths = IntArray(0)
        var heights = IntArray(0)
        var lefts = IntArray(0)
        var tops = IntArray(0)
        var originXs = FloatArray(0)
        var originYs = FloatArray(0)
        var scales = FloatArray(0)
        var pixels = IntArray(0)

        fun reserve(count: Int) {
            if (widths.size >= count) return
            val capacity = max(count, widths.size * 2)
            xs = IntArray(capacity)
            ys = IntArray(capacity)
            widths = IntArray(capacity)
            heights = IntArray(capacity)
            lefts = IntArray(capacity)
            tops = IntArray(capacity)
            originXs = FloatArray(capacity)
            originYs = FloatArray(capacity)
            scales = FloatArray(capacity)
        }

        fun differs(bitmap: Bitmap, x: Int, y: Int, width: Int, height: Int): Boolean {
            if (pixels.size < 2 * width) pixels = IntArray(2 * width)
            for (row in y until y + height) {
                bitmap.getPixels(pixels, 0, 2 * width, x, row, 2 * width, 1)
                for (i in 0 until width) if (pixels[i] != pixels[i + width]) return true
            }
            return false
        }
    }

    @RequiresApi(Build.VERSION_CODES.S)
    private fun isLigature(text: CharArray, start: Int, length: Int, paint: Paint): Boolean {
        val run = TextRunShaper.shapeTextRun(text, start, length, start, length, 0f, 0f, false, paint)
        if (run.glyphCount() != length) return true
        for (i in 0 until length) {
            val pos = start + i
            val single = TextRunShaper.shapeTextRun(text, pos, 1, pos, 1, 0f, 0f, false, paint)
            if (single.glyphCount() != 1 || single.getGlyphId(0) != run.getGlyphId(i) ||
                single.getFont(0) != run.getFont(i)
            ) {
                return true
            }
        }
        return false
    }

    fun onNativeNewWorker(): Any = Worker(Array(4) { newPaint(it) })

    fun onNativeRasterize(
        worker: Any,
        text: CharArray,
        textEnds: IntArray,
        styles: ByteArray,
        spans: ByteArray,
        count: Int,
        context: Long,
    ) {
        worker as Worker
        worker.reserve(count)
        var from = 0
        while (from < count) {
            val end = drawPage(worker, text, textEnds, styles, spans, from, count)
            if (!RendererNative.commitGlyphBatch(
                    context, checkNotNull(worker.bitmap), from, end,
                    worker.xs, worker.ys, worker.widths, worker.heights, worker.lefts, worker.tops,
                )
            ) {
                return
            }
            from = end
        }
    }

    private fun drawPage(
        worker: Worker,
        text: CharArray,
        textEnds: IntArray,
        styles: ByteArray,
        spans: ByteArray,
        from: Int,
        count: Int,
    ): Int {
        val bounds = worker.bounds
        var cursorX = 0
        var cursorY = 0
        var rowHeight = 0
        var end = from
        while (end < count) {
            val slot = end - from
            val start = if (end == 0) 0 else textEnds[end - 1]
            val length = textEnds[end] - start
            val style = styles[end].toInt()
            val cellSpan = spans[end].toInt()
            val ligature = style and STYLE_LIGATURE != 0
            val paint = worker.paints[style and (Typeface.BOLD or Typeface.ITALIC)]
            if (ligature && Build.VERSION.SDK_INT >= Build.VERSION_CODES.S && !isLigature(text, start, length, paint)) {
                worker.widths[slot] = 0
                end++
                continue
            }
            if (worker.advances.size < length) worker.advances = FloatArray(max(length, worker.advances.size * 2))
            paint.getTextWidths(text, start, length, worker.advances)
            var advance = 0f
            for (i in 0 until length) advance += worker.advances[i]
            paint.getTextBounds(text, start, length, bounds)
            if (bounds.isEmpty) {
                worker.widths[slot] = 0
                end++
                continue
            }

            val spanWidth = (cellSpan * cellWidthPx).toFloat()
            var scale = 1f
            val originX: Float
            var originY: Float
            if (ligature) {
                originX = ((spanWidth - advance) / 2).roundToInt().toFloat()
                originY = baselinePx.toFloat()
            } else {
                if (advance > spanWidth) scale = spanWidth / advance
                if (cellSpan > 1 && bounds.height() * scale > cellHeightPx) {
                    scale = cellHeightPx.toFloat() / bounds.height()
                }
                originX = (spanWidth - advance * scale) / 2
                val pivotY = baselinePx + bounds.exactCenterY()
                originY = pivotY - (pivotY - baselinePx) * scale
                if (cellSpan > 1) {
                    val top = originY + bounds.top * scale
                    val bottom = originY + bounds.bottom * scale
                    if (top < 0) {
                        originY -= top
                    } else if (bottom > cellHeightPx) {
                        originY -= bottom - cellHeightPx
                    }
                }
            }

            var padX = INK_PAD
            var padY = INK_PAD
            if (style and Typeface.BOLD != 0) {
                padX += ceil(textSizePx / 24).toInt()
                padY += ceil(textSizePx / 24).toInt()
            }
            if (style and Typeface.ITALIC != 0) {
                padX += ceil(max(-bounds.top, bounds.bottom) * scale * ITALIC_SKEW).toInt()
            }
            val left = floor(originX + bounds.left * scale).toInt() - padX
            val top = floor(originY + bounds.top * scale).toInt() - padY
            val blocks = if (ligature && Build.VERSION.SDK_INT < Build.VERSION_CODES.S) 2 else 1
            val width = min(ceil(originX + bounds.right * scale).toInt() + padX - left, scratchWidth / blocks)
            val height = min(ceil(originY + bounds.bottom * scale).toInt() + padY - top, MAX_SCRATCH_HEIGHT)
            if (cursorX + width * blocks > scratchWidth) {
                cursorX = 0
                cursorY += rowHeight
                rowHeight = 0
            }
            if (cursorY + height > MAX_SCRATCH_HEIGHT && end > from) break
            worker.xs[slot] = cursorX
            worker.ys[slot] = cursorY
            worker.widths[slot] = width
            worker.heights[slot] = height
            worker.lefts[slot] = left
            worker.tops[slot] = top
            worker.originXs[slot] = originX
            worker.originYs[slot] = originY
            worker.scales[slot] = scale
            cursorX += width * blocks
            rowHeight = max(rowHeight, height)
            end++
        }
        val usedHeight = max(1, cursorY + rowHeight)

        val canvas = worker.canvas
        var bitmap = worker.bitmap
        if (bitmap == null || bitmap.height < usedHeight ||
            (bitmap.height > KEPT_SCRATCH_HEIGHT && usedHeight <= KEPT_SCRATCH_HEIGHT)
        ) {
            bitmap?.recycle()
            val height = (usedHeight + SCRATCH_HEIGHT_STEP - 1) / SCRATCH_HEIGHT_STEP * SCRATCH_HEIGHT_STEP
            bitmap = Bitmap.createBitmap(scratchWidth, height, Bitmap.Config.ARGB_8888)
            worker.bitmap = bitmap
            canvas.setBitmap(bitmap)
        } else {
            canvas.save()
            canvas.clipRect(0, 0, scratchWidth, usedHeight)
            canvas.drawColor(Color.TRANSPARENT, PorterDuff.Mode.CLEAR)
            canvas.restore()
        }

        for (index in from until end) {
            val slot = index - from
            val width = worker.widths[slot]
            if (width == 0) continue
            val start = if (index == 0) 0 else textEnds[index - 1]
            val length = textEnds[index] - start
            val style = styles[index].toInt()
            val paint = worker.paints[style and (Typeface.BOLD or Typeface.ITALIC)]
            val x = worker.xs[slot]
            val y = worker.ys[slot]
            val height = worker.heights[slot]
            val cellX = (x - worker.lefts[slot]).toFloat()
            val cellY = (y - worker.tops[slot]).toFloat()
            val originX = worker.originXs[slot]
            val originY = worker.originYs[slot]
            val scale = worker.scales[slot]

            canvas.save()
            canvas.clipRect(x, y, x + width, y + height)
            if (scale == 1f) {
                canvas.drawText(text, start, length, cellX + originX, cellY + originY, paint)
            } else {
                canvas.translate(cellX + originX, cellY + originY)
                canvas.scale(scale, scale)
                canvas.drawText(text, start, length, 0f, 0f, paint)
            }
            canvas.restore()

            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.S && style and STYLE_LIGATURE != 0) {
                canvas.save()
                canvas.clipRect(x + width, y, x + 2 * width, y + height)
                paint.getTextWidths(text, start, length, worker.advances)
                val penX = cellX + width + originX
                var position = 0f
                for (i in 0 until length) {
                    canvas.drawText(text, start + i, 1, penX + position, cellY + originY, paint)
                    position += worker.advances[i]
                }
                canvas.restore()
                if (!worker.differs(bitmap, x, y, width, height)) worker.widths[slot] = 0
            }
        }
        return end
    }

    companion object {
        private const val STYLE_LIGATURE = 1 shl 2
        private const val MAX_CELL_SPAN = 4
        private const val INK_PAD = 2
        private const val ITALIC_SKEW = 0.25f
        private const val EPSILON = 0.01f
        private const val MIN_SCRATCH_WIDTH = 1024
        private const val MAX_SCRATCH_HEIGHT = 2048
        private const val KEPT_SCRATCH_HEIGHT = 512
        private const val SCRATCH_HEIGHT_STEP = 64

        private val nextFontKey = AtomicInteger()
        private val instances = HashMap<Pair<Typeface, Float>, WeakReference<GlyphRasterizer>>()

        fun obtain(typeface: Typeface, textSizePx: Float): GlyphRasterizer = synchronized(instances) {
            val key = typeface to textSizePx
            instances[key]?.get()?.let { return it }
            instances.values.removeAll { it.get() == null }
            GlyphRasterizer(typeface, textSizePx).also { instances[key] = WeakReference(it) }
        }
    }
}
