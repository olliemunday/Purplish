package org.purplish.app.ui

import android.net.Uri
import kotlinx.coroutines.flow.StateFlow
import org.json.JSONException
import org.json.JSONObject

/** What the UI asks of ITool (getting iOS onto the phone), with its JSON texts already read. */
interface Tool {
    /** The job, or one with state "none". Kept up to date while connected. */
    val job: StateFlow<Job>
    fun connect()
    fun close()
    /** null: the list cannot be read (the service is not there). */
    suspend fun list(): Catalog?
    suspend fun identify(uri: Uri): Identify
    suspend fun startFile(uri: Uri): Problem?
    suspend fun startDownload(device: String, keepIpsw: Boolean): Problem?
    suspend fun setWifiOnly(wifiOnly: Boolean)
    suspend fun cancel()
    suspend fun resume(): Problem?
    suspend fun dismiss()
    suspend fun eraseUserData(device: String): Problem?
    suspend fun deleteIos(device: String): Problem?
    suspend fun deletePrecompiled(device: String): Problem?
    /** Returns when it is downloaded; it goes in at the next start. */
    suspend fun jailbreak(device: String): Problem?
    suspend fun jailbreakProgress(): Float
    suspend fun safeMode(device: String): Problem?
    suspend fun deleteIpsw(device: String): Problem?
    /** The files of an iOS that does not run: words as in native/kern/guest_files.h, the answer in the file out. */
    suspend fun files(device: String, words: List<String>, out: String)
}

/** An error of the tool: message is a sentence for the person, detail is for the log. */
data class Problem(val code: String, val message: String, val detail: String = "") {
    companion object {
        fun of(json: String?): Problem? {
            if (json == null) return null
            val o = json.asJson()
            return Problem(o.optString("code", "failed"), o.optString("message").ifEmpty { "That did not work." },
                o.optString("detail"))
        }
    }
}

/** One iOS the app knows: a device and a version. */
data class Ios(
    val id: String, val board: String, val product: String, val version: String, val build: String = "",
    val file: String = "", val url: String = "", val ipswBytes: Long = 0, val needBytes: Long = 0,
    val state: String = NONE, val buildable: Boolean = true, val why: String = "",
    val packageBytes: Long = 0, val userBytes: Long = 0, val userData: Boolean = false,
    val partialBytes: Long = 0, val savedIpswBytes: Long = 0,
    val precompiledBytes: Long = 0, val jailbreak: String = NONE, val safeModeQueued: Boolean = false, val jailbreakError: String = "",
) {
    val name: String get() = deviceName(board, product)
    val title: String get() = "$name, iOS $version"
    /** Something of it is on the phone. */
    val onPhone: Boolean get() = state != NONE || partialBytes > 0 || savedIpswBytes > 0 || packageBytes > 0
    val built: Boolean get() = state == READY || state == RUNNING
    val totalBytes: Long get() = packageBytes + partialBytes + savedIpswBytes

    companion object {
        const val NONE = "none"
        const val DOWNLOADING = "downloading"
        const val PARTIAL = "partial"
        const val DOWNLOADED = "downloaded"
        const val BUILDING = "building"
        const val READY = "ready"
        const val RUNNING = "running"
        const val BROKEN = "broken"
        const val QUEUED = "queued"         // the jailbreak: goes in at the next start
        const val INSTALLED = "installed"

        fun of(o: JSONObject) = Ios(
            id = o.optString("id"), board = o.optString("board"), product = o.optString("product"),
            version = o.optString("version"), build = o.optString("build"), file = o.optString("file"),
            url = o.optString("url"), ipswBytes = o.optLong("ipswBytes"), needBytes = o.optLong("needBytes"),
            state = o.optString("state", NONE), buildable = o.optBoolean("buildable", true), why = o.optString("why"),
            packageBytes = o.optLong("packageBytes"), userBytes = o.optLong("userBytes"),
            userData = o.optBoolean("userData"), partialBytes = o.optLong("partialBytes"),
            savedIpswBytes = o.optLong("savedIpswBytes"), precompiledBytes = o.optLong("precompiledBytes"),
            jailbreak = o.optString("jailbreak", NONE), safeModeQueued = o.optBoolean("safeModeQueued"),
            jailbreakError = o.optString("jailbreakError"))
    }
}

