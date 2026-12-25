package org.purplish.app.ui

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Rect
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView

/**
 * The guest's screen: the core draws into this view's surface, and fingers on it go to the guest in its own pixels.
 * Only the fingers that changed are sent.
 */
class PhoneSurface(context: Context, private val core: Core) : SurfaceView(context), SurfaceHolder.Callback {
    var guestWidth = 640
    var guestHeight = 1136

    private class Finger(val id: Long, var x: Int, var y: Int)
    private val fingers = HashMap<Int, Finger>()   // by Android's pointer id
    private var next = 1L

    // API 30 names a SurfaceView android.view.View; test scripts look for the SurfaceView.
    override fun getAccessibilityClassName(): CharSequence = SurfaceView::class.java.name

    init {
        holder.addCallback(this)
        // For TalkBack; a label set from Compose does not reach a view's own node.
        contentDescription = "iOS screen"
        importantForAccessibility = IMPORTANT_FOR_ACCESSIBILITY_YES
    }

    override fun surfaceCreated(holder: SurfaceHolder) {}

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) =
        core.setSurface(holder.surface)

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
        val changed = ArrayList<Triple<Long, Int, Finger>>()
        val index = e.actionIndex
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                if (e.actionMasked == MotionEvent.ACTION_DOWN) {
                    parent?.requestDisallowInterceptTouchEvent(true)
                    release()   // a finger whose end never came
                }
                val f = Finger(next++, toGuest(e.getX(index), width, guestWidth),
                    toGuest(e.getY(index), height, guestHeight))
                fingers[e.getPointerId(index)] = f
                changed.add(Triple(f.id, Core.BEGAN, f))
            }
            MotionEvent.ACTION_MOVE -> for (i in 0 until e.pointerCount) {
                val f = fingers[e.getPointerId(i)] ?: continue
                val x = toGuest(e.getX(i), width, guestWidth)
                val y = toGuest(e.getY(i), height, guestHeight)
                if (x == f.x && y == f.y) continue
                f.x = x
                f.y = y
                changed.add(Triple(f.id, Core.MOVED, f))
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> fingers.remove(e.getPointerId(index))?.let {
                it.x = toGuest(e.getX(index), width, guestWidth)
                it.y = toGuest(e.getY(index), height, guestHeight)
                changed.add(Triple(it.id, Core.ENDED, it))
            }
            MotionEvent.ACTION_CANCEL -> release()
        }
        send(changed)
        return true
    }

    /** Lifts every finger: the touch was taken away, or something now covers the screen. */
    fun release() {
        send(fingers.values.map { Triple(it.id, Core.ENDED, it) })
        fingers.clear()
    }

    private fun send(changed: List<Triple<Long, Int, Finger>>) {
        if (changed.isEmpty()) return
        core.touches(LongArray(changed.size) { changed[it].first }, IntArray(changed.size) { changed[it].second },
            IntArray(changed.size * 2) { if (it % 2 == 0) changed[it / 2].third.x else changed[it / 2].third.y })
    }
}
