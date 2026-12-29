package org.purplish.app.stage

import android.opengl.Matrix
import com.google.android.filament.Box
import com.google.android.filament.Engine
import com.google.android.filament.MaterialInstance
import com.google.android.filament.gltfio.FilamentAsset

/**
 * One device model in the scene (tools/models/export-glb.sh has its axes: y up, z out of the screen, 1 unit about 23.7 mm)
 * and the parts of it that matter: the screen, its glass, the buttons, the ring switch.
 */
class PhoneModel(engine: Engine, val name: String, val asset: FilamentAsset, val lcd: MaterialInstance,
                 glass: MaterialInstance) {
    /** A part that moves: its node, where that is at rest, how far it goes (both in its parent's space). The node's
     *  instance is asked for each time: Filament gives instances new numbers as models come and go. */
    inner class Part(private val node: Int, private val rest: FloatArray, private val way: FloatArray, val box: Box3) {
        val travel = Tween(0f)
        fun place() {
            val m = rest.copyOf()
            for (i in 0..2) m[12 + i] += way[i] * travel.value
            transforms.setTransform(transforms.getInstance(node), m)
        }
    }

    /** A box around a part at rest, in the model's own space. */
    class Box3(val x0: Float, val x1: Float, val y0: Float, val y1: Float, val z0: Float, val z1: Float)

    private val transforms = engine.transformManager
    private val renderables = engine.renderableManager
    val screen: Box3
    /** By Core's button numbers. */
    val keys = HashMap<Int, Part>()
    val mute: Part?

    init {
        transforms.setTransform(transforms.getInstance(asset.root), FloatArray(16).also { Matrix.setIdentityM(it, 0) })
        val display = node("display") ?: error("$name has no display")
        renderables.setMaterialInstanceAt(renderables.getInstance(display), 0, lcd)
        screen = boxOf(display)
        node("screen_glass")?.let {
            val r = renderables.getInstance(it)
            renderables.setMaterialInstanceAt(r, 0, glass)
            renderables.setPriority(r, 7)   // after all else that is see-through
        }
        part("home_button", 0f, 0f, -0.012f)?.let { keys[0] = it }
        part("lock_button", 0f, -0.015f, 0f)?.let { keys[1] = it }
        // The volume keys go in toward the middle, from whichever side they are on.
        for ((key, node) in listOf(2 to "volume_up", 3 to "volume_down")) {
            val at = node(node)?.let(::boxOf) ?: continue
            part(node, if (at.x0 + at.x1 > 0) -0.015f else 0.015f, 0f, 0f)?.let { keys[key] = it }
        }
        // To silent: toward the back on a phone, down the edge on an iPad.
        val mm = when {
            name == "ipad1" -> 2.9f
            name.startsWith("ipad") -> 2.2f
            name.startsWith("iphone5s") -> 0.82f
            else -> 0.97f
        } / 23.71f
        mute = if (name.startsWith("ipad")) part("mute_switch", 0f, -mm, 0f) else part("mute_switch", 0f, 0f, -mm)
    }

    private fun node(name: String): Int? = asset.getEntitiesByName(name).firstOrNull { renderables.hasComponent(it) }

    private fun part(name: String, x: Float, y: Float, z: Float): Part? {
        val node = node(name) ?: return null
        val at = transforms.getInstance(node)
        // Some parents are turned and scaled: the way is given in the model's space.
        val parent = transforms.getParent(at)
        val inverse = FloatArray(16)
        val way = FloatArray(4)
        Matrix.invertM(inverse, 0, transforms.getWorldTransform(transforms.getInstance(parent), null as FloatArray?), 0)
        Matrix.multiplyMV(way, 0, inverse, 0, floatArrayOf(x, y, z, 0f), 0)
        return Part(node, transforms.getTransform(at, null as FloatArray?), way, boxOf(node))
    }

    private fun boxOf(node: Int): Box3 {
        val b = renderables.getAxisAlignedBoundingBox(renderables.getInstance(node), null as Box?)
        val m = transforms.getWorldTransform(transforms.getInstance(node), null as FloatArray?)
        val lo = FloatArray(3) { Float.MAX_VALUE }
        val hi = FloatArray(3) { -Float.MAX_VALUE }
        val p = FloatArray(4)
        for (i in 0..7) {
            for (k in 0..2) p[k] = b.center[k] + (if (i shr k and 1 == 0) -1 else 1) * b.halfExtent[k]
            p[3] = 1f
            val q = FloatArray(4)
            Matrix.multiplyMV(q, 0, m, 0, p, 0)
            for (k in 0..2) {
                lo[k] = minOf(lo[k], q[k])
                hi[k] = maxOf(hi[k], q[k])
            }
        }
        return Box3(lo[0], hi[0], lo[1], hi[1], lo[2], hi[2])
    }

    /** Moves what is moving. true: there is more to come. */
    fun step(now: Long): Boolean {
        var more = false
        for (p in keys.values + listOfNotNull(mute)) if (p.travel.step(now)) {
            p.place()
            more = true
        }
        return more
    }
}
