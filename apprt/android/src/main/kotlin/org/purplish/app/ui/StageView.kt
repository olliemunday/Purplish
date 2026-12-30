package org.purplish.app.ui

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Rect
import android.view.HapticFeedbackConstants
import android.view.MotionEvent
import android.view.SurfaceView
import android.view.VelocityTracker
import android.view.ViewConfiguration
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import org.purplish.app.stage.Stage
import kotlin.math.hypot

/**
 * The phone in 3D ([Stage]): a finger on its screen goes to the guest, one on a button of its case presses that, and one
 * beside both turns the phone when it floats freely (two: closer and further).
 */
@SuppressLint("ViewConstructor")
class StageView(context: Context, private val core: Core, private val press: (Int, Boolean) -> Unit) : SurfaceView(context) {
    val stage = Stage(context)
    private val dp: Float get() = resources.displayMetrics.density
    private val fingers = Fingers(core)
    private var guestWidth = 0
    private var guestHeight = 0
    private var surface: android.view.Surface? = null

    init {
        stage.enter()
        importantForAccessibility = IMPORTANT_FOR_ACCESSIBILITY_NO   // Phone3D.kt has a place for each part
    }

    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        stage.attach(this, display)
    }

    override fun onDetachedFromWindow() {
        stage.detach()
        super.onDetachedFromWindow()
    }

    override fun onWindowVisibilityChanged(visibility: Int) {
        super.onWindowVisibilityChanged(visibility)
        stage.run(visibility == VISIBLE)
    }

    /** The guest's screen is this big, and the core (again: a new process needs a new surface) draws it here. */
    fun openScreen(w: Int, h: Int) {
        closeScreen()
        guestWidth = w
        guestHeight = h
        surface = stage.openScreen(w, h).also(core::setSurface)
    }

    fun closeScreen() {
        release()
        surface?.let(core::dropSurface)
        surface = null
        stage.closeScreen()
    }

    /** The next [show] is of the neighbour on that side (-1, 1): the row goes on from where it is. */
    var moved = 0
    /** The first phone is there to see. */
    var ready by mutableStateOf(false)

    fun show(mode: Stage.Mode, place: Stage.Place, left: Stage.Place? = null, right: Stage.Place? = null) {
        stage.show(mode, place, left, right, moved)
        moved = 0
        // A swipe from the edge of iOS's own screen is iOS's.
        val r = if (mode == Stage.Mode.PICKER || mode == Stage.Mode.RESTORE) null else stage.screenBounds()
        systemGestureExclusionRects = if (r == null) emptyList() else listOf(Rect().also(r::round))
    }

    /** The picker: the row goes that way (-1 left, 1 right). heading: it would, were it let go now. */
    var onPick: (Int) -> Unit = {}
    var onHeading: (Int) -> Unit = {}
    private var speed: VelocityTracker? = null

    // ---- fingers

    private sealed interface Grab {
        data object Nothing : Grab
        data object Screen : Grab
        data object Turn : Grab
        data object Swipe : Grab
        data object Buttons : Grab
    }
    /** The buttons that are down, by the finger on them: Home and Sleep/Wake together are iOS's screenshot. */
    private val held = HashMap<Int, Int>()
    private fun hold(finger: Int, button: Int) {
        if (button in held.values) return
        held[finger] = button
        performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
        stage.press(button, true)
        press(button, true)
    }
    private fun let(finger: Int) {
        val button = held.remove(finger) ?: return
        stage.press(button, false)
        press(button, false)
    }
    private var grab: Grab = Grab.Nothing
    private var lastX = 0f
    private var lastY = 0f
    private var apart = 0f
    private var tapped = 0L

    private fun put(x: Float, y: Float, send: (Int, Int) -> Unit): Boolean {
        val p = stage.onScreen(x, y) ?: return false
        send((p.x * guestWidth).toInt().coerceIn(0, guestWidth - 1), (p.y * guestHeight).toInt().coerceIn(0, guestHeight - 1))
        return true
    }

    /** On the screen, or just above or below it: iOS opens its two centres only for a finger that starts at the very
     *  edge, which none can hit on the glass. */
    private fun hits(x: Float, y: Float, band: Boolean): Boolean {
        if (guestWidth == 0) return false
        val p = stage.onScreen(x, y) ?: return false
        if (p.x < 0 || p.x > 1) return false
        val more = if (band) (stage.screenBounds()?.height() ?: return false).let { minOf(32 * dp, it * 0.06f) / it } else 0f
        return p.y >= -more && p.y <= 1 + more
    }

    private fun grabAt(finger: Int, x: Float, y: Float, time: Long): Grab {
        if (stage.mode == Stage.Mode.PICKER) return if (stage.hasSides) Grab.Swipe else Grab.Nothing
        if (stage.mode == Stage.Mode.RESTORE) return grabFree(x, y, time)
        if (hits(x, y, band = false)) return Grab.Screen
        stage.keyAt(x, y, 0f, 0f)?.let { hold(finger, it); return Grab.Buttons }
        if (hits(x, y, band = true)) return Grab.Screen
        stage.keyAt(x, y, 18 * dp, 3 * dp)?.let { hold(finger, it); return Grab.Buttons }
        return if (stage.mode == Stage.Mode.FREE) grabFree(x, y, time) else Grab.Nothing
    }

    /** Beside all that does something: the phone turns, or goes back to its place at a double tap. */
    private fun grabFree(x: Float, y: Float, time: Long): Grab {
        if (time - tapped < ViewConfiguration.getDoubleTapTimeout() && hypot(x - lastX, y - lastY) < 40 * dp) {
            tapped = 0
            stage.reset()
            return Grab.Nothing
        }
        return Grab.Turn
    }

    @SuppressLint("ClickableViewAccessibility")
    override fun onTouchEvent(e: MotionEvent): Boolean {
        val i = e.actionIndex
        val x = e.getX(i)
        val y = e.getY(i)
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                parent?.requestDisallowInterceptTouchEvent(true)
                release()
                grab = grabAt(e.getPointerId(i), x, y, e.eventTime)
                when (grab) {
                    Grab.Screen -> put(x, y) { gx, gy -> fingers.began(e.getPointerId(i), gx, gy) }
                    Grab.Swipe -> {
                        stage.swipeBegins()
                        speed = VelocityTracker.obtain().also { it.addMovement(e) }
                    }
                    else -> {}
                }
                lastX = x
                lastY = y
            }
            MotionEvent.ACTION_POINTER_DOWN -> {
                if (grab == Grab.Screen && hits(x, y, band = false))
                    put(x, y) { gx, gy -> fingers.began(e.getPointerId(i), gx, gy) }
                if (grab == Grab.Buttons) stage.keyAt(x, y, 18 * dp, 3 * dp)?.let { hold(e.getPointerId(i), it) }
                apart = apart(e)
            }
            MotionEvent.ACTION_MOVE -> if (grab == Grab.Screen) {
                for (k in 0 until e.pointerCount) put(e.getX(k), e.getY(k)) { gx, gy -> fingers.moved(e.getPointerId(k), gx, gy) }
            } else if (grab == Grab.Swipe) {
                speed?.addMovement(e)
                onHeading(stage.swipe(e.x - lastX))
            } else if (grab == Grab.Turn && e.pointerCount == 1) {
                stage.turn((e.x - lastX) / dp * 0.01f, (e.y - lastY) / dp * 0.01f)
                if (hypot(e.x - lastX, e.y - lastY) > 0) tapped = 0
                lastX = e.x
                lastY = e.y
            } else if (grab == Grab.Turn) {
                val now = apart(e)
                if (apart > 0 && now > 0) stage.zoom(now / apart)
                apart = now
            }
            MotionEvent.ACTION_POINTER_UP -> {
                let(e.getPointerId(i))
                if (grab == Grab.Screen) put(x, y) { gx, gy -> fingers.ended(e.getPointerId(i), gx, gy) }
                // The finger that stays goes on turning from where it is.
                val k = if (i == 0) 1 else 0
                if (grab == Grab.Swipe && i == 0) lastX += e.getX(k) - x else if (grab != Grab.Swipe) {
                    lastX = e.getX(k)
                    lastY = e.getY(k)
                }
            }
            MotionEvent.ACTION_UP -> {
                if (grab == Grab.Screen) {
                    if (!put(x, y) { gx, gy -> fingers.ended(e.getPointerId(i), gx, gy) }) fingers.ended(e.getPointerId(i))
                }
                if (grab == Grab.Turn && e.eventTime - e.downTime < ViewConfiguration.getTapTimeout() * 2) tapped = e.eventTime
                letGo()
            }
            MotionEvent.ACTION_CANCEL -> release()
        }
        fingers.send()
        return true
    }

    private fun apart(e: MotionEvent) = if (e.pointerCount < 2) 0f else hypot(e.getX(0) - e.getX(1), e.getY(0) - e.getY(1))

    private fun letGo(cancelled: Boolean = false) {
        held.keys.toList().forEach(::let)
        if (grab == Grab.Swipe) {
            val v = speed?.run { computeCurrentVelocity(1000); xVelocity.also { recycle() } } ?: 0f
            speed = null
            val k = stage.swipeEnds(if (cancelled) 0f else v)
            onHeading(k)
            if (k != 0) onPick(k)
        }
        grab = Grab.Nothing
    }

    /** Every finger is lifted: something covers the phone, or the touch was taken away. */
    fun release() {
        letGo(cancelled = true)
        fingers.release()
    }

    /** For good. */
    fun destroy() {
        closeScreen()
        stage.destroy()
    }
}
