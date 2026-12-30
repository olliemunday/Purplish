package org.purplish.app.ui

import android.net.Uri
import android.view.Surface
import kotlinx.coroutines.flow.StateFlow

/** What the UI asks of ICore (the running iOS in the :core process). */
interface Core {
    /** null while there is no connection: before the first one, and between a process that died and the next. */
    val status: StateFlow<Status?>
    fun connect()
    fun close()
    /** fw: the tool's id of the iOS. how: options of this run, by CoreService's names. false: refused (one runs already,
     *  or Android would not start the service). */
    suspend fun start(fw: String, how: Map<String, String> = emptyMap()): Boolean
    /** Counts the core processes that have died. The next one needs a new Surface, so a new view. */
    val deaths: StateFlow<Int>
    /** The surface that is drawn into from now on. */
    fun setSurface(surface: Surface)
    /** That surface is going. Nothing happens if another one has taken its place; else it is no longer drawn into
     *  when this returns. */
    fun dropSurface(surface: Surface)
    /** The changed fingers of one event: two numbers in xy for each id, in guest pixels. 0 down, 1 move, 2 up. */
    fun touches(ids: LongArray, phases: IntArray, xy: IntArray)
    fun button(button: Int, down: Boolean)
    fun setActive(active: Boolean)
    /** Settings that apply at once, by app.h's names. */
    fun setOptions(options: Map<String, String>)
    /** The files of the running iOS: words as in native/kern/guest_files.h, the answer in the file out. */
    suspend fun files(words: List<String>, out: String)
    /** The "Location" switch; off until said. */
    fun setLocationAllowed(allowed: Boolean)
    /** Whether the core's process with this id ended because iOS restarted itself. */
    fun restarted(pid: Int): Boolean = false
    /** null: queued. Else why not. */
    suspend fun installApp(uri: Uri, name: String): String?
    suspend fun shutDown(force: Boolean): Boolean

    companion object {
        const val HOME = 0
        const val POWER = 1
        const val VOLUME_UP = 2
        const val VOLUME_DOWN = 3
        /** down = ring */
        const val RINGER = 4

        const val BEGAN = 0
        const val MOVED = 1
        const val ENDED = 2
    }
}

/** ICore.status(): app.h's status and what CoreService adds to it. */
data class Status(
    /** starting, booting, running or ended */
    val phase: String = "ended",
    val width: Int = 0, val height: Int = 0, val lit: Boolean = false,
    /** bits: 0 accelerometer, 1 gyro, 2 compass, 3 location, 4 microphone, 5 camera */
    val wanted: Int = 0,
    val error: String = "",
    /** the iOS this process runs, as start() was given it */
    val fw: String = "",
    val running: Boolean = false,
    val pid: Int = 0,
    /** how the last run ended, "" when none has */
    val exit: String = "",
    val exitAsked: Boolean = false,
    /** true from a restart asked in iOS until the core of the next boot starts */
    val restarting: Boolean = false,
    val install: Install = Install(),
    /** counts since the start of the run: GL frames iOS has drawn, pictures it has shown */
    val gl: Long = 0, val frames: Long = 0,
    /** bytes; 0 unless the option "monitor" is on */
    val memory: Long = 0, val jitUsed: Long = 0, val jitSize: Long = 0,
) {
    /** The queue of apps being installed, counts of this run (purplish_app_install_status). */
    data class Install(val waiting: Int = 0, val now: String = "", val done: Int = 0, val failed: Int = 0,
                       val last: String = "", val error: String = "")

    companion object {
        const val WANTS_LOCATION = 1 shl 3
        const val WANTS_MICROPHONE = 1 shl 4
        const val WANTS_CAMERA = 1 shl 5

        fun of(json: String): Status {
            val o = json.asJson()
            val i = o.optJSONObject("install")
            val install = if (i == null) Install() else Install(i.optInt("waiting"), i.optString("now"),
                i.optInt("done"), i.optInt("failed"), i.optString("last"), i.optString("error"))
            return Status(o.optString("phase", "ended"), o.optInt("width"), o.optInt("height"), o.optBoolean("lit"),
                o.optInt("wanted"), o.optString("error"), o.optString("fw"), o.optBoolean("running"),
                o.optInt("pid"), o.optString("exit"), o.optBoolean("exitAsked"),
                o.optBoolean("restarting"), install, o.optLong("gl"), o.optLong("frames"),
                o.optLong("memory"), o.optLong("jitUsed"), o.optLong("jitSize"))
        }
    }
}