data class Catalog(val freeBytes: Long, val wifiOnly: Boolean, val devices: List<Ios>) {
    fun find(id: String) = devices.firstOrNull { it.id == id }

    companion object {
        fun of(json: String): Catalog {
            val o = json.asJson()
            val list = o.optJSONArray("devices")
            return Catalog(o.optLong("freeBytes"), o.optBoolean("wifiOnly", true),
                (0 until (list?.length() ?: 0)).mapNotNull { list?.optJSONObject(it)?.let(Ios::of) })
        }
    }
}

data class Job(
    val state: String = NONE, val kind: String = "", val device: String = "", val version: String = "",
    val stage: String = "", val done: Long = 0, val total: Long = 0, val fraction: Float = 0f, val speed: Long = 0,
    val code: String = "", val message: String = "", val detail: String = "",
) {
    val exists: Boolean get() = state != NONE
    /** Still going to get somewhere by itself. */
    val active: Boolean get() = state == RUNNING || state == WAITING_NETWORK || state == WAITING_WIFI || state == PAUSED

    companion object {
        const val NONE = "none"
        const val RUNNING = "running"
        const val WAITING_NETWORK = "waiting-network"
        const val WAITING_WIFI = "waiting-wifi"
        const val PAUSED = "paused"
        const val DONE = "done"
        const val FAILED = "failed"
        const val CANCELLED = "cancelled"

        fun of(json: String): Job {
            val o = json.asJson()
            return Job(o.optString("state", NONE), o.optString("kind"), o.optString("device"), o.optString("version"),
                o.optString("stage"), o.optLong("done"), o.optLong("total"),
                o.optDouble("fraction", 0.0).toFloat().coerceIn(0f, 1f), o.optLong("speed"),
                o.optString("code"), o.optString("message"), o.optString("detail"))
        }
    }
}

/** What a picked file is. Exactly one of the two is set. */
data class Identify(val found: Found? = null, val problem: Problem? = null) {
    data class Found(val device: String, val version: String, val build: String, val product: String,
                     val needBytes: Long, val freeBytes: Long, val ready: Boolean)

    companion object {
        fun of(json: String): Identify {
            val o = json.asJson()
            if (!o.optBoolean("ok")) return Identify(problem = Problem.of(json))
            return Identify(found = Found(o.optString("device"), o.optString("version"), o.optString("build"),
                o.optString("product"), o.optLong("needBytes"), o.optLong("freeBytes"), o.optBoolean("ready")))
        }
    }
}

/** Empty for a text that is not a JSON object: every field then has its default. */
fun String.asJson(): JSONObject = try {
    JSONObject(this)
} catch (e: JSONException) {
    JSONObject()
}

/** The names of the iPhone app (ui/Sources/Model.swift); a board it does not have is shown by its product. */
fun deviceName(board: String, product: String): String = when (board) {
    "m68ap" -> "iPhone"
    "n82ap" -> "iPhone 3G"
    "n88ap" -> "iPhone 3GS"
    "n90ap", "n92ap" -> "iPhone 4"
    "n94ap" -> "iPhone 4S"
    "n41ap" -> "iPhone 5"
    "n51ap" -> "iPhone 5s"
    "n61ap" -> "iPhone 6"
    "n71ap" -> "iPhone 6s"
    "n45ap" -> "iPod touch"
    "n72ap" -> "iPod touch 2G"
    "n81ap" -> "iPod touch 4G"
    "n78ap" -> "iPod touch 5G"
    "k48ap" -> "iPad"
    "p105ap" -> "iPad mini"
    else -> product.ifEmpty { board }
}
