package org.purplish.app.ui

import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.ServiceConnection
import android.net.Uri
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.ParcelFileDescriptor
import android.os.RemoteException
import android.provider.OpenableColumns
import android.util.Log
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.withContext
import org.purplish.app.ITool
import org.purplish.app.IToolListener
import org.purplish.app.ToolService
import java.io.IOException

/**
 * The binding to ToolService. A job runs on there without this; after a new bind, job() says where it is. The :tool
 * process ends when it is unbound and idle, or Android may take it, so its death is ordinary: this binds again and
 * nothing is said. Every call reads the disk, so none is made on the main thread.
 *
 * ToolService has one listener, so the whole UI process has one of these, and it counts its users.
 */
class RealTool(private val context: Context) : Tool {
    /**
     * Debug builds only. When set (to "" or an address), downloads never use the device's own address, which is
     * Apple's: a test cannot reach it by mistake.
     */
    var localUrl: String? = null
    private var clients = 0
    private val state = MutableStateFlow(Job())
    override val job: StateFlow<Job> = state
    private val main = Handler(Looper.getMainLooper())
    @Volatile private var tool: ITool? = null
    private var bound = false
    private var closed = false

    private val listener = object : IToolListener.Stub() {
        override fun job(job: String) {
            state.value = Job.of(job)
        }
    }

    private val connection = object : ServiceConnection {
        override fun onServiceConnected(name: ComponentName, binder: IBinder) {
            val t = ITool.Stub.asInterface(binder)
            tool = t
            Thread {
                try {
                    t.listen(listener)
                    state.value = Job.of(t.job())
                } catch (e: RemoteException) {
                    Log.w(TAG, "tool: gone before it answered")
                }
            }.start()
        }

        override fun onServiceDisconnected(name: ComponentName) = lost()
        override fun onBindingDied(name: ComponentName) = lost()
        override fun onNullBinding(name: ComponentName) = lost()
    }

    private val rebind = Runnable { bind() }

    private fun lost() {
        tool = null
        unbind()
        if (!closed) main.postDelayed(rebind, 500)
    }

    override fun connect() {
        clients++
        closed = false
        bind()
    }

    private fun bind() {
        if (bound) return
        bound = context.bindService(Intent(context, ToolService::class.java), connection, Context.BIND_AUTO_CREATE)
    }

    private fun unbind() {
        if (bound) context.unbindService(connection)
        bound = false
    }

    override fun close() {
        if (--clients > 0) return
        closed = true
        main.removeCallbacks(rebind)
        tool?.let { t ->
            Thread {
                try {
                    t.listen(null)
                } catch (ignored: RemoteException) {
                }
            }.start()
        }
        tool = null
        state.value = Job()
        unbind()
    }

    /** A call that only reads is made again if the process went while it was answering. */
    private suspend fun <T> read(what: (ITool) -> T): T? = call(what) ?: run {
        delay(1000)
        call(what)
    }

    /** Waits a moment for the binding, then calls off the main thread. null: the service is not there. */
    private suspend fun <T> call(what: (ITool) -> T): T? {
        for (i in 0 until 50) {
            if (tool != null) break
            delay(100)
        }
        val t = tool ?: return null
        return withContext(Dispatchers.IO) {
            try {
                what(t)
            } catch (e: RemoteException) {
                Log.w(TAG, "tool: the call did not get through: ${e.javaClass.simpleName}")
                null
            }
        }
    }

    private val stopped = Problem("failed", "Purplish's downloader stopped. Try again.")

    /** For the calls that return an error or null. */
    private suspend fun problem(what: (ITool) -> String?): Problem? {
        val answer = call { Result(what(it)) } ?: return stopped
        // The job may have changed with no word to the listener yet.
        call { it.job() }?.let { state.value = Job.of(it) }
        return Problem.of(answer.error)
    }

    private class Result(val error: String?)

    override suspend fun list(): Catalog? = read { it.list() }?.let(Catalog::of)

    private fun open(uri: Uri): ParcelFileDescriptor? = try {
        context.contentResolver.openFileDescriptor(uri, "r")
    } catch (e: IOException) {
        null
    } catch (e: SecurityException) {
        null
    }

    private fun sizeOf(uri: Uri): Long {
        try {
            context.contentResolver.query(uri, arrayOf(OpenableColumns.SIZE), null, null, null)?.use { c ->
                if (c.moveToFirst() && !c.isNull(0)) return c.getLong(0)
            }
        } catch (ignored: RuntimeException) {   // a provider's own trouble
        }
        return -1
    }

    private val unreadable = Problem("failed", "The file cannot be opened. Pick it again.")

    override suspend fun identify(uri: Uri): Identify {
        val file = withContext(Dispatchers.IO) { open(uri) } ?: return Identify(problem = unreadable)
        return file.use { f -> read { it.identify(f) }?.let(Identify::of) ?: Identify(problem = stopped) }
    }

    override suspend fun startFile(uri: Uri): Problem? {
        val file = withContext(Dispatchers.IO) { open(uri) } ?: return unreadable
        val size = withContext(Dispatchers.IO) { sizeOf(uri) }
        // Kept, so that the job can go on after the service was killed or the phone restarted.
        val resolver = context.contentResolver
        val had = resolver.persistedUriPermissions.any { it.uri == uri }
        val held = had || try {
            resolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION)
            true
        } catch (e: SecurityException) {
            false   // a provider that lends the file for now only
        }
        val problem = file.use { f -> problem { it.startFile(f, if (held) uri.toString() else null, size) } }
        // One job at a time: the file of an earlier one is not needed once another has started.
        if (problem == null) resolver.persistedUriPermissions.filter { it.uri != uri }.forEach { release(it.uri) }
        else if (held && !had) release(uri)
        return problem
    }

    private fun release(uri: Uri) = try {
        context.contentResolver.releasePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION)
    } catch (ignored: SecurityException) {
    }

    override suspend fun startDownload(device: String, keepIpsw: Boolean): Problem? {
        val url = localUrl
        if (url != null && url.isEmpty())
            return Problem("failed", "This debug build downloads only from the address given as --es url.")
        return problem { it.startDownload(device, url, keepIpsw) }
    }

    override suspend fun setWifiOnly(wifiOnly: Boolean) {
        call { it.setWifiOnly(wifiOnly) }
    }

    override suspend fun cancel() {
        call { it.cancel() }
    }

    override suspend fun resume(): Problem? = problem { it.resume() }

    override suspend fun dismiss() {
        call { it.dismiss() }
        call { it.job() }?.let { state.value = Job.of(it) }
    }

    override suspend fun eraseUserData(device: String): Problem? = problem { it.eraseUserData(device) }
    override suspend fun deleteIos(device: String): Problem? = problem { it.deleteIos(device) }
    override suspend fun deletePrecompiled(device: String): Problem? = problem { it.deletePrecompiled(device) }
    override suspend fun jailbreak(device: String): Problem? = problem { it.jailbreak(device) }
    override suspend fun jailbreakProgress(): Float = call { it.jailbreakProgress() } ?: 0f
    override suspend fun safeMode(device: String): Problem? = problem { it.safeMode(device) }
    override suspend fun deleteIpsw(device: String): Problem? = problem { it.deleteIpsw(device) }

    override suspend fun files(device: String, words: List<String>, out: String) {
        call { it.files(device, words.toTypedArray(), out) }
    }

    private companion object {
        const val TAG = "purplish-ui"
    }
}
