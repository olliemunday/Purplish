package org.purplish.app.ui

import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.KeyboardArrowDown
import androidx.compose.material.icons.filled.KeyboardArrowUp
import androidx.compose.material3.Button
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.Icon
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.semantics.stateDescription
import androidx.compose.ui.unit.dp

/** A function that opens the system's picker; what is picked is read where it is, never copied for this. */
@Composable
fun rememberPicker(onPicked: (android.net.Uri) -> Unit): () -> Unit {
    val launcher = rememberLauncherForActivityResult(ActivityResultContracts.OpenDocument()) { it?.let(onPicked) }
    return { launcher.launch(arrayOf("*/*")) }   // an IPSW or IPA has no type of its own
}

@Composable
fun ListScreen(model: AppModel, onBack: (() -> Unit)? = null) {
    val pick = rememberPicker(model::picked)
    val catalog = model.catalog
    // Once there is something to start, adding is the second thing this screen is for.
    val first = catalog == null || catalog.devices.none { it.onPhone }
    Page(if (onBack == null) "Purplish" else "All iOS Versions", onBack, bottom = {
        if (first) MainButton("Add from IPSW File", pick) else OtherButton("Add from IPSW File", pick)
    }) {
        if (catalog == null) {
            Note(if (model.listFailed) "The list of iOS versions cannot be read. Restart Purplish."
                 else "Reading the list", Modifier.padding(horizontal = 8.dp))
            return@Page
        }
        val job = model.job
        val mine = catalog.devices.filter { it.onPhone || (job.active && it.id == job.device) }.sortedBy {
            when (it.state) { Ios.RUNNING -> 0; Ios.READY -> 1; Ios.DOWNLOADING, Ios.BUILDING -> 2; else -> 3 }
        }
        val running = model.runningId
        // A job with no row of its own (the file is not recognised yet), or one that has something to say.
        if ((job.active && mine.none { it.id == job.device }) || job.state == Job.FAILED) JobBanner(model)

        if (mine.isNotEmpty()) Section("Installed") {
            mine.forEachIndexed { i, ios ->
                if (i > 0) Divide()
                Installed(model, ios, running)
            }
        } else if (!job.active) {
            Note("No iOS yet. Choose a version below to download it, or add an IPSW file you already have.", Modifier.padding(start = 8.dp, end = 8.dp, bottom = 24.dp))
        }

        if (onBack == null) Section {
            Line("Settings", onClick = { model.push("settings") }, opens = true)
        }

        val shown = mine.map { it.id }.toSet()
        val others = catalog.devices.filter { it.id !in shown }.sortedWith(byVersion).groupBy { it.name }
            .toList().sortedBy { (name, _) -> catalog.devices.indexOfFirst { it.name == name } }
        if (others.isNotEmpty()) {
            Section("Add an iOS", "${size(catalog.freeBytes)} free") {
                var open by rememberSaveable { mutableStateOf("") }
                others.forEachIndexed { i, (name, versions) ->
                    if (i > 0) Divide()
                    val expanded = open == name
                    Line(name, "iOS " + versions.joinToString { it.version },
                        Modifier.semantics { stateDescription = if (expanded) "Expanded" else "Collapsed" },
                        onClick = { open = if (expanded) "" else name }, endStays = true,
                        end = { Icon(if (expanded) Icons.Filled.KeyboardArrowUp else Icons.Filled.KeyboardArrowDown, null,
                            tint = MaterialTheme.colorScheme.outline) })
                    if (expanded) versions.forEach { ios ->
                        Divide()
                        Line("iOS ${ios.version}",
                            if (!ios.buildable) ios.why else "${size(ios.ipswBytes)} download",
                            Modifier.padding(start = 16.dp),
                            onClick = if (ios.buildable) ({ model.push("add:${ios.id}") }) else null,
                            titleColor = if (ios.buildable) MaterialTheme.colorScheme.onSurface
                                         else MaterialTheme.colorScheme.onSurfaceVariant,
                            opens = ios.buildable)
                    }
                }
            }
        } else Note("${size(catalog.freeBytes)} free", Modifier.padding(horizontal = 16.dp))
    }
}

@Composable
private fun Installed(model: AppModel, ios: Ios, running: String) {
    val job = model.job
    val inJob = job.active && job.device == ios.id
    val manage = { model.push("manage:${ios.id}") }
    val small = Modifier.heightIn(min = 40.dp)
    when {
        inJob -> Line(ios.name, "iOS ${ios.version} · ${jobLine(job)}", onClick = { model.push("job") },
            clickLabel = "Show progress", opens = true,
            extra = { LinearProgressIndicator(progress = { job.fraction },
                modifier = Modifier.fillMaxWidth().padding(top = 8.dp), gapSize = 0.dp, drawStopIndicator = {}) })
        ios.state == Ios.RUNNING || ios.id == running -> Line(ios.name, "iOS ${ios.version} · Running",
            onClick = manage, clickLabel = "Manage",
            end = { Button({ model.boot(ios.id) }, small) { Text("Show") } })
        ios.state == Ios.READY -> Line(ios.name, "iOS ${ios.version} · ${size(ios.totalBytes)}", onClick = manage,
            clickLabel = "Manage", end = { Button({ model.boot(ios.id) }, small) { Text("Start") } })
        ios.state == Ios.BROKEN -> Line(ios.name, "iOS ${ios.version} · Damaged. Delete it and add it again.",
            onClick = manage, clickLabel = "Manage", opens = true, secondColor = MaterialTheme.colorScheme.error)
        ios.state == Ios.DOWNLOADED -> Line(ios.name, "iOS ${ios.version} · Downloaded, not built", onClick = manage,
            clickLabel = "Manage", end = { FilledTonalButton({ model.download(ios.id) }, small) { Text("Build") } })
        ios.state == Ios.PARTIAL || ios.partialBytes > 0 -> Line(ios.name,
            "iOS ${ios.version} · ${size(ios.partialBytes)} of ${size(ios.ipswBytes)} downloaded", onClick = manage,
            clickLabel = "Manage", end = { FilledTonalButton({ model.download(ios.id) }, small) { Text("Resume") } })
        else -> Line(ios.name, "iOS ${ios.version} · ${size(ios.totalBytes)}", onClick = manage, opens = true)
    }
}

@Composable
private fun JobBanner(model: AppModel) {
    val job = model.job
    val what = if (job.version.isEmpty()) "iOS" else "iOS ${job.version}"
    Section {
        Line(if (job.state == Job.FAILED) "Could not add $what" else "Adding $what",
            if (job.state == Job.FAILED) job.message else jobLine(job),
            onClick = { model.push("job") }, clickLabel = "Show progress", opens = true,
            titleColor = if (job.state == Job.FAILED) MaterialTheme.colorScheme.error
                         else MaterialTheme.colorScheme.onSurface,
            extra = if (job.active) ({
                LinearProgressIndicator(progress = { job.fraction },
                    modifier = Modifier.fillMaxWidth().padding(top = 8.dp), gapSize = 0.dp, drawStopIndicator = {})
            }) else null)
    }
}

/** 6.1.3 before 6.1.4 before 10.3.3: the tool lists them in the order they were brought up. */
val byVersion = Comparator<Ios> { a, b ->
    val x = a.version.split('.').map { it.toIntOrNull() ?: 0 }
    val y = b.version.split('.').map { it.toIntOrNull() ?: 0 }
    (0 until maxOf(x.size, y.size)).map { x.getOrElse(it) { 0 }.compareTo(y.getOrElse(it) { 0 }) }
        .firstOrNull { it != 0 } ?: 0
}
