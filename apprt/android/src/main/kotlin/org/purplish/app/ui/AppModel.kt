package org.purplish.app.ui

import android.Manifest
import android.app.ActivityManager
import android.app.Application
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.net.Uri
import android.os.Build
import android.provider.OpenableColumns
import androidx.compose.runtime.derivedStateOf
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.SavedStateHandle
import androidx.lifecycle.viewModelScope
import kotlinx.coroutines.Job as Coroutine
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import org.purplish.app.stage.BootArt
import org.purplish.app.stage.Look
import org.purplish.app.stage.PhoneKind
import org.purplish.app.stage.Phones

/** What the phone screen shows. */
sealed interface PhonePage {
    /** Nothing of iOS to see yet, or no more. logo: it is coming up, and the phone shows the Apple logo; else it is black. */
    data class Waiting(val text: String, val logo: Boolean) : PhonePage
    data object Live : PhonePage
    data class Ended(val title: String, val text: String) : PhonePage
}

/**
 * The app's state. What is on the phone and what runs is the services' to say, and is read again on every connect;
 * only where the person is (the route stack) and what this process saw of the current run is kept here and in saved
 * state.
 */
class AppModel(app: Application, private val saved: SavedStateHandle) : AndroidViewModel(app) {
    private val backends = createBackends(app, saved)
    val core = backends.core
    val tool = backends.tool
    private val prefs = app.getSharedPreferences("ui", Context.MODE_PRIVATE)

    // ---- Files: the process that runs an iOS has its files in hand; those of another are read by the tool
    val files = FilesModel(app, viewModelScope) { id, words, out ->
        if (runningId == id) core.files(words, out) else tool.files(id, words, out)
    }

    // ---- Settings
    /** "smooth", or how sharp: "low", "medium", "high" */
    var sharpness by mutableStateOf(prefs.getString("sharpness", null) ?: "medium")
        private set
    var hideButtons by mutableStateOf(prefs.getBoolean("hideButtons", false))
        private set
    var centreScreen by mutableStateOf(prefs.getBoolean("centreScreen", false))
        private set
    var showFps by mutableStateOf(prefs.getBoolean("showFps", false))
        private set
    var showMonitor by mutableStateOf(prefs.getBoolean("showMonitor", false))
        private set

    /** How the running phone is shown: in 3D as "fit" (Best Fit), "real" (Real Size) or "free", or "adaptive": its screen
     *  alone, as big as there is room for. Each start of iOS begins with [startIn]. */
    var display by mutableStateOf(prefs.getString("display", null) ?: "fit")
        private set
    var lcd by mutableStateOf(prefs.getBoolean("lcd", true))
        private set
    /**
     * The 3D view does not work on this device: it could not be made, or the app died twice before it showed anything (a
     * fault in a graphics driver takes the whole process along). Then the first screen is the list, and iOS is flat.
     */
    var stageFailed by mutableStateOf(prefs.getInt("stageTries", 0) >= 2)
    fun stageBegins() { prefs.edit().putInt("stageTries", prefs.getInt("stageTries", 0) + 1).commit() }   // now: see above
    /** It has shown something, or was left in good order. */
    fun stageWorks() { if (prefs.getInt("stageTries", 0) != 0) prefs.edit().putInt("stageTries", 0).apply() }
    fun tryStageAgain() {
        stageWorks()
        stageFailed = false
        sendOptions()
    }

    fun display(to: String) {
        display = to
        prefs.edit().putString("display", to).apply()
        sendOptions()
    }
    /** Settings > Interface > Start In: not "free". */
    var startIn by mutableStateOf(prefs.getString("startIn", null) ?: "fit")
        private set
    fun startIn(to: String) { startIn = to; prefs.edit().putString("startIn", to).apply() }

    /** MB for translated code, 0: as much as suits this device. And the performance log. Both from the next start of iOS. */
    var jitCache by mutableStateOf(prefs.getInt("jitCache", 0))
        private set
    fun jitCache(mb: Int) { jitCache = mb; prefs.edit().putInt("jitCache", mb).apply() }
    var perfLog by mutableStateOf(prefs.getBoolean("perfLog", false))
        private set
    /** iOS 6 to 8 draw at up to 120 a second, from their next start. */
    var hz120 by mutableStateOf(prefs.getBoolean("hz120", false))
        private set
    fun hz120(on: Boolean) { hz120 = on; keep("hz120", on); sendOptions() }

    /** With 120 Hz: a made picture between each two of a game that is held to 60. */
    var framegen by mutableStateOf(prefs.getBoolean("framegen", false))
        private set
    fun framegen(on: Boolean) { framegen = on; keep("framegen", on); sendOptions() }

    fun guestHz(version: String) = if (hz120 && version.substringBefore('.').toIntOrNull() in 6..8) 120 else 60

