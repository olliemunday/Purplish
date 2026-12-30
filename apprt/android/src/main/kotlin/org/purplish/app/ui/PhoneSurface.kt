package org.purplish.app.ui

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Rect
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView

/**
 * The guest's screen: the core draws into this view's surface, and fingers on it go to the guest in its own pixels.
 * Only the fingers that changed are sent.
 */
class PhoneSurface(context: Context, private val core: Core) : SurfaceView(context), SurfaceHolder.Callback {
    var guestWidth = 640
    var guestHeight = 1136

    /** What the guest draws a second: a 90 or 120 Hz display may run at that. Android takes this from the process that
     *  owns the view, not from the core's. */
    var guestHz = 60
        set(v) {
            if (field == v) return
            field = v
            setRate()
        }

    private val fingers = Fingers(core)

    // API 30 names a SurfaceView android.view.View; test scripts look for the SurfaceView.
    override fun getAccessibilityClassName(): CharSequence = SurfaceView::class.java.name

    init {
        holder.addCallback(this)
        // For TalkBack; a label set from Compose does not reach a view's own node.
        contentDescription = "iOS screen"
        importantForAccessibility = IMPORTANT_FOR_ACCESSIBILITY_YES
    }

    override fun surfaceCreated(holder: SurfaceHolder) {}

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        setRate()
        core.setSurface(holder.surface)
    }

    private fun setRate() {
        val s = holder.surface
        if (s.isValid) s.setFrameRate(guestHz.toFloat(), Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE)
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) = core.dropSurface(holder.surface)

    override fun onLayout(changed: Boolean, left: Int, top: Int, right: Int, bottom: Int) {
        super.onLayout(changed, left, top, right, bottom)
        // A swipe in from the edge is the guest's (as far as Android lets it be).
        if (changed) systemGestureExclusionRects = listOf(Rect(0, 0, right - left, bottom - top))
    }

    private fun toGuest(v: Float, view: Int, guest: Int) = (v * guest / view.coerceAtLeast(1)).toInt()
        .coerceIn(0, guest - 1)

    @SuppressLint("ClickableViewAccessibility")
    override fun onTouchEvent(e: MotionEvent): Boolean {
        val index = e.actionIndex
        val x = toGuest(e.getX(index), width, guestWidth)
        val y = toGuest(e.getY(index), height, guestHeight)
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                if (e.actionMasked == MotionEvent.ACTION_DOWN) {
                    parent?.requestDisallowInterceptTouchEvent(true)
                    release()   // a finger whose end never came
                }
                fingers.began(e.getPointerId(index), x, y)
            }
            MotionEvent.ACTION_MOVE -> for (i in 0 until e.pointerCount) fingers.moved(e.getPointerId(i),
                toGuest(e.getX(i), width, guestWidth), toGuest(e.getY(i), height, guestHeight))
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> fingers.ended(e.getPointerId(index), x, y)
            MotionEvent.ACTION_CANCEL -> release()
        }
        fingers.send()
        return true
    }

    fun release() = fingers.release()
}
