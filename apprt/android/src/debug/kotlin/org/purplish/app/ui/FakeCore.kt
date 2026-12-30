package org.purplish.app.ui

import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.net.Uri
import android.util.Log
import android.view.Surface
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.launch

/**
 * A stand-in for the :core process: it runs in the UI's own process, draws a picture of a home screen into the surface
 * and marks fingers where they would land in the guest, so that shape and mapping show without a guest. Every call is
 * logged (tag purplish-fake). Scenarios: booting (never lights), crash, restart, cantstart, lost (the connection),
 * install, wants (asks for microphone, camera and location); any other runs.
 */
class FakeCore(private val scenario: String, private val tool: FakeTool) : Core {
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
    private val state = MutableStateFlow<Status?>(null)
    override val status: StateFlow<Status?> = state
    private var surface: Surface? = null
    private var id = ""
    private var pid = 100
    private val fingers = LinkedHashMap<Long, Pair<Int, Int>>()
    private var lastKey = ""
    private var wanted = 0
    private val panel: Pair<Int, Int>
        get() = when (id.substringAfter(':', "n41ap")) {
            "p105ap" -> 768 to 1024
            "n88ap", "m68ap" -> 320 to 480
            "n90ap", "n81ap" -> 640 to 960
            else -> 640 to 1136
        }

    private fun say(text: String) {
        Log.i("purplish-fake", text)
    }

    override fun connect() {
        state.value = Status(pid = pid)
    }

    override fun close() {
        scope.cancel()
    }

    private fun running(phase: String, lit: Boolean, install: Status.Install = Status.Install()) =
        Status(phase, panel.first, panel.second, lit, wanted, "", id.replace(':', '-'),
            true, pid, install = install)

    override suspend fun start(fw: String, how: Map<String, String>): Boolean {
        say("start $fw $how")
        id = fw
        pid++
        tool.setRunning(id, true)
        state.value = running("starting", false)
        scope.launch {
            delay(400)
            state.value = running("booting", false)
            if (scenario == "booting") return@launch
            delay(1100)
            if (scenario == "cantstart") {
                died("cannot start: the core library did not load", false)
                return@launch
            }
            val queue = if (scenario == "install") Status.Install(waiting = 1, now = "Angry Birds") else Status.Install()
            state.value = running("running", true, queue)
            draw()
            when (scenario) {
                "crash" -> { delay(1500); died("exit status 6", false) }
                "restart" -> { delay(1500); died("exit status 3", false, restarting = true); delay(6000); start(id) }
                "lost" -> { delay(1500); state.value = null; delay(6000); state.value = running("running", true); draw() }
                // Late, so that the question about notifications is still open.
                "wants" -> { delay(6000); wanted = 0x38; state.value = running("running", true) }
                "install" -> {
                    delay(6000)
                    state.value = running("running", true, Status.Install(done = 1, failed = 1, last = "Doodle Jump",
                        error = "This app is still encrypted by the App Store, so it cannot run."))
                }
            }
        }
        return true
    }

    /** As the real one: the binder dies, and a new process says how the run ended. */
    private suspend fun died(how: String, asked: Boolean, restarting: Boolean = false) {
        tool.setRunning(id, false)
        state.value = null
        delay(200)
        pid++
        state.value = Status(pid = pid, exit = how, exitAsked = asked, restarting = restarting)
    }

    override val deaths = MutableStateFlow(0)

    override fun setSurface(surface: Surface) {
        say("setSurface given")
        this.surface = surface
        draw()
    }

    override fun dropSurface(surface: Surface) {
        if (this.surface !== surface) return
        say("setSurface null")
        this.surface = null
    }

    override fun touches(ids: LongArray, phases: IntArray, xy: IntArray) {
        for (i in ids.indices) {
            val x = xy[i * 2]
            val y = xy[i * 2 + 1]
            say("touch ${ids[i]} phase ${phases[i]} at $x,$y")
            if (phases[i] == Core.ENDED) fingers.remove(ids[i]) else fingers[ids[i]] = x to y
        }
        draw()
    }

