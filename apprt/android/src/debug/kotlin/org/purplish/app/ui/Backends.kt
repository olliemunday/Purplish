package org.purplish.app.ui

import android.app.Application
import androidx.lifecycle.SavedStateHandle

/**
 * Debug builds: with the extra "fake" every screen and every error can be opened with no guest and no firmware:
 *
 *     adb shell am start -S -n org.purplish.app/.ui.AppActivity --es fake <scenario> [--es open '<routes>']
 *         [--es boot <id>] [--es file <answer>] [--ez welcome true]
 *
 * scenario: what the stand-in services hold (FakeTool, FakeCore). open: routes on top of the list, "," between them
 * (add:ios6.1.4:n41ap, file:fake, job, manage:ios6.1.4:n41ap). boot: start that iOS, as a tap on Start does.
 * file: what identify answers: ok, ready, not-ipsw, damaged, unsupported, cannot-tell, busy, no-space.
 * Without "fake" the app is the real one. A download then comes only from --es url (a server on this computer, through
 * adb reverse): never from Apple.
 */
fun createBackends(app: Application, saved: SavedStateHandle): Backends {
    val open = saved.get<String>("open")?.split(',')?.filter { it.isNotEmpty() } ?: emptyList()
    val boot = saved.get<String>("boot") ?: ""
    // Never the device's own address from a debug build: a download comes from --es url or not at all.
    val scenario = saved.get<String>("fake") ?: return realBackends(app, saved.get<String>("url") ?: "").let {
        // With nothing to stand in: the same extras go to the real services.
        Backends(it.core, it.tool, open, boot, skipWelcome = open.isNotEmpty() || boot.isNotEmpty())
    }
    val tool = FakeTool(scenario, saved.get<String>("file") ?: "ok")
    return Backends(FakeCore(scenario, tool), tool, open, boot, skipWelcome = saved.get<Boolean>("welcome") != true)
}