    /** iOS 6 has an iPhone 6's screen while it is shown Adaptive, from its next start. */
    var hiRes6 by mutableStateOf(prefs.getBoolean("hiRes6", false))
        private set
    fun hiRes6(on: Boolean) { hiRes6 = on; keep("hiRes6", on) }

    /** Translated system code is kept for later starts: for all, and for one iOS that differs. */
    var precompile by mutableStateOf(prefs.getBoolean("pcache", false))
        private set
    fun precompile(on: Boolean) { precompile = on; keep("pcache", on) }
    private val precompileOf = mutableStateMapOf<String, Boolean>().apply {
        for ((k, v) in prefs.all) if (k.startsWith("pcache:") && v is Boolean) put(k.substringAfter(':'), v)
    }
    fun precompiles(id: String) = precompileOf[id] ?: precompile
    fun precompile(id: String, on: Boolean) {
        if (on == precompile) precompileOf.remove(id) else precompileOf[id] = on   // the same as for all: follows it
        prefs.edit().apply { if (on == precompile) remove("pcache:$id") else putBoolean("pcache:$id", on) }.apply()
    }

    /** Where OpenSSH in that iOS is to be reached on this device. */
    private val sshPorts = mutableStateMapOf<String, Int>().apply {
        for ((k, v) in prefs.all) if (k.startsWith("ssh:") && v is Int) put(k.substringAfter(':'), v)
    }
    fun sshPort(id: String) = sshPorts[id] ?: SSH_PORT
    fun sshPort(id: String, port: Int) {
        sshPorts[id] = port
        prefs.edit().putInt("ssh:$id", port).apply()
    }

    fun perfLog(on: Boolean) { perfLog = on; keep("perfLog", on) }

    /** What the phone's screen shows while this iOS starts, or with progress while it is restored. */
    fun artOf(ios: Ios, progress: Float? = null, panel: Pair<Int, Int>? = null): BootArt {
        val kind = Phones.of(ios.board)
        val px = kind?.spec?.let { it.pxW to it.pxH } ?: panel ?: (640 to 960)
        return BootArt.of(ios.board, ios.version, kind?.let(::lookOf), px.first, px.second, progress)
    }
    fun lcd(on: Boolean) { lcd = on; keep("lcd", on) }

    private var looks by mutableStateOf(prefs.all.filterKeys { it.startsWith("look.") }.mapValues { "${it.value}" })
    /** The 3D model a device is shown with: the colour picked for it, or its first. */
    fun lookOf(kind: PhoneKind): Look = looks["look.${kind.boards[0]}"].let { m -> kind.looks.firstOrNull { it.model == m } }
        ?: kind.looks[0]
    fun look(kind: PhoneKind, look: Look) {
        looks = looks + ("look.${kind.boards[0]}" to look.model)
        prefs.edit().putString("look.${kind.boards[0]}", look.model).apply()
    }

    // ---- the first screen: a device, and one of its iOS versions
    val kinds: List<PhoneKind> by derivedStateOf {
        val c = catalog
        if (c == null) emptyList() else Phones.all.filter { k -> c.devices.any { it.board in k.boards } }
    }
    private var pickedBoard by mutableStateOf(prefs.getString("device", null) ?: "")
    private var pickedIos by mutableStateOf(prefs.all.filterKeys { it.startsWith("ios.") }.mapValues { "${it.value}" })

    /** The one picked last; before that one that can be started, or the iPhone 4. */
    val pickedKind: PhoneKind?
        get() = kinds.firstOrNull { pickedBoard in it.boards }
            ?: catalog?.devices?.firstOrNull { it.built }?.let { ready -> kinds.firstOrNull { ready.board in it.boards } }
            ?: kinds.firstOrNull { "n90ap" in it.boards } ?: kinds.firstOrNull()

    fun versionsOf(kind: PhoneKind): List<Ios> = catalog?.devices.orEmpty().filter { it.board in kind.boards }.sortedWith(byVersion)

    /** Of a device: the iOS picked for it; before that one that is there, or the newest 6. */
    fun iosOf(kind: PhoneKind): Ios? {
        val all = versionsOf(kind)
        return all.firstOrNull { it.id == pickedIos["ios.${kind.boards[0]}"] } ?: all.firstOrNull { it.built } ?: all.firstOrNull { it.onPhone }
            ?: all.lastOrNull { it.buildable && it.version.startsWith("6.") } ?: all.lastOrNull { it.buildable } ?: all.lastOrNull()
    }

    fun pick(kind: PhoneKind) {
        pickedBoard = kind.boards[0]
        prefs.edit().putString("device", pickedBoard).apply()
    }
    fun pick(ios: Ios) {
        val kind = Phones.of(ios.board) ?: return
        pick(kind)
        pickedIos = pickedIos + ("ios.${kind.boards[0]}" to ios.id)
        prefs.edit().putString("ios.${kind.boards[0]}", ios.id).apply()
    }

