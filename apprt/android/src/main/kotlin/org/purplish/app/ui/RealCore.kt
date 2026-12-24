package org.purplish.app.ui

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
 * The binding to CoreService. A core process runs one iOS once, so its death is ordinary: this binds again at once,
 * which makes a new process, and hands it the listener, the surface and whether the app is in front.
 */
class RealCore(private val context: Context) : Core {
    private val state = MutableStateFlow<Status?>(null)
    override val status: StateFlow<Status?> = state
    private val main = Handler(Looper.getMainLooper())
    @Volatile private var core: ICore? = null
    private var bound = false
    private var closed = false
    private var surface: Surface? = null
    private var active = false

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
                it.setActive(active)
                state.value = Status.of(it.status())
            }
        }

        override fun onServiceDisconnected(name: ComponentName) = lost()
        override fun onBindingDied(name: ComponentName) = lost()
        override fun onNullBinding(name: ComponentName) = lost()
    }

    private val rebind = Runnable { connect() }

    private fun lost() {
        core = null
        state.value = null
        unbind()
        if (!closed) main.postDelayed(rebind, 300)
    }

    override fun connect() {
        closed = false
        if (bound) return
        bound = context.bindService(Intent(context, CoreService::class.java), connection, Context.BIND_AUTO_CREATE)
    }

    private fun unbind() {
        if (bound) context.unbindService(connection)
        bound = false
    }

    override fun close() {
        closed = true
        main.removeCallbacks(rebind)
        core = null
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

    override suspend fun start(fw: String): Boolean {
        // A process that just died is bound again within moments.
        for (i in 0 until 50) {
            if (core != null) break
            kotlinx.coroutines.delay(100)
        }
        val options = Bundle().apply { putString("fw", fw.replace(':', '-')) }
        if (call { it.start(options) } != true) return false
        call { state.value = Status.of(it.status()) }
        return true
    }

    override fun setSurface(surface: Surface?) {
        this.surface = surface
        call { it.setSurface(surface) }
    }

    override fun touches(ids: LongArray, phases: IntArray, xy: IntArray) {
        call { it.touches(ids, phases, xy) }
    }

    override fun button(button: Int, down: Boolean) {
        call { it.button(button, down) }
    }

    override fun setActive(active: Boolean) {
        this.active = active
        call { it.setActive(active) }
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
