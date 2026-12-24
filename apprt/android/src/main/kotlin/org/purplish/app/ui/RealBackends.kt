package org.purplish.app.ui

import android.app.Application

// One client of each for the whole process, see RealCore and RealTool.
private var core: RealCore? = null
private var tool: RealTool? = null

/** The app as it ships: the two services. localUrl: see RealTool. */
fun realBackends(app: Application, localUrl: String? = null) = Backends(
    core ?: RealCore(app.applicationContext).also { core = it },
    (tool ?: RealTool(app.applicationContext).also { tool = it }).also { it.localUrl = localUrl })