    /** Touch ID: the finger on Home is one that iOS knows. */
    var fingerKnown by mutableStateOf(prefs.getBoolean("fingerKnown", true))
        private set
    fun fingerKnown(on: Boolean) { fingerKnown = on; keep("fingerKnown", on); sendOptions() }

    private fun keep(name: String, on: Boolean) = prefs.edit().putBoolean(name, on).apply()
    fun hideButtons(on: Boolean) { hideButtons = on; keep("hideButtons", on) }
    fun centreScreen(on: Boolean) { centreScreen = on; keep("centreScreen", on) }
    fun showFps(on: Boolean) { showFps = on; keep("showFps", on); sendOptions() }
    fun showMonitor(on: Boolean) { showMonitor = on; keep("showMonitor", on); sendOptions() }
    fun sharpness(to: String) {
        sharpness = to
        prefs.edit().putString("sharpness", to).apply()
        sendOptions()
    }
    /** Sharp again is as sharp as it was. */
    fun sharpen(on: Boolean) {
        if (!on && sharpness != "smooth") prefs.edit().putString("sharpnessBefore", sharpness).apply()
        sharpness(if (on) prefs.getString("sharpnessBefore", null) ?: "medium" else "smooth")
    }
    private fun sendOptions() = core.setOptions(mapOf("upscale" to sharpness, "fps" to (if (showFps) "1" else "0"),
        "monitor" to (if (showMonitor) "1" else "0"), "finger" to (if (fingerKnown) "1" else "0"),
        "adaptive" to (if (stageFailed || display == "adaptive") "1" else "0"),
        "framegen" to (if (framegen && hz120) "1" else "0")))

    // ---- where the person is: "list", "add:<id>", "file:<uri>", "job", "manage:<id>", "phone:<id>", "settings:<page>"
    //      While an iOS runs its phone is what the app shows: "phone" is then always next to "list", under all else.

    var stack by mutableStateOf<List<String>>(saved.get<ArrayList<String>>(STACK) ?: listOf("list"))
        private set
    val route: String get() = stack.last()

    private fun go(to: List<String>) {
        stack = to
        saved[STACK] = ArrayList(to)
    }

    fun push(route: String) = go(stack + route)
    fun replace(route: String) = go(stack.dropLast(1) + route)
    fun pop() {
        if (stack.size > 1) go(stack.dropLast(1))
    }
    /** The first screen, or the phone while iOS runs. */
    fun home() = if (runningId.isEmpty()) go(listOf("list")) else showPhone(runningId, false)
    private fun showPhone(id: String, keep: Boolean) =
        go(listOf("list", "phone:$id") + if (keep) stack.filterNot { it == "list" || it.startsWith("phone:") } else emptyList())
    private val hasPhone: Boolean get() = stack.any { it.startsWith("phone:") }
    private fun leavePhone() = go(stack.filterNot { it.startsWith("phone:") })

    // ---- the tool: the list and the one job

    var catalog by mutableStateOf<Catalog?>(null)
        private set
    var listFailed by mutableStateOf(false)
        private set
    var job by mutableStateOf(Job())
        private set
    /** A message for the person, shown until closed. */
    var notice by mutableStateOf<Notice?>(null)

    data class Notice(val title: String, val text: String)

    var welcomed by mutableStateOf(prefs.getBoolean("welcomed", false) || backends.skipWelcome)
        private set

    fun welcome() {
        prefs.edit().putBoolean("welcomed", true).apply()
        welcomed = true
        askNotifications()   // here, so that the question does not cover the first restore
    }

    var keepIpsw by mutableStateOf(prefs.getBoolean("keepIpsw", false))
        private set

    fun keep(on: Boolean) {
        prefs.edit().putBoolean("keepIpsw", on).apply()
        keepIpsw = on
    }

    fun refresh() {
        viewModelScope.launch {
            val c = tool.list()
            listFailed = c == null
            if (c != null) {
                if (catalog == null && job.active) c.find(job.device)?.let(::pick)   // the job was heard of before the list
                catalog = c
            }
        }
    }

    fun setWifiOnly(on: Boolean) = act {
        tool.setWifiOnly(on)
        null
    }

    /** A call on the tool: its error is shown, and the list is read again. */
    private fun act(then: () -> Unit = {}, call: suspend () -> Problem?) {
        viewModelScope.launch {
            val p = call()
            if (p == null) then() else notice = Notice("That did not work", p.message)
            refresh()
        }
    }

    private var starting = false

    /** Downloads (or carries on) and builds; the progress screen follows. */
    fun restore(ios: Ios) {
        // What stands in the way has a page of its own; else the one tap is all, with what Settings > Storage says.
        if (ios.needBytes > (catalog?.freeBytes ?: Long.MAX_VALUE)) push("add:${ios.id}") else download(ios.id)
    }

