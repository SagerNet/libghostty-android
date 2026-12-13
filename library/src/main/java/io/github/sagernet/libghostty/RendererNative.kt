package io.github.sagernet.libghostty

import android.view.Surface

// Natives registered by render_jni.cpp. Handles are NativeRenderer pointers;
// functions are called on the main thread unless noted.
internal object RendererNative {
    init {
        System.loadLibrary("ghostty_android")
    }

    @JvmStatic external fun create(): Long

    @JvmStatic external fun destroy(renderer: Long)

    // 0 detaches; returns once the render thread no longer uses the previous session.
    @JvmStatic external fun setSession(renderer: Long, session: Long)

    // A null surface returns once the render thread no longer uses the previous one.
    @JvmStatic external fun setSurface(renderer: Long, surface: Surface?, widthPx: Int, heightPx: Int)

    // Also ends a pinch preview.
    @JvmStatic external fun setFont(renderer: Long, rasterizer: GlyphRasterizer)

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

    // Whole pixels in [0, cellHeight) the grid is currently drawn shifted up by; any thread.
    @JvmStatic external fun scrollOffset(renderer: Long): Float

    // Scales the drawn grid around its top-left; 1 ends the preview.
    @JvmStatic external fun setPinchScale(renderer: Long, scale: Float)

    @JvmStatic external fun setFrameRatePolicy(renderer: Long, interacting: Boolean, maxFrameRate: Float)

    // Any thread.
    @JvmStatic external fun requestFrame(renderer: Long)

    // ComponentCallbacks2 level; any thread.
    @JvmStatic external fun trimMemory(level: Int)
}
