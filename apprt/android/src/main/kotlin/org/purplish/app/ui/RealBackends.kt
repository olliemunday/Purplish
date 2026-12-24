package org.purplish.app.ui

import android.app.Application
import android.net.Uri
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow

/** The app as it ships: the two services. */
private var core: RealCore? = null   // one client for the whole process, see RealCore

fun realBackends(app: Application) = Backends(core ?: RealCore(app.applicationContext).also { core = it }, NoTool())

/** Until ToolService answers ITool (T72): nothing can be listed or built. */
class NoTool : Tool {
    private val none = MutableStateFlow(Job())
    override val job: StateFlow<Job> = none
    private val missing = Problem("failed", "This build cannot get an iOS yet.")
    override fun connect() {}
    override fun close() {}
    override suspend fun list(): Catalog? = null
    override suspend fun identify(uri: Uri) = Identify(problem = missing)
    override suspend fun startFile(uri: Uri): Problem = missing
    override suspend fun startDownload(device: String, keepIpsw: Boolean): Problem = missing
    override suspend fun setWifiOnly(wifiOnly: Boolean) {}
    override suspend fun cancel() {}
    override suspend fun resume(): Problem = missing
    override suspend fun dismiss() {}
    override suspend fun eraseUserData(device: String): Problem = missing
    override suspend fun deleteIos(device: String): Problem = missing
    override suspend fun deleteIpsw(device: String): Problem = missing
}