    fun download(id: String) {
        if (starting) return   // a second tap while the first is on its way
        if (askMemory(id) { download(id) }) return
        starting = true
        askNotifications()   // the job's progress is a notification
        act(then = { if (route == "add:$id") replace("job") else if (route != "job") push("job") }) {
            coming = id
            tool.startDownload(id, keepIpsw).also { starting = false; if (it != null) coming = "" }
        }
    }

    /** device: which iOS the file has, when that is known. */
    fun buildFile(uri: Uri, device: String = "") {
        if (starting) return
        starting = true
        askNotifications()
        act(then = { replace("job") }) {
            coming = device
            tool.startFile(uri).also { starting = false; if (it != null) coming = "" }
        }
    }

    /** The file the person has chosen here, to restore from: it is built as soon as it is known to be one. */
    var chosen: Uri? = null

    /** A file from the system picker: keep the right to read it, so that the job outlives the app's screens. */
    fun picked(uri: Uri) = picked(uri, here = true)
    private fun picked(uri: Uri, here: Boolean) {
        chosen = if (here) uri else null
        try {
            getApplication<Application>().contentResolver.takePersistableUriPermission(uri,
                Intent.FLAG_GRANT_READ_URI_PERMISSION)
        } catch (ignored: SecurityException) {   // not every provider gives a lasting right
        }
        val to = "file:$uri"
        if (route.startsWith("file:") || route.startsWith("add:")) replace(to) else push(to)
    }

    fun cancelJob() = act { tool.cancel(); null }
    fun resumeJob() = act { tool.resume() }
    fun dismissJob() = act(then = { if (route == "job") pop() }) { tool.dismiss(); null }
    fun eraseUserData(id: String) = act { whenOff(id) { tool.eraseUserData(id) } }
    fun deleteIos(id: String) = act(then = { if (route == "manage:$id") pop() }) { whenOff(id) { tool.deleteIos(id) } }

    /** Shuts that iOS down first if it runs. Its process lets go of the files a moment after it is said to have ended. */
    private suspend fun whenOff(id: String, change: suspend () -> Problem?): Problem? {
        if (runningId != id) return change()
        shutDown()
        for (i in 1..150) {
            if (runningId != id) break
            delay(200)
        }
        if (runningId == id) return null   // shutDown() has said it
        var p = change()
        for (i in 1..20) {
            if (p?.code != "running" && p?.code != "busy") break
            delay(500)
            p = change()
        }
        return p
    }

    fun deletePrecompiled(id: String) = act { tool.deletePrecompiled(id) }

    // ---- jailbreak: native/ipsw/jailbreak.cpp

    /** The iOS that Cydia is being downloaded for, "" for none, and how far that is. */
    var jailbreaking by mutableStateOf("")
        private set
    var jailbreakProgress by mutableFloatStateOf(0f)
        private set
    /** Why the last one failed, and for which iOS. */
    var jailbreakError by mutableStateOf<Pair<String, String>?>(null)
        private set

    /** It goes in while iOS is off: one that runs is started again for it. */
    fun jailbreak(id: String) {
        if (jailbreaking.isNotEmpty()) return
        jailbreaking = id
        jailbreakProgress = 0f
        jailbreakError = null
        viewModelScope.launch {
            val far = launch {
                while (true) {
                    delay(250)
                    jailbreakProgress = tool.jailbreakProgress()
                }
            }
            val p = tool.jailbreak(id)
            far.cancel()
            jailbreaking = ""
            if (p != null) jailbreakError = id to p.message else if (runningId == id) startAgain(id)
            refresh()
        }
    }

    fun safeMode(id: String) = act { tool.safeMode(id).also { if (it == null) startAgain(id) } }

    private suspend fun startAgain(id: String) {
        whenOff(id) { null }
        if (runningId.isEmpty()) boot(id)
    }

    // ---- the phone that iOS is being put on (RestoreScreen)

    /** The iOS that is just done: the bar stays full for a moment, then it starts. */
    var restoreFull by mutableStateOf("")
        private set
    /** The app can be seen. */
    var front = false

    /** The iOS that is being restored, when a phone can show it: not while another one runs, or with no 3D view. */
    val restoring: Ios?
        get() = catalog?.find(restoreFull.ifEmpty { coming.ifEmpty { if (job.active) job.device else "" } })
            ?.takeIf { !stageFailed && runningId.isEmpty() && Phones.of(it.board) != null }
    val restoreProgress: Float get() = if (restoreFull.isNotEmpty()) 1f else if (job.active) job.fraction else 0f

    /** What a job that was just asked for is going to be about, until it says so itself. */
    private var coming by mutableStateOf("")

    private fun restored(id: String) {
        restoreFull = id
        viewModelScope.launch {
            delay(900)
            restoreFull = ""
            val go = front && route == "job"
            if (route == "job") home()
            tool.dismiss()
            refresh()
            if (go) boot(id)   // as a real one does
        }
    }

