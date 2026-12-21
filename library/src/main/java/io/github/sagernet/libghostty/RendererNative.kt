package io.github.sagernet.libghostty

import android.graphics.Bitmap
import android.view.Surface

// Natives registered by render_jni.cpp. Handles are NativeRenderer pointers;
// functions are called on the main thread unless noted.
internal object RendererNative {
    init {
        System.loadLibrary("ghostty_android")
    }

    @JvmStatic external fun create(): Long

    @JvmStatic external fun destroy(renderer: Long)

    @JvmStatic external fun setSession(renderer: Long, session: Long)

    // A null surface returns once the render thread no longer uses the previous one.
    @JvmStatic external fun setSurface(renderer: Long, surface: Surface?)

    fun setFont(renderer: Long, rasterizer: GlyphRasterizer, leftPx: Int, topPx: Int, pinchScale: Float) {
        nativeSetFont(
            renderer, rasterizer, rasterizer.fontKey, rasterizer.cellWidthPx, rasterizer.cellHeightPx,
            rasterizer.baselinePx, rasterizer.underlinePositionPx, rasterizer.underlineThicknessPx,
            rasterizer.strikethroughPositionPx, rasterizer.strikethroughThicknessPx, rasterizer.capHeightPx,
            leftPx, topPx, pinchScale,
        )
    }

    @JvmStatic private external fun nativeSetFont(
        renderer: Long,
        rasterizer: GlyphRasterizer,
        fontKey: Int,
        cellWidth: Int,
        cellHeight: Int,
        baseline: Int,
        underlinePosition: Int,
        underlineThickness: Int,
        strikethroughPosition: Int,
        strikethroughThickness: Int,
        capHeight: Float,
        leftPx: Int,
        topPx: Int,
        pinchScale: Float,
    )

    @JvmStatic external fun commitGlyphBatch(
        context: Long,
        bitmap: Bitmap,
        from: Int,
        end: Int,
        xs: IntArray,
        ys: IntArray,
        widths: IntArray,
        heights: IntArray,
        lefts: IntArray,
        tops: IntArray,
    ): Boolean

    @JvmStatic external fun setPadding(renderer: Long, leftPx: Int, topPx: Int)

    @JvmStatic external fun setVisible(renderer: Long, visible: Boolean)

    @JvmStatic external fun setFocused(renderer: Long, focused: Boolean)

    // Null clears the preedit; cursor counts code points.
    @JvmStatic external fun setPreedit(renderer: Long, text: String?, cursor: Int)

    @JvmStatic external fun setViewportShift(renderer: Long, px: Int)

    // Positive deltas and velocities move content up, towards newer output.
    @JvmStatic external fun scrollBy(renderer: Long, deltaPx: Float)

    @JvmStatic external fun fling(renderer: Long, velocityPxPerSecond: Float)

    @JvmStatic external fun releaseScroll(renderer: Long)

    @JvmStatic external fun stopScroll(renderer: Long)

    @JvmStatic external fun scrollState(renderer: Long): Long

    // Scales the drawn grid around its top-left; 1 ends the preview.
    @JvmStatic external fun setPinchScale(renderer: Long, scale: Float)

    @JvmStatic external fun setFrameRatePolicy(renderer: Long, interacting: Boolean, maxFrameRate: Float)

    // Any thread.
    @JvmStatic external fun requestFrame(renderer: Long)

    // ComponentCallbacks2 level; any thread.
    @JvmStatic external fun trimMemory(level: Int)
}

@JvmInline
internal value class RendererScrollState(private val bits: Long) {
    val offsetPx: Float get() = (bits and 0xFFFFL).toFloat()
    val generation: Int get() = (bits ushr 16).toInt()
    val isAnimating: Boolean get() = bits and (1L shl 48) != 0L
    val isFlinging: Boolean get() = bits and (1L shl 49) != 0L
}
