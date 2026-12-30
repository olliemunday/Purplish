package org.purplish.app.ui

import android.net.Uri
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.launch

private const val MB = 1_000_000L
private const val GB = 1_000_000_000L

/**
 * A stand-in for ToolService that holds its list in memory and moves a job along by itself. Scenarios: empty, states,
 * nolist, lowspace, download, copy, build, waiting-wifi, waiting-network, paused, failed, interrupted, cancelled,
 * done; anything else has two iOS versions ready.
 */
class FakeTool(private val scenario: String, private val fileAnswer: String) : Tool {
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
    private val state = MutableStateFlow(Job())
    override val job: StateFlow<Job> = state
    private var wifiOnly = true
    private val free = if (scenario == "lowspace") 1_300 * MB else 42 * GB
    private var devices = catalogue()

    private fun ios(id: String, product: String, ipsw: Long, build: String): Ios {
        val board = id.substringAfter(':')
        val version = id.substringAfter("ios").substringBefore(':')
        val file = "${product}_${version}_${build}_Restore.ipsw"
        return Ios(id, board, product, version, build, file, "http://appldnld.apple.com/iPhone/$file", ipsw,
            ipsw * 3 + 300 * MB)
    }

    private fun catalogue(): List<Ios> {
        val all = listOf(
            ios("ios6.1.4:n41ap", "iPhone5,1", 1_100 * MB, "10B350"),
            ios("ios6.1.3:n41ap", "iPhone5,1", 1_100 * MB, "10B329"),
            ios("ios7.1.2:n41ap", "iPhone5,1", 1_400 * MB, "11D257"),
            ios("ios9.3.5:n41ap", "iPhone5,1", 2_000 * MB, "13G36"),
            ios("ios6.1.6:n81ap", "iPod4,1", 850 * MB, "10B500"),
            ios("ios6.1.3:n90ap", "iPhone3,1", 900 * MB, "10B329"),
            ios("ios4.2.1:n90ap", "iPhone3,1", 620 * MB, "8C148"),
            ios("ios3.1.3:n88ap", "iPhone2,1", 320 * MB, "7E18"),
            ios("ios10.3.3:n71ap", "iPhone8,1", 2_900 * MB, "14G60")
                .copy(buildable = false, why = "This version cannot be built on this device yet."),
            ios("ios6.1.3:p105ap", "iPad2,5", 930 * MB, "10B329"),
            ios("ios1.0:m68ap", "iPhone1,1", 90 * MB, "1A543a"),
        )
        fun List<Ios>.put(id: String, change: (Ios) -> Ios) = map { if (it.id == id) change(it) else it }
        val built = { i: Ios ->
            i.copy(state = Ios.READY, packageBytes = 1_820 * MB, userBytes = 140 * MB, userData = true)
        }
        return when (scenario) {
            "empty" -> all
            "states" -> all
                .put("ios6.1.4:n41ap") { built(it).copy(state = Ios.RUNNING) }
                .put("ios6.1.6:n81ap") { built(it).copy(savedIpswBytes = it.ipswBytes) }
                .put("ios6.1.3:n90ap") { it.copy(state = Ios.PARTIAL, partialBytes = 410 * MB) }
                .put("ios4.2.1:n90ap") { it.copy(state = Ios.DOWNLOADED, savedIpswBytes = it.ipswBytes) }
                .put("ios3.1.3:n88ap") { it.copy(state = Ios.BROKEN, packageBytes = 210 * MB) }
            else -> all
                .put("ios6.1.4:n41ap", built)
                .put("ios6.1.6:n81ap") {
                    built(it).copy(packageBytes = 1_240 * MB, userBytes = 30 * MB, savedIpswBytes = it.ipswBytes)
                }
        }
    }

    private fun jobAt(state: String, stage: String, fraction: Float, device: String = "ios7.1.2:n41ap",
                      kind: String = "download", message: String = "", detail: String = "", code: String = ""): Job {
        val total = 1_400 * MB
        val version = if (device.isEmpty()) "" else device.substringAfter("ios").substringBefore(':')
        return Job(state, kind, device, version, stage, (total * fraction * 1.4f).toLong().coerceAtMost(total), total,
            fraction, 6_200_000, code, message, detail)
    }

    private fun set(j: Job) {
        state.value = j
        devices = devices.map {
            if (it.id != j.device) it
            else when {
                j.state == Job.DONE -> it.copy(state = Ios.READY, packageBytes = 2_100 * MB, userBytes = 20 * MB,
                    userData = true, partialBytes = 0)
                j.active && j.stage == "download" -> it.copy(state = Ios.DOWNLOADING)
                j.active -> it.copy(state = Ios.BUILDING)
                j.kind == "download" && j.exists -> it.copy(state = Ios.PARTIAL, partialBytes = 520 * MB)
                else -> it.copy(state = Ios.NONE, partialBytes = 0)
            }
        }
    }

    private fun run(kind: String, device: String) {
        scope.launch {
            val stages = (if (kind == "file") listOf("verify") else listOf("download", "verify")) +
                listOf("unzip", "decrypt+extract", "devicetree", "overlay", "finish")
            var f = state.value.fraction
            while (f < 1f) {
                delay(700)
                val now = state.value
                if (now.device != device || now.state != Job.RUNNING) return@launch
                f += 0.02f
                if (f < 1f) set(jobAt(Job.RUNNING, stages[(f * stages.size).toInt().coerceIn(0, stages.size - 1)], f,
                    device, kind))
            }
            set(jobAt(Job.DONE, "finish", 1f, device, kind))
        }
    }