    /** A job that has ended with nobody looking: back to the devices, where a failed one says why. */
    fun leaveJob() {
        home()
        if (job.state != Job.FAILED) act { tool.dismiss(); null }
    }
    fun deleteIpsw(id: String) = act { tool.deleteIpsw(id) }

    // ---- the core: the one iOS that runs

    var status by mutableStateOf<Status?>(null)
        private set
    /** Between a tap on Start and the service's answer. */
    private var booting by mutableStateOf(false)
    /** This screen has seen its run running, so that "not running" means it ended. */
    private var sawRun: Boolean
        get() = saved[SAW_RUN] ?: false
        set(v) { saved[SAW_RUN] = v }
    /** The process whose screen has been lit: the boot picture does not come back when the guest sleeps. */
    private var litPid by mutableStateOf(saved[LIT] ?: 0)
    /** The service is between two processes of one run (a guest restart), or has not yet said how a run ended. */
    private var between by mutableStateOf<String?>(null)
    private var betweenTimer: Coroutine? = null
    var shuttingDown by mutableStateOf(false)
        private set
    private var startFailed by mutableStateOf(false)
    /** Start was asked for another iOS than the one that runs. */
    var conflict by mutableStateOf<String?>(null)
    var silent by mutableStateOf(prefs.getBoolean("silent", false))
        private set
    private var ringerSent = 0

    /** The tool's id of the running iOS, "" when none runs. */
    val runningId: String get() = status?.takeIf { it.running }?.fw?.let(::idOf) ?: ""

    fun boot(id: String) {
        val running = runningId
        if (running.isNotEmpty() && running != id) {
            conflict = id
            return
        }
        if (running != id && askMemory(id) { boot(id) }) return
        catalog?.find(id)?.let(::pick)   // the first screen comes back to it
        if (running != id) display(startIn)
        showPhone(id, false)
        if (running == id) return
        start(id)
    }

    // ---- low memory: ui/Sources/Model.swift (askLowRAM) has the same notice

    /** An iOS that needs more memory than this device has for it. go: what to do once that is read. */
    class LowMemory(val version: String, val short: Boolean, val ram: Int, val best: Int, val go: () -> Unit)
    var lowMemory by mutableStateOf<LowMemory?>(null)
        private set
    private val memorySeen = mutableSetOf<String>()   // iOS versions accepted since the app came up

    /** true: the person is asked first. Once each time the app comes up, or never again, for each iOS version. */
    private fun askMemory(id: String, go: () -> Unit): Boolean {
        val version = id.removePrefix("ios").substringBefore(':')
        val info = ActivityManager.MemoryInfo()
        getApplication<Application>().getSystemService(ActivityManager::class.java).getMemoryInfo(info)
        val limit = info.totalMem shr 21   // MB: half of it, as CoreService.ramLimitMb gives the core
        val fit = fitOf(id, limit)
        if (fit == Fit.FINE || version in memorySeen || prefs.getBoolean("lowMemoryOff.$version", false)) return false
        lowMemory = LowMemory(version, fit == Fit.SHORT, ((info.totalMem + (1 shl 30) - 1) shr 30).toInt(),
            (9 downTo 6).firstOrNull { fitOf("ios$it:n51ap", limit) == Fit.FINE } ?: 5, go)
        return true
    }

    fun acceptMemory(never: Boolean) {
        val asked = lowMemory ?: return
        lowMemory = null
        memorySeen += asked.version
        if (never) prefs.edit().putBoolean("lowMemoryOff.${asked.version}", true).apply()
        asked.go()
    }

    fun refuseMemory() { lowMemory = null }

    // ---- a file that another app opens with this one

    /** An app file waiting for the person's word, or for iOS. */
    class Opened(val uri: Uri, val name: String) {
        var told by mutableStateOf(false)   // that an iOS has to run first
    }
    var opened by mutableStateOf<Opened?>(null)
        private set

    fun open(uri: Uri) {
        // Any app may send this: only what it can itself hand over, never a path in this app's own folders.
        if (uri.scheme != "content" || uri.authority?.startsWith(getApplication<Application>().packageName) == true) return
        val name = nameOf(uri)
        if (name.endsWith(".ipsw", ignoreCase = true)) picked(uri, here = false)
        else opened = Opened(uri, if (name.endsWith(".ipa", ignoreCase = true)) name.dropLast(4) else name)
    }

    fun installOpened(file: Opened) {
        boot(runningId)
        install(file.uri)
    }

    fun forgetOpened() { opened = null }

    fun startAgain() {
        val id = route.substringAfter("phone:", "")
        if (id.isNotEmpty()) start(id)
    }

