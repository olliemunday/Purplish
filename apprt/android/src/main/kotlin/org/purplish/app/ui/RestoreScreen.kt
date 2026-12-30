package org.purplish.app.ui

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.displayCutout
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.navigationBars
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.union
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.SideEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.semantics.ProgressBarRangeInfo
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.progressBarRangeInfo
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import org.purplish.app.stage.Phones
import org.purplish.app.stage.Stage

/**
 * iOS is being put on the phone (StageMode.restore in ui/Sources/Phone3D.swift): it floats in the middle with the Apple logo
 * and the bar on its screen, and a finger can turn it. Under it is what a real one leaves to the computer: what goes on, and
 * a way to stop. It goes on without this screen.
 */
@Composable
fun RestoreScreen(model: AppModel, view: StageView, ios: Ios) {
    val job = model.job
    val kind = Phones.of(ios.board) ?: return
    val full = model.restoreFull.isNotEmpty()
    var stopping by rememberSaveable { mutableStateOf(false) }
    val body = rememberRoom().restore(kind.spec)
    val art = model.artOf(ios, model.restoreProgress)
    Lean(view.stage)
    DisposableEffect(view) {
        view.stage.light(false)
        onDispose(view::release)
    }
    SideEffect {
        view.stage.art(art)
        view.stage.simulateLcd(model.lcd)
        view.show(Stage.Mode.RESTORE, Stage.Place(kind.spec, model.lookOf(kind).model, body))
    }
    Box(Modifier.fillMaxSize()) {
        Box(Modifier.fillMaxSize().semantics {
            contentDescription = "Restoring iOS ${ios.version} on ${ios.name}"
            progressBarRangeInfo = ProgressBarRangeInfo(model.restoreProgress, 0f..1f)
        })
        Awaited(view)
        if (!full) Column(Modifier.align(Alignment.BottomCenter).fillMaxWidth()
            .windowInsetsPadding(WindowInsets.displayCutout.union(WindowInsets.navigationBars)).padding(horizontal = 24.dp)
            .height(StageRoom.RESTORE_FOOT.dp), Arrangement.Bottom, Alignment.CenterHorizontally) {
            Text(listOf(jobWords(job), timeLeft(job)).filter { it.isNotEmpty() }.joinToString(" · "),
                color = Color.White.copy(alpha = 0.6f), style = MaterialTheme.typography.bodySmall, textAlign = TextAlign.Center,
                maxLines = 2)
            Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                if (job.state == Job.WAITING_WIFI) TextButton({ model.setWifiOnly(false) }) { Text("Use Mobile Data") }
                if (job.state == Job.PAUSED) TextButton(model::resumeJob) { Text("Resume") }
                TextButton({ stopping = true }) { Text("Cancel", color = Color.White.copy(alpha = 0.8f)) }
            }
        }
    }
    if (stopping && !full) StopJob(model) { stopping = false }
}
