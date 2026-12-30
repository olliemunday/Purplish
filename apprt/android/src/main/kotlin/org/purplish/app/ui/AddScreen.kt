package org.purplish.app.ui

import android.net.Uri
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp

/** The server's name in an address, for saying where a download comes from. */
private fun server(url: String): String = Uri.parse(url).host ?: ""

/** One iOS that is not built yet: download it, or use a file. Nothing starts before a button says what it does. */
@Composable
fun AddScreen(model: AppModel, id: String) {
    val pick = rememberPicker(model::picked)
    val catalog = model.catalog
    val ios = catalog?.find(id)
    if (ios == null) {
        Page("Add an iOS", onBack = model::pop) { Note("Reading the list", Modifier.padding(horizontal = 8.dp)) }
        return
    }
    val short = ios.needBytes > catalog.freeBytes
    val have = ios.state == Ios.DOWNLOADED || ios.savedIpswBytes > 0
    val bytes = size(ios.ipswBytes)
    Page("iOS ${ios.version}", onBack = model::pop, subtitle = "${ios.name} · build ${ios.build}",
        bottom = if (!ios.buildable) null else ({
            MainButton(when {
                have -> "Restore iOS ${ios.version}"
                ios.partialBytes > 0 -> "Resume Download"
                else -> "Download $bytes from Apple"
            }, { model.download(id) }, enabled = !short)
        })) {
        if (!ios.buildable) {
            Text(ios.why, Modifier.padding(horizontal = 8.dp), style = MaterialTheme.typography.bodyLarge)
            return@Page
        }
        if (short) Note("Not enough free space: it needs ${size(ios.needBytes)}, and ${size(catalog.freeBytes)} is free.",
            Modifier.padding(start = 16.dp, end = 16.dp, bottom = 16.dp), MaterialTheme.colorScheme.error)
        if (have) Section("Downloaded", "The IPSW file is already here. Building needs ${size(ios.needBytes)} free, " +
            "and ${size(catalog.freeBytes)} is free.") {
            Line("IPSW file", ios.file, end = { Note(size(ios.savedIpswBytes)) })
        } else {
            Section("Download from Apple",
                "Apple's file comes straight from Apple's server, ${server(ios.url)}. Downloading and building need " +
                    "${size(ios.needBytes)} free; ${size(catalog.freeBytes)} is free.") {
                if (ios.partialBytes > 0) {
                    Line("Already downloaded", end = { Note("${size(ios.partialBytes)} of $bytes") })
                    Divide()
                }
                SwitchLine("Only on Wi-Fi", catalog.wifiOnly, { model.setWifiOnly(it); model.refresh() })
                Divide()
                SwitchLine("Keep the IPSW file", model.keepIpsw, model::keep,
                    "Takes another $bytes. Building this iOS again then needs no download.")
            }
            Section("Or use your own file", "The file Apple calls ${ios.file}") {
                Line("Choose IPSW File", onClick = pick, opens = true)
            }
        }
    }
}

/** A picked file: what it is, before it is built. */
@Composable
fun FileScreen(model: AppModel, uri: Uri) {
    val pick = rememberPicker(model::picked)
    val answer by produceState<Identify?>(null, uri) { value = model.tool.identify(uri) }
    val found = answer?.found
    val problem = answer?.problem
    val ios = found?.let { model.catalog?.find(it.device) }
    val name = found?.let { ios?.name ?: deviceName("", it.product) } ?: ""
    val short = found != null && !found.ready && found.needBytes > found.freeBytes
    val go = found != null && !found.ready && !short && model.chosen == uri   // chosen here to restore from it: that is what comes next
    LaunchedEffect(go) {
        if (go) {
            model.chosen = null
            model.buildFile(uri, found?.device ?: "")
        }
    }
    val title = when {
        answer == null -> "Reading the file"
        found != null -> "iOS ${found.version}"
        else -> when (problem?.code) {
            "cannot-tell" -> "Needs a copy first"
            "not-ipsw" -> "Not an IPSW file"
            "unsupported" -> "Not supported"
            "damaged" -> "The file is damaged"
            "busy" -> "One at a time"
            "no-space" -> "Not enough free space"
            "running" -> "That iOS is running"
            else -> "Could not read the file"
        }
    }
    Page(title, onBack = model::pop, subtitle = if (found == null) "" else "$name · build ${found.build}", bottom = {
        Column {
            when {
                answer == null -> OtherButton("Cancel", model::pop)
                found?.ready == true -> MainButton("Power On", { model.home(); model.boot(found.device) })
                found != null -> MainButton("Restore iOS ${found.version}", { model.buildFile(uri, found.device) }, enabled = !short)
                problem?.code == "cannot-tell" -> {
                    MainButton("Continue", { model.buildFile(uri) })
                    Spacer(Modifier.height(8.dp))
                    OtherButton("Choose Another File", pick)
                }
                problem?.code == "busy" -> MainButton("Show Progress", { model.replace("job") })
                else -> MainButton("Choose Another File", pick)
            }
        }
    }) {
        val words = Modifier.padding(horizontal = 8.dp)
        when {
            answer == null -> Column(Modifier.fillMaxWidth().padding(top = 32.dp),
                horizontalAlignment = Alignment.CenterHorizontally) { CircularProgressIndicator() }
            found?.ready == true -> Text("This iOS is already installed.", words,
                style = MaterialTheme.typography.bodyLarge)
            found != null -> {
                Section(footer = "Keep the file until the progress screen says it is ready.") {
                    Line("Space needed", end = { Note(size(found.needBytes)) })
                    Divide()
                    Line("Space free", end = { Note(size(found.freeBytes)) })
                }
                if (short) Note("Free ${size(found.needBytes - found.freeBytes)} and try again.",
                    Modifier.padding(horizontal = 16.dp), MaterialTheme.colorScheme.error)
            }
            else -> Text(problem?.message ?: "", words, style = MaterialTheme.typography.bodyLarge)
        }
    }
}