    private fun start(id: String) {
        if (booting) return
        booting = true
        startFailed = false
        shuttingDown = false
        restarting = false
        sawRun = false
        litPid = 0
        saved[LIT] = 0
        endBetween()
        askNotifications()
        viewModelScope.launch {
            val ios = catalog?.find(id)
            val ok = core.start(id, buildMap {
                // iOS draws its own boot picture after ours: in the same colours.
                if (ios != null) put("white", if (artOf(ios).white) "1" else "0")
                if (jitCache > 0) put("jitCache", "$jitCache")
                if (perfLog) put("perfLog", "1")
                if (precompiles(id)) put("pcache", "1")
                if (hz120) put("hz120", "1")   // the core looks at the version itself
                if (hiRes6) put("hiRes6", "1")
                if (sshPort(id) != SSH_PORT) put("sshPort", "${sshPort(id)}")
            })
            core.status.value?.let { heard(it) }
            booting = false
            if (!ok && status?.running != true) startFailed = true
        }
    }

    val phonePage: PhonePage
        get() {
            val s = status
            val version = catalog?.find(route.substringAfter("phone:", ""))?.version
            val starting = when {
                restarting -> RESTARTING
                version == null -> "Starting iOS"
                else -> "Starting iOS $version"
            }
            return when {
                booting -> PhonePage.Waiting(starting, logo = true)
                startFailed -> PhonePage.Ended("iOS did not start", "Try again. If it keeps failing, restart this app.")
                s == null -> (sawRun && !restarting).let { PhonePage.Waiting(if (it) "Reconnecting" else starting, logo = !it) }
                s.running && s.phase == "ended" -> PhonePage.Waiting("Shutting down", logo = false)
                // iOS shows itself how it shuts down.
                s.running && (s.phase == "running" || litPid == s.pid) -> PhonePage.Live
                s.running -> PhonePage.Waiting(if (shuttingDown) "Shutting down" else starting, logo = true)
                between != null -> (if (restarting) RESTARTING else between!!).let { PhonePage.Waiting(it, logo = it == RESTARTING) }
                else -> ended(s.exit)
            }
        }

    private fun ended(exit: String): PhonePage.Ended = when {
        exit.startsWith("cannot start") ->
            PhonePage.Ended("iOS could not start",
                exit.removePrefix("cannot start:").trim().replaceFirstChar { it.uppercase() })
        exit == "exit status 0" -> PhonePage.Ended("iOS shut down", "")
        exit == "the system needed its memory" -> PhonePage.Ended("Android closed iOS",
            "It needed the memory. Closing other apps helps.")
        exit == "stopped from the system's settings" -> PhonePage.Ended("iOS was stopped", "Stopped from Android's settings.")
        exit.isEmpty() -> PhonePage.Ended("iOS stopped", "")
        else -> PhonePage.Ended("iOS stopped unexpectedly", exit.replaceFirstChar { it.uppercase() })
    }

    private fun startBetween(text: String, millis: Long) {
        if (between == text) return
        endBetween()
        between = text
        betweenTimer = viewModelScope.launch {
            delay(millis)
            between = null
            sawRun = false
        }
    }

    private fun endBetween() {
        betweenTimer?.cancel()
        between = null
    }

    /** The last status of a connection: what a new one is compared with. */
    private var last: Status? = null

    /** iOS restarted itself, and the new run has no picture yet. */
    private var restarting by mutableStateOf(false)

    /** The core's process is gone. Android says why a little later: a restart of iOS's own is said as one. */
    private fun lost(pid: Int) {
        restarting = false
        viewModelScope.launch {
            // For up to 5 s: the record can be complete only when the next run is already there.
            repeat(25) {
                if (core.restarted(pid)) {
                    restarting = true
                    return@launch
                }
                delay(200)
            }
        }
    }

    private fun heard(s: Status?) {
        val before = status
        status = s
        if (s == null) {
            if (before?.running == true) lost(before.pid)
            return
        }
        // The run that restarted can be heard of only when its successor is already there.
        if (s.running && last?.running == true && last?.pid != s.pid && core.restarted(last!!.pid)) restarting = true
        if (s.running && (s.phase == "running" || litPid == s.pid)) restarting = false
        installs(last, s)
        last = s
        if (s.running) {
            sawRun = true
            if (!hasPhone) showPhone(idOf(s.fw), true)   // the app is opened while iOS runs
            followGps(s)
            endBetween()
            if (s.phase == "running" && litPid != s.pid) {
                litPid = s.pid
                saved[LIT] = s.pid
            }
            // The side switch is the person's, not the guest's: a new run is told where it is.
            if (s.phase == "running" && ringerSent != s.pid) {
                ringerSent = s.pid
                if (silent) core.button(Core.RINGER, false)
            }
        } else {
            shuttingDown = false
            if (hasPhone) {
                when {
                    // Turned off here, or in iOS itself.
                    (s.exitAsked || s.exit == "exit status 0") && sawRun -> { sawRun = false; endBetween(); leavePhone() }
                    booting -> {}
                    // The service starts the iOS again by itself.
                    sawRun && s.restarting -> startBetween(RESTARTING, 30_000)
                    sawRun && s.exit.isEmpty() -> startBetween("Reconnecting", 20_000)
                    !sawRun && !startFailed && s.exit.isEmpty() -> leavePhone()   // restored after everything was gone
                    else -> endBetween()
                }
            }
        }
        if (before?.running != s.running) refresh()
    }