    override fun setLocationAllowed(allowed: Boolean) {}

    override fun button(button: Int, down: Boolean) {
        val name = listOf("Home", "Power", "Volume up", "Volume down", "Ringer", "Home").getOrElse(button) { "?" }
        lastKey = "$name ${if (down) "down" else "up"}"
        say("button $button ${if (down) "down" else "up"}")
        draw()
    }

    override fun setOptions(options: Map<String, String>) = say("setOptions $options")

    override suspend fun files(words: List<String>, out: String) = say("files $words")

    override fun setActive(active: Boolean) {
        say("setActive $active")
        if (active) draw()
    }

    override suspend fun installApp(uri: Uri, name: String): String? {
        say("installApp")
        state.value = running("running", true, Status.Install(now = name.removeSuffix(".ipa")))
        scope.launch {
            delay(3000)
            state.value = running("running", true, Status.Install(done = 1, last = name.removeSuffix(".ipa")))
        }
        return null
    }

    override suspend fun shutDown(force: Boolean): Boolean {
        say("shutDown force $force")
        scope.launch {
            delay(if (force) 100 else 1500)
            died("exit status 0", true)
        }
        return true
    }

    private fun draw() {
        val s = surface ?: return
        if (!s.isValid || state.value?.lit != true) return
        val c = try {
            s.lockCanvas(null)
        } catch (e: RuntimeException) {   // the surface went away
            return
        }
        try {
            picture(c, panel.first, panel.second)
        } finally {
            s.unlockCanvasAndPost(c)
        }
    }

    private fun picture(c: Canvas, width: Int, height: Int) {
        c.save()
        c.scale(c.width.toFloat() / width, c.height.toFloat() / height)
        val p = Paint(Paint.ANTI_ALIAS_FLAG)
        p.color = Color.rgb(24, 52, 76)
        c.drawRect(0f, 0f, width.toFloat(), height.toFloat(), p)
        val cell = width / 4f
        val unit = width / 640f
        p.color = Color.BLACK
        c.drawRect(0f, 0f, width.toFloat(), 40f * unit, p)
        p.color = Color.WHITE
        p.textSize = 26f * unit
        p.textAlign = Paint.Align.CENTER
        c.drawText("9:41", width / 2f, 30f * unit, p)
        val colours = intArrayOf(0xFF5AA469.toInt(), 0xFFD9A441.toInt(), 0xFF4C86C6.toInt(), 0xFFC65D57.toInt(),
            0xFF7A6BB0.toInt(), 0xFF5E9EA0.toInt())
        fun tile(x: Float, y: Float, n: Int) {
            p.color = colours[n % colours.size]
            c.drawRoundRect(RectF(x, y, x + cell * 0.72f, y + cell * 0.72f), 22f * unit, 22f * unit, p)
        }
        for (i in 0 until 12) tile((i % 4) * cell + cell * 0.14f, 70f * unit + (i / 4) * cell * 1.12f, i)
        p.color = Color.argb(70, 255, 255, 255)
        c.drawRect(0f, height - cell * 1.05f, width.toFloat(), height.toFloat(), p)
        for (i in 0 until 4) tile(i * cell + cell * 0.14f, height - cell * 0.89f, i + 2)
        p.color = Color.WHITE
        c.drawText("Stand-in screen $width×$height", width / 2f, height - cell * 1.55f, p)
        if (lastKey.isNotEmpty()) c.drawText(lastKey, width / 2f, height - cell * 1.25f, p)
        for ((_, at) in fingers) {
            p.style = Paint.Style.STROKE
            p.strokeWidth = 4f * unit
            c.drawCircle(at.first.toFloat(), at.second.toFloat(), 40f * unit, p)
            p.style = Paint.Style.FILL
            c.drawText("${at.first},${at.second}", at.first.toFloat(), at.second - 52f * unit, p)
        }
        c.restore()
    }
}
