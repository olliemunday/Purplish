package org.purplish.app.ui

import android.app.ActivityManager
import android.app.ApplicationExitInfo
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.ServiceConnection
import android.net.Uri
import android.os.Bundle
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.RemoteException
import android.util.Log
import android.view.Surface
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.withContext
import org.purplish.app.CoreService
import org.purplish.app.ICore
import org.purplish.app.ICoreListener
import java.io.IOException

/**
 * The binding to CoreService. A core process runs one iOS once, so its death is ordinary: this unbinds, binds again,
 * which makes a new process, and hands it the listener and whether the app is in front. The old Surface still counts
 * as connected to the dead process, so it is not handed on: [deaths] makes the screen build a new one.
 *
 * CoreService does not know who calls it, so the whole UI process has one of these, and it counts its users: an old
 * activity that stops or goes must not take away what a new one has set up.
 */
class RealCore(private val context: Context) : Core {
    private val state = MutableStateFlow<Status?>(null)
    override val status: StateFlow<Status?> = state
    private val main = Handler(Looper.getMainLooper())
    @Volatile private var core: ICore? = null
    private var bound = false
    private var closed = false
    private var surface: Surface? = null
    private var clients = 0
    private var locationAllowed = false
    private var options = emptyMap<String, String>()
    private var front = 0   // activities that are started
    override val deaths = MutableStateFlow(0)

    private val listener = object : ICoreListener.Stub() {
        override fun changed(status: String) {
            main.post { if (core != null) state.value = Status.of(status) }
        }
    }

    private val connection = object : ServiceConnection {
        override fun onServiceConnected(name: ComponentName, binder: IBinder) {
            val c = ICore.Stub.asInterface(binder)
            core = c
            call {
                it.listen(listener)
                it.setSurface(surface)
                it.setActive(front > 0)
                it.setLocationAllowed(locationAllowed)
                send(it)
                state.value = Status.of(it.status())
            }
        }

        override fun onServiceDisconnected(name: ComponentName) = lost()
        override fun onBindingDied(name: ComponentName) = lost()
        override fun onNullBinding(name: ComponentName) = lost()
    }

    private val rebind = Runnable { bind() }

    private fun lost() {
        core = null
        surface = null
        state.value = null
        deaths.value++
        unbind()
        if (!closed) main.postDelayed(rebind, 300)
    }

    override fun connect() {
        clients++
        closed = false
        bind()
    }

    private fun bind() {
        if (bound) return
        bound = context.bindService(Intent(context, CoreService::class.java), connection, CoreService.BIND_FLAGS)
    }

    private fun unbind() {
        if (bound) context.unbindService(connection)
        bound = false
    }

    override fun close() {
        if (--clients > 0) return
        closed = true
        main.removeCallbacks(rebind)
        core = null
        surface = null
        state.value = null   // the next user must not take this for how things are
        unbind()
    }

    private inline fun <T> call(what: (ICore) -> T): T? {
        val c = core ?: return null
        return try {
            what(c)
        } catch (e: RemoteException) {
            Log.w(TAG, "core: the call did not get through: ${e.javaClass.simpleName}")
            null
        }
    }

    override suspend fun files(words: List<String>, out: String) {
        withContext(Dispatchers.IO) { call { it.files(words.toTypedArray(), out) } }
    }

    override suspend fun start(fw: String, how: Map<String, String>): Boolean {
        // A process that just died is bound again within moments.
        for (i in 0 until 50) {
            if (core != null) break
            kotlinx.coroutines.delay(100)
        }
        val options = Bundle().apply { putString("fw", fw.replace(':', '-')); how.forEach { (n, v) -> putString(n, v) } }
        if (call { it.start(options) } != true) return false
        call { state.value = Status.of(it.status()) }
        return true
    }

    override fun setSurface(surface: Surface) {
        this.surface = surface
        call { it.setSurface(surface) }
    }

    override fun dropSurface(surface: Surface) {
        if (this.surface !== surface) return
        this.surface = null
        call { it.setSurface(null) }   // synchronous: nothing draws into it once this returns
    }

    override fun touches(ids: LongArray, phases: IntArray, xy: IntArray) {
        call { it.touches(ids, phases, xy) }
    }

    override fun button(button: Int, down: Boolean) {
        call { it.button(button, down) }
    }

    override fun setLocationAllowed(allowed: Boolean) {
        locationAllowed = allowed
        call { it.setLocationAllowed(allowed) }
    }

    // "--on-reboot exit": the core ends with status 3 when iOS restarts, and Android keeps what its processes ended with.
    override fun restarted(pid: Int): Boolean = context.getSystemService(ActivityManager::class.java)
        .getHistoricalProcessExitReasons(context.packageName, pid, 1)
        .any { it.reason == ApplicationExitInfo.REASON_EXIT_SELF && it.status == 3 }

    private fun send(core: ICore) = core.setOptions(Bundle().apply { options.forEach { (n, v) -> putString(n, v) } })

    override fun setOptions(options: Map<String, String>) {
        this.options = this.options + options
        call { send(it) }
    }

    override fun setActive(active: Boolean) {
        front = (front + if (active) 1 else -1).coerceAtLeast(0)
        call { it.setActive(front > 0) }
    }

    override suspend fun installApp(uri: Uri, name: String): String? = withContext(Dispatchers.IO) {
        try {
            val file = context.contentResolver.openFileDescriptor(uri, "r") ?: return@withContext "The file cannot be opened."
            file.use { f ->
                val c = core ?: return@withContext "iOS is not running."
                c.installApp(f, name)
            }
        } catch (e: IOException) {
            "The file cannot be opened."
        } catch (e: SecurityException) {
            "The file cannot be opened."
        } catch (e: RemoteException) {
            "iOS stopped."
        }
    }

    override suspend fun shutDown(force: Boolean): Boolean = call { it.shutDown(force) } ?: false

    private companion object {
        const val TAG = "purplish-ui"
    }
}
