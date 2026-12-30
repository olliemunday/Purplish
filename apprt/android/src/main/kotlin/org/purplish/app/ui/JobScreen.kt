package org.purplish.app.ui

import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.semantics.LiveRegionMode
import androidx.compose.ui.semantics.liveRegion
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.dp
import kotlin.math.roundToInt

fun stageName(stage: String): String = when (stage) {
    "copy" -> "Copying the file"
    "download" -> "Downloading"
    "verify" -> "Checking the file"
    "unzip" -> "Unpacking"
    "decrypt+extract" -> "Extracting iOS"
    "devicetree" -> "Preparing"
    "overlay" -> "Setting up"
    "finish" -> "Finishing"
    else -> "Working"
}

fun jobWords(job: Job): String = when (job.state) {
    Job.WAITING_WIFI -> "Waiting for Wi-Fi"
    Job.WAITING_NETWORK -> "Waiting for a network"
    Job.PAUSED -> "Paused"
    else -> stageName(job.stage)
}

/** The job in a few words, for a row. */
fun jobLine(job: Job): String =
    jobWords(job) + if (job.state == Job.RUNNING) ", ${(job.fraction * 100).roundToInt()}%" else ""

/** "" when it is not known. */
fun timeLeft(job: Job): String {
    if (job.state != Job.RUNNING || job.total <= 0 || job.speed <= 0 || job.stage != "download" && job.stage != "copy") return ""
    val seconds = (job.total - job.done).coerceAtLeast(0) / job.speed
    return when {
        seconds < 60 -> "under a minute left"
        seconds < 3600 -> "${(seconds + 59) / 60} min left"
        else -> "${seconds / 3600} h ${seconds / 60 % 60} min left"
    }
}

@Composable
fun StopJob(model: AppModel, close: () -> Unit) {
    val job = model.job
    Confirm("Stop adding ${if (job.version.isEmpty()) "iOS" else "iOS ${job.version}"}?",
        if (job.kind == "download") "What was downloaded stays, so it can go on later." else "Nothing is kept of it.",
        "Stop", model::cancelJob, close, no = "Go On")
}

/** "412 MB of 780 MB, 6.2 MB a second, 1 min left": what of it is known. */
@Composable
private fun amounts(job: Job): String {
    if (job.total <= 0 || job.stage == "overlay") return ""
    val parts = mutableListOf("${size(job.done)} of ${size(job.total)}")
    timeLeft(job).takeIf { it.isNotEmpty() }?.let { left ->
        parts += "${size(job.speed)} a second"
        parts += left
    }
    return parts.joinToString(" · ")
}

/** The one job: where it is, and what can be done about it. It goes on without this screen. */
@Composable
fun JobScreen(model: AppModel) {
    val job = model.job
    val ios = model.catalog?.find(job.device)
    var stopping by rememberSaveable { mutableStateOf(false) }
    val what = if (job.version.isEmpty()) "iOS" else "iOS ${job.version}"
    val title = when (job.state) {
        Job.DONE -> "$what is ready"
        Job.FAILED -> "Could not add $what"
        Job.CANCELLED -> "Stopped"
        Job.NONE -> "Nothing to show"
        else -> "Adding $what"
    }
    Page(title, onBack = model::pop, subtitle = ios?.name ?: "", bottom = {
        Column {
            when (job.state) {
                Job.RUNNING, Job.WAITING_NETWORK -> OtherButton("Cancel", { stopping = true })
                Job.WAITING_WIFI -> {
                    MainButton("Use Mobile Data", { model.setWifiOnly(false) })
                    Spacer(Modifier.height(8.dp))
                    OtherButton("Cancel", { stopping = true })
                }
                Job.PAUSED -> {
                    MainButton("Resume", model::resumeJob)
                    Spacer(Modifier.height(8.dp))
                    OtherButton("Cancel", { stopping = true })
                }
                Job.FAILED, Job.CANCELLED -> {
                    MainButton("Try Again", model::resumeJob)
                    Spacer(Modifier.height(8.dp))
                    OtherButton("Dismiss", model::dismissJob)
                }
                Job.DONE -> {
                    MainButton("Power On", {
                        val id = job.device
                        model.dismissJob()
                        model.home()
                        model.boot(id)
                    })
                    Spacer(Modifier.height(8.dp))
                    OtherButton("Done", model::dismissJob)
                }
                else -> MainButton("Back", model::pop)
            }
        }
    }) {
        val words = Modifier.padding(horizontal = 8.dp)
        if (job.active) {
            val percent = (job.fraction * 100).roundToInt()
            Text("$percent%", words, style = MaterialTheme.typography.headlineMedium)
            LinearProgressIndicator(progress = { job.fraction },
                modifier = Modifier.fillMaxWidth().padding(horizontal = 8.dp, vertical = 12.dp),
                gapSize = 0.dp, drawStopIndicator = {})
            val heading = jobWords(job)
            Text(heading, words.semantics { liveRegion = LiveRegionMode.Polite },
                style = MaterialTheme.typography.titleMedium)
            // The tool's sentence, unless it only says the heading again.
            val line = if (job.state == Job.RUNNING) amounts(job)
                       else job.message.takeIf { it.removeSuffix(".") != heading } ?: ""
            if (line.isNotEmpty()) Note(line, words)
            Spacer(Modifier.height(24.dp))
            Note("You can leave this screen or the app. It goes on, and a notification shows where it is.", words)
        } else {
            if (job.message.isNotEmpty()) Text(job.message, words, style = MaterialTheme.typography.bodyLarge)
            if (job.state == Job.DONE && job.message.isEmpty())
                Text("Start it now, or later from the list.", words, style = MaterialTheme.typography.bodyLarge)
            if (job.detail.isNotEmpty() && job.detail != job.message) SelectionContainer {
                Note(job.detail, words.padding(top = 16.dp))
            }
        }
    }
    if (stopping) StopJob(model) { stopping = false }
}
