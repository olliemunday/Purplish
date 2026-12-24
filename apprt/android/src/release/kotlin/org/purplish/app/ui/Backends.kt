package org.purplish.app.ui

import android.app.Application
import androidx.lifecycle.SavedStateHandle

/** The release build has no stand-ins and reads no extras. */
@Suppress("UNUSED_PARAMETER")
fun createBackends(app: Application, saved: SavedStateHandle): Backends = realBackends(app)