    /**
     * iOS shuts down as launchd does it; the core powers it off when that takes longer than 5 s, and so does this when
     * iOS does not take the request. An iOS that is not far enough up for either is asked again until it is.
     */
    fun shutDown() {
        if (shuttingDown) return
        shuttingDown = true
        viewModelScope.launch {
            repeat(120) {
                if (core.shutDown(false) || core.shutDown(true) || !shuttingDown) return@launch
                delay(500)
            }
            shuttingDown = false
            notice = Notice("Could not shut down", "iOS did not take the request.")
        }
    }

    // ---- buttons

    private val held = mutableSetOf<Int>()

    fun press(button: Int, down: Boolean) {
        if (down) held.add(button) else if (!held.remove(button)) return
        core.button(button, down)
    }

    fun releaseButtons() {
        held.toList().forEach { press(it, false) }
    }

    fun toggleSilent() {
        silent = !silent
        prefs.edit().putBoolean("silent", silent).apply()
        core.button(Core.RINGER, !silent)
    }

    /** The phone is up and nothing covers it: the volume keys are the guest's. */
    var keysToGuest = false

    /** A line over the phone about an app that was just installed. */
    var installed by mutableStateOf("")
        private set
    private var installedTimer: Coroutine? = null

    fun install(uri: Uri) {
        viewModelScope.launch {
            val name = nameOf(uri)
            val why = core.installApp(uri, name)
            // The queue's own lines name an app without ".ipa": so does this one.
            val app = if (name.endsWith(".ipa", ignoreCase = true)) name.dropLast(4) else name
            if (why != null) notice = Notice("Could not install $app", why)
        }
    }

    /** What the queue of this run finished or gave up since it was last heard. */
    private fun installs(before: Status?, now: Status) {
        if (before == null || before.pid != now.pid) return
        val was = before.install
        val q = now.install
        if (q.failed > was.failed) notice = Notice("Could not install ${q.last}", q.error)
        else if (q.done > was.done) {
            installed = q.last
            installedTimer?.cancel()
            installedTimer = viewModelScope.launch {
                delay(4000)
                installed = ""
            }
        }
    }

