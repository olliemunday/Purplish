package org.purplish.app.ui

/**
 * The fingers on the guest's screen, by Android's pointer id. A view says where they are, in guest pixels, and then
 * [send]s what one event changed; fingers that have not moved a pixel are left out.
 */
class Fingers(private val core: Core) {
    private class Finger(val id: Long, var x: Int, var y: Int)
    private val down = HashMap<Int, Finger>()
    private val changed = ArrayList<Pair<Int, Finger>>()
    private var next = 1L

    fun began(pointer: Int, x: Int, y: Int) {
        val f = Finger(next++, x, y)
        down[pointer] = f
        changed += Core.BEGAN to f
    }

    fun moved(pointer: Int, x: Int, y: Int) {
        val f = down[pointer] ?: return
        if (x == f.x && y == f.y) return
        f.x = x
        f.y = y
        changed += Core.MOVED to f
    }

    /** x below 0: where it was last. */
    fun ended(pointer: Int, x: Int = -1, y: Int = -1) {
        val f = down.remove(pointer) ?: return
        if (x >= 0) {
            f.x = x
            f.y = y
        }
        changed += Core.ENDED to f
    }

    fun send() {
        if (changed.isEmpty()) return
        core.touches(LongArray(changed.size) { changed[it].second.id }, IntArray(changed.size) { changed[it].first },
            IntArray(changed.size * 2) { if (it % 2 == 0) changed[it / 2].second.x else changed[it / 2].second.y })
        changed.clear()
    }

    /** Lifts every finger: the touch was taken away, or something now covers the screen. */
    fun release() {
        for (p in down.keys.toList()) ended(p)
        send()
    }
}
