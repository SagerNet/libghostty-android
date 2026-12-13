package io.github.sagernet.libghostty

import android.content.Context
import android.view.SurfaceHolder
import android.view.SurfaceView

// Owns the NativeRenderer of its GhosttyTerminalView while attached and binds
// the surface lifecycle to it; every other renderer state is pushed by the
// terminal view.
internal class InternalSurfaceView(
    context: Context,
    private val terminalView: GhosttyTerminalView,
) : SurfaceView(context), SurfaceHolder.Callback2 {

    // 0 while detached.
    var renderer: Long = 0L
        private set

    init {
        holder.addCallback(this)
    }

    override fun onAttachedToWindow() {
        renderer = RendererNative.create()
        terminalView.onRendererCreated()
        super.onAttachedToWindow()
    }

    override fun onDetachedFromWindow() {
        super.onDetachedFromWindow()
        val renderer = renderer
        if (renderer == 0L) return
        terminalView.onRendererDestroying()
        RendererNative.destroy(renderer)
        this.renderer = 0L
    }

    override fun surfaceCreated(holder: SurfaceHolder) {}

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        if (renderer != 0L) RendererNative.setSurface(renderer, holder.surface, width, height)
    }

    override fun surfaceRedrawNeeded(holder: SurfaceHolder) {
        if (renderer != 0L) RendererNative.requestFrame(renderer)
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        if (renderer != 0L) RendererNative.setSurface(renderer, null, 0, 0)
    }
}
