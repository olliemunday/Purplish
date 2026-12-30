package org.purplish.app.stage

import kotlin.math.cos
import kotlin.math.exp
import kotlin.math.sin
import kotlin.math.sqrt

typealias Curve = (Float) -> Float

object Curves {
    val smooth: Curve = { it * it * (3 - 2 * it) }
    val soft: Curve = { 1 - (1 - it) * (1 - it) }

    /** Overshoots a little and settles; exactly there at the end. */
    fun spring(w: Float, z: Float): Curve = { t ->
        val wd = w * sqrt(1 - z * z)
        if (t >= 1) 1f else 1 - exp(-z * w * t) * (cos(wd * t) + z * w / wd * sin(wd * t))
    }
}

/** A number on its way to another. */
class Tween(start: Float) {
    var value = start
        private set
    private var from = start
    var to = start
        private set
    private var begun = -1L
    private var nanos = 0L
    private var curve: Curve = Curves.smooth
    private var moving = false
    private var done: (() -> Unit)? = null

    fun set(v: Float) {
        moving = false
        done = null
        value = v
        to = v
        begun = 0
        fresh = true
    }
    private var fresh = false   // set by hand: whoever draws has to hear of it once

    fun go(to: Float, seconds: Float, curve: Curve = Curves.smooth, done: (() -> Unit)? = null) {
        from = value
        this.to = to
        this.curve = curve
        this.done = done
        nanos = (seconds * 1e9f).toLong()
        begun = -1
        moving = true
    }

    /** true: it has moved, so there is something to draw. The time starts with the first step, not with go(). */
    fun step(now: Long): Boolean {
        if (!moving) return fresh.also { fresh = false }
        if (begun < 0) begun = now
        val t = if (nanos <= 0) 1f else ((now - begun).toFloat() / nanos).coerceIn(0f, 1f)
        value = from + (to - from) * curve(t)
        if (t >= 1f) {
            value = to
            moving = false
            done.also { done = null }?.invoke()
        }
        return true
    }
    val busy: Boolean get() = moving
}