    private fun nameOf(uri: Uri): String {
        try {
            getApplication<Application>().contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null,
                null)?.use { c -> if (c.moveToFirst()) c.getString(0)?.let { return it } }
        } catch (ignored: RuntimeException) {   // a provider's own trouble
        }
        return "the app"
    }

    // ---- permissions

    /**
     * Whether this run of iOS has opened its GPS, which a device without one never does: only then is there a switch for
     * it. Kept with the run's process id, for a screen that comes back after iOS has closed the GPS again.
     */
    var hasGps by mutableStateOf(false)
        private set

    private fun followGps(s: Status) {
        if (s.wanted and Status.WANTS_LOCATION != 0 && prefs.getInt("gps", 0) != s.pid)
            prefs.edit().putInt("gps", s.pid).apply()
        hasGps = prefs.getInt("gps", 0) == s.pid
    }

    /** The "Location" switch: off at first, remembered, and off again when the permission is not there. */
    var location by mutableStateOf(prefs.getBoolean("location", false) && mayLocate())
        private set

    private fun mayLocate() = listOf(Manifest.permission.ACCESS_FINE_LOCATION, Manifest.permission.ACCESS_COARSE_LOCATION)
        .any { getApplication<Application>().checkSelfPermission(it) == PackageManager.PERMISSION_GRANTED }

    private fun allowLocation(on: Boolean) {
        location = on
        prefs.edit().putBoolean("location", on).apply()
        core.setLocationAllowed(on)
    }

    fun toggleLocation() {
        if (location) allowLocation(false)
        else if (mayLocate()) allowLocation(true)
        else ask = ask + listOf(Manifest.permission.ACCESS_FINE_LOCATION, Manifest.permission.ACCESS_COARSE_LOCATION)
    }

    /** A permission request came back; only the switch asks for the location ones. */
    fun answered(permissions: Set<String>) {
        if (Manifest.permission.ACCESS_FINE_LOCATION in permissions) {
            allowLocation(mayLocate())
            if (!location) stays("Location stays off")
        }
        // iOS goes on without them: say why it hears and sees nothing. Both can be asked for at once.
        val microphone = refused(permissions, Manifest.permission.RECORD_AUDIO)
        val camera = refused(permissions, Manifest.permission.CAMERA)
        if (microphone && camera) stays("Microphone and camera stay off", "iOS records silence and sees a test pattern. ",
            "them")
        else if (microphone) stays("Microphone stays off", "iOS records silence. ")
        else if (camera) stays("Camera stays off", "iOS sees a test pattern. ")
    }

    private fun refused(asked: Set<String>, permission: String) = permission in asked &&
        getApplication<Application>().checkSelfPermission(permission) != PackageManager.PERMISSION_GRANTED

    private fun stays(title: String, so: String = "", it: String = "it") {
        notice = Notice(title, "${so}You can allow $it for Purplish in Android's settings.")
    }

    /** Permissions to ask for now; the activity takes them. */
    var ask by mutableStateOf<List<String>>(emptyList())
        private set
    private val asked = mutableSetOf<String>()

    fun asked() {
        ask = emptyList()
    }

    private fun want(vararg permissions: String) {
        val app = getApplication<Application>()
        val missing = permissions.filter {
            asked.add(it) && app.checkSelfPermission(it) != PackageManager.PERMISSION_GRANTED
        }
        if (missing.isNotEmpty()) ask = ask + missing
    }

    /** After the first page, else at the first download or boot; never again, and nothing waits for the answer. */
    private fun askNotifications() {
        if (Build.VERSION.SDK_INT < 33 || prefs.getBoolean("notificationsAsked", false)) return
        prefs.edit().putBoolean("notificationsAsked", true).apply()
        want(Manifest.permission.POST_NOTIFICATIONS)
    }

    private fun wanted(bits: Int) {
        if (bits and Status.WANTS_MICROPHONE != 0) want(Manifest.permission.RECORD_AUDIO)
        if (bits and Status.WANTS_CAMERA != 0) want(Manifest.permission.CAMERA)
    }

    init {
        val fresh = saved.get<ArrayList<String>>(STACK) == null
        core.setLocationAllowed(location)
        sendOptions()
        viewModelScope.launch {
            core.status.collect {
                heard(it)
                if (it?.running == true) wanted(it.wanted)
            }
        }
        viewModelScope.launch {
            var last = ""
            tool.job.collect {
                // Another device's iOS is on its way now: that is the one to look at.
                if (it.active && it.device != job.device) catalog?.find(it.device)?.let(::pick)
                val before = job
                job = it
                if (it.active && it.device.isNotEmpty() || !it.active && before.active) coming = ""
                if (it.state == Job.DONE && before.active && before.device == it.device && route == "job" && front &&
                    !stageFailed && runningId.isEmpty() && catalog?.find(it.device)?.let { d -> Phones.of(d.board) } != null)
                    restored(it.device)
                // The app is opened while one is on its way.
                if (fresh && !starting && it.active && !before.exists && stack == listOf("list") && !stageFailed) push("job")
                val key = "${it.state} ${it.stage} ${it.device}"
                if (key != last) refresh()   // the list's states follow the job's
                last = key
            }
        }
        core.connect()
        tool.connect()
        refresh()
        // Stand-ins only, and not again when the saved screens come back.
        if (fresh) {
            backends.open.forEach { push(it) }
            if (backends.autoBoot.isNotEmpty()) boot(backends.autoBoot)
        }
    }

    override fun onCleared() {
        core.close()
        tool.close()
    }

    private companion object {
        const val STACK = "stack"
        const val SAW_RUN = "sawRun"
        const val LIT = "lit"
        const val RESTARTING = "Restarting iOS"
        const val SSH_PORT = 2222   // native/kern/bsd_net.cpp has the same
    }
}

/** CoreService's "fw" (ios6.1.4-n41ap) as the tool's id (ios6.1.4:n41ap). */
fun idOf(fw: String): String {
    val cut = fw.lastIndexOf('-')
    return if (cut < 0) fw else fw.substring(0, cut) + ":" + fw.substring(cut + 1)
}

enum class Fit { FINE, TIGHT, SHORT }   // TIGHT: big games suffer; SHORT: the stock apps too

/** How an iOS fits into limit MB. The needs are the iPhone app's (JitCache.fit in ui/Sources/Model.swift), measured there. */
fun fitOf(id: String, limit: Long): Fit {
    val (apps, games) = when (id.removePrefix("ios").takeWhile { it.isDigit() }.toIntOrNull() ?: 0) {
        in 0..5 -> return Fit.FINE
        6 -> 1100 to 1450
        7 -> if (id.endsWith(":n51ap")) 1450 to 1850 else 1250 to 1650   // 64-bit, 32-bit
        8 -> 1700 to 2200
        9 -> 2000 to 2450
        else -> 2400 to 2900
    }
    return if (limit < apps) Fit.SHORT else if (limit < games) Fit.TIGHT else Fit.FINE
}

/** The two services behind the app, or stand-ins (src/debug). open: routes to show at the start (stand-ins only). */
class Backends(val core: Core, val tool: Tool, val open: List<String> = emptyList(), val autoBoot: String = "",
               val skipWelcome: Boolean = false)
