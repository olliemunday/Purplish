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
 * Without "fake" the app is the real one.
 */
fun createBackends(app: Application, saved: SavedStateHandle): Backends {
    val scenario = saved.get<String>("fake") ?: return realBackends(app)
    val tool = FakeTool(scenario, saved.get<String>("file") ?: "ok")
    return Backends(FakeCore(scenario, tool), tool,
        open = saved.get<String>("open")?.split(',')?.filter { it.isNotEmpty() } ?: emptyList(),
        autoBoot = saved.get<String>("boot") ?: "",
        skipWelcome = saved.get<Boolean>("welcome") != true)
}