    init {
        when (scenario) {
            "download" -> set(jobAt(Job.RUNNING, "download", 0.34f))
            "copy" -> set(jobAt(Job.RUNNING, "copy", 0.12f, "", "file"))
            "build" -> set(jobAt(Job.RUNNING, "decrypt+extract", 0.61f))
            "waiting-wifi" -> set(jobAt(Job.WAITING_WIFI, "download", 0.18f,
                message = "Downloading waits for Wi-Fi, so that it does not use your mobile data."))
            "waiting-network" -> set(jobAt(Job.WAITING_NETWORK, "download", 0.18f,
                message = "There is no network. The download goes on when there is one."))
            "paused" -> set(jobAt(Job.PAUSED, "download", 0.47f,
                message = "The server stopped answering. It will be tried again."))
            "failed" -> set(jobAt(Job.FAILED, "decrypt+extract", 0.55f, code = "no-space",
                message = "There is not enough free space. Free about 2 GB and try again.",
                detail = "write rootfs: ENOSPC"))
            "interrupted" -> set(jobAt(Job.FAILED, "unzip", 0.4f, code = "interrupted",
                message = "Android stopped the job before it was done."))
            "cancelled" -> set(jobAt(Job.CANCELLED, "download", 0.3f, code = "cancelled"))
            "done" -> set(jobAt(Job.DONE, "finish", 1f))
        }
        if (state.value.state == Job.RUNNING) run(state.value.kind, state.value.device)
    }

    fun setRunning(id: String, running: Boolean) {
        devices = devices.map { if (it.id != id) it else it.copy(state = if (running) Ios.RUNNING else Ios.READY) }
    }

    override fun connect() {}

    override fun close() {
        scope.cancel()
    }

    override suspend fun list(): Catalog? =
        if (scenario == "nolist") null else Catalog(free, wifiOnly, devices)

    override suspend fun identify(uri: Uri): Identify {
        delay(900)
        val found = Identify.Found("ios6.1.3:n90ap", "6.1.3", "10B329", "iPhone3,1", 3 * GB, free, false)
        fun no(code: String, message: String) = Identify(problem = Problem(code, message))
        return when (fileAnswer) {
            "ready" -> Identify(found = found.copy(device = "ios6.1.4:n41ap", version = "6.1.4", build = "10B350",
                product = "iPhone5,1", ready = true))
            "no-space" -> Identify(found = found.copy(freeBytes = 1_200 * MB))
            "not-ipsw" -> no("not-ipsw", "This is not an IPSW file. Pick the file that ends in .ipsw.")
            "damaged" -> no("damaged", "The file is damaged or not complete. Download it again.")
            "unsupported" -> no("unsupported", "Purplish cannot run iOS 8.4 on iPad3,4 yet.")
            "cannot-tell" -> no("cannot-tell",
                "This file cannot be read where it is. Purplish has to copy it first to see what it is.")
            "busy" -> no("busy", "Another iOS is being added. Wait until it is done, or cancel it.")
            else -> Identify(found = found)
        }
    }

    private fun begin(kind: String, device: String): Problem? {
        if (state.value.active) return Problem("busy", "Another iOS is being added. Wait until it is done, or cancel it.")
        set(jobAt(Job.RUNNING, if (kind == "file") "verify" else "download", 0.02f, device, kind))
        run(kind, device)
        return null
    }

    override suspend fun startFile(uri: Uri): Problem? = begin("file", "ios6.1.3:n90ap")

    override suspend fun startDownload(device: String, keepIpsw: Boolean): Problem? = begin("download", device)

    override suspend fun setWifiOnly(wifiOnly: Boolean) {
        this.wifiOnly = wifiOnly
        val j = state.value
        if (!wifiOnly && j.state == Job.WAITING_WIFI) {
            set(j.copy(state = Job.RUNNING, message = ""))
            run(j.kind, j.device)
        }
    }

    override suspend fun cancel() {
        val j = state.value
        if (j.active) set(j.copy(state = Job.CANCELLED, code = "cancelled", message = ""))
    }

    override suspend fun resume(): Problem? {
        val j = state.value
        set(j.copy(state = Job.RUNNING, message = "", detail = "", code = ""))
        run(j.kind, j.device)
        return null
    }

    override suspend fun dismiss() {
        state.value = Job()
    }

    override suspend fun eraseUserData(device: String): Problem? {
        devices = devices.map {
            if (it.id != device) it
            else it.copy(userData = false, userBytes = 0, packageBytes = it.packageBytes - it.userBytes)
        }
        return null
    }

    private fun change(device: String, how: (Ios) -> Ios): Problem? {
        devices = devices.map { if (it.id == device) how(it) else it }
        return null
    }
    override suspend fun deletePrecompiled(device: String) = change(device) {
        it.copy(precompiledBytes = 0, packageBytes = it.packageBytes - it.precompiledBytes)
    }
    private var got = 0f
    override suspend fun jailbreak(device: String): Problem? {
        for (i in 0..20) {
            got = i / 20f
            delay(150)
        }
        return change(device) { it.copy(jailbreak = Ios.INSTALLED) }
    }
    override suspend fun jailbreakProgress() = got
    override suspend fun safeMode(device: String) = change(device) { it.copy(safeModeQueued = true) }

    override suspend fun deleteIos(device: String): Problem? {
        devices = devices.map {
            if (it.id != device) it
            else it.copy(state = Ios.NONE, packageBytes = 0, userBytes = 0, userData = false, partialBytes = 0)
        }
        return null
    }

    override suspend fun files(device: String, words: List<String>, out: String) {}

    override suspend fun deleteIpsw(device: String): Problem? {
        devices = devices.map {
            if (it.id != device) it
            else it.copy(savedIpswBytes = 0, partialBytes = 0,
                state = if (it.state == Ios.DOWNLOADED || it.state == Ios.PARTIAL) Ios.NONE else it.state)
        }
        return null
    }
}
