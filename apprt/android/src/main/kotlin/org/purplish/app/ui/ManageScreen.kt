package org.purplish.app.ui

import androidx.compose.foundation.layout.padding
import androidx.compose.material3.MaterialTheme
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.remember
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.text.TextRange
import androidx.compose.ui.text.input.TextFieldValue
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp

/** One iOS on the phone: what it takes, and erasing and deleting. */
@Composable
fun ManageScreen(model: AppModel, id: String) {
    val catalog = model.catalog
    val ios = catalog?.find(id)
    var asking by rememberSaveable { mutableStateOf("") }
    LaunchedEffect(Unit) { model.refresh() }   // iOS may have written since the sizes were taken
    if (ios == null) {
    Page("iOS", onBack = model::pop) { Note("Reading the list", Modifier.padding(horizontal = 8.dp)) }
        return
    }
    val running = ios.state == Ios.RUNNING || model.runningId == id
    val inJob = model.job.active && model.job.device == id
    val built = ios.built || running
    Page(ios.name, onBack = model::pop, subtitle = "iOS ${ios.version}, build ${ios.build}",
        bottom = when {
            inJob -> ({ MainButton("Show Progress", { model.push("job") }) })
            running -> null
            built -> ({ MainButton("Power On", { model.boot(id) }) })
            ios.state == Ios.PARTIAL || ios.state == Ios.DOWNLOADED || ios.partialBytes > 0 ->
                ({ MainButton(if (ios.state == Ios.DOWNLOADED) "Restore iOS ${ios.version}" else "Resume Restore", { model.restore(ios) }) })
            !ios.onPhone && ios.buildable -> ({ MainButton("Restore iOS ${ios.version}", { model.restore(ios) }) })
            else -> null
        }) {
        if (ios.state == Ios.BROKEN) Note("This copy is damaged and cannot start. Delete it, then add it again.",
            Modifier.padding(start = 16.dp, end = 16.dp, bottom = 16.dp), MaterialTheme.colorScheme.error)
        Section("Storage", "${size(catalog.freeBytes)} free") {
            if (ios.packageBytes > 0) {
                Line("iOS", end = { Note(size(ios.packageBytes - ios.userBytes - ios.precompiledBytes)) })
                Divide()
                Line("Your data", "Apps, files and settings", end = { Note(size(ios.userBytes)) })
                Divide()
                if (ios.precompiledBytes > 0) {
                    Line("Precompiled code", "Kept so iOS starts faster", end = { Note(size(ios.precompiledBytes)) })
                    Divide()
                }
            }
            if (ios.savedIpswBytes > 0) {
                Line("IPSW file", end = { Note(size(ios.savedIpswBytes)) })
                Divide()
            }
            if (ios.partialBytes > 0) {
                Line("Unfinished download", end = { Note(size(ios.partialBytes)) })
                Divide()
            }
            Line("Total", end = { Note(size(ios.totalBytes)) })
        }

        if (built && !inJob) Section {
            Line("Files", "Look at, add and change the files in this iOS", onClick = { model.push("files:$id /") }, opens = true)
        }

        if (built && ios.board == "n51ap") Section(footer = "Home reads a finger while iOS waits for one, to add it or to unlock. " +
            "Off: it is a finger iOS does not know.") {
            SwitchLine("Enrolled Finger", model.fingerKnown, { model.fingerKnown(it) })
        }

        if (built && !inJob) Section(footer = "Keeps this iOS's translated system code after the first start, so later starts use " +
            "less CPU. It is made again after each Purplish update. Used from the next start of iOS.") {
            SwitchLine("Precompiled System Code", model.precompiles(id), { model.precompile(id, it) })
            if (ios.precompiledBytes > 0 && !running) {
                Divide()
                Line("Delete Precompiled Code", onClick = { asking = "precompiled" }, titleColor = MaterialTheme.colorScheme.error)
            }
        }

        if (built && !inJob) Jailbreak(model, ios, running) { asking = it }

        val canErase = (ios.userData || running) && !inJob
        val canDelete = (ios.packageBytes > 0 || ios.state == Ios.BROKEN || ios.partialBytes > 0) && !inJob
        val canIpsw = (ios.savedIpswBytes > 0 || ios.partialBytes > 0) && !inJob
        if (canErase || canDelete || canIpsw) Section {
            var rows = 0
            val red = MaterialTheme.colorScheme.error
            if (canErase) {
                rows++
                Line("Reset Device", "Deletes your settings, apps and data. iOS stays", onClick = { asking = "erase" }, titleColor = red)
            }
            if (canIpsw) {
                if (rows++ > 0) Divide()
                Line(if (ios.savedIpswBytes > 0) "Delete IPSW File" else "Delete Unfinished Download",
                    onClick = { asking = "ipsw" }, titleColor = red)
            }
            if (canDelete) {
                if (rows > 0) Divide()
                Line("Erase Device", "Deletes iOS itself. It can be restored again", onClick = { asking = "delete" }, titleColor = red)
            }
        }
    }
    val no = { asking = "" }
    val off = if (running) "iOS turns off. " else ""
    val app = jailbreakApp(ios)
    when (asking) {
        "precompiled" -> Confirm("Delete Precompiled Code?", "It is made again the next time this iOS starts" +
            (if (model.precompiles(id)) "." else " with it on."), "Delete", { model.deletePrecompiled(id) }, no)
        "jailbreak" -> Confirm("Jailbreak ${ios.kind}?", "Purplish downloads ${if (app == "Cydia") "Cydia (8 MB)" else "AppTapp Installer (137 KB)"} " +
            "and installs it in iOS ${ios.version}." + (if (running) " iOS restarts to finish." else ""), "Jailbreak",
            { model.jailbreak(id) }, no, destructive = false)
        "safe" -> Confirm("Restart in Safe Mode?", (if (running) "iOS ${ios.version} restarts" else "iOS ${ios.version} starts") +
            " once with no tweaks, as after a tweak has crashed it. Open Cydia and remove the tweak that broke things, then tap " +
            "Exit Safe Mode in the status bar, or restart iOS.", if (running) "Restart" else "Start", { model.safeMode(id) }, no, destructive = false)
        "ssh" -> SshPort(model.sshPort(id), no) { model.sshPort(id, it) }
        "erase" -> Confirm("Reset Device?", off + "Everything you added to iOS ${ios.version} on ${ios.name} is deleted: " +
            "apps, files, photos and settings. iOS itself stays. This cannot be undone.", "Reset",
            { model.eraseUserData(id) }, no)
        "delete" -> Confirm("Erase Device?", off + "iOS ${ios.version} for ${ios.name} and everything in it is " +
            "deleted, ${size(ios.packageBytes + ios.partialBytes)}. This cannot be undone." +
            if (ios.savedIpswBytes > 0) " The IPSW file stays." else "", "Erase", { model.deleteIos(id) }, no)
        "ipsw" -> if (ios.savedIpswBytes > 0) Confirm("Delete the IPSW file?", "This frees ${size(ios.savedIpswBytes)}. " +
            "To build this iOS again you would need the file again.", "Delete", { model.deleteIpsw(id) }, no)
        else Confirm("Delete the unfinished download?", "This frees ${size(ios.partialBytes)}. Downloading would " +
            "start from the beginning.", "Delete", { model.deleteIpsw(id) }, no)
    }
}

/** iPhone OS 1.x gets AppTapp Installer, which has no tweaks and so no Safe Mode; the others Cydia. */
private fun jailbreakApp(ios: Ios) = if (ios.version.startsWith("1.")) "Installer" else "Cydia"
private val Ios.kind: String get() = listOf("iPhone", "iPod", "iPad").firstOrNull { name.startsWith(it) } ?: name

/** As the iPhone app's page (DeviceOptionsSection in Pages.swift). There is no kernel to patch: Cydia's files are put into
 *  iOS's data, so Reset Device takes them away again. */
@Composable
private fun Jailbreak(model: AppModel, ios: Ios, running: Boolean, ask: (String) -> Unit) {
    val app = jailbreakApp(ios)
    val coming = model.jailbreaking == ios.id
    val error = model.jailbreakError?.takeIf { it.first == ios.id }?.second ?: ios.jailbreakError.ifEmpty { null }?.let {
        "$app could not be installed: $it" }
    val done = ios.jailbreak == Ios.INSTALLED
    Section("Jailbreak", "With OpenSSH installed: ssh -p ${model.sshPort(ios.id)} root@ and this device's address. A new port is used " +
        "from the next start of iOS. Change iOS's root password first: everyone knows the usual one.") {
        Line(if (error != null) "Try Jailbreak Again" else if (done) "Jailbroken" else "Jailbreak ${ios.kind}", when {
            coming -> "Downloading $app: ${(model.jailbreakProgress * 100).toInt()}%"
            ios.jailbreak == Ios.QUEUED -> "$app is installed when iOS ${ios.version} starts"
            error != null -> error
            done -> "$app is on the Home screen"
            else -> "Puts $app in this iOS"
        }, onClick = if (done || model.jailbreaking.isNotEmpty() || ios.jailbreak == Ios.QUEUED) null else ({ ask("jailbreak") }),
            secondColor = if (error != null && !coming) MaterialTheme.colorScheme.error else Color.Unspecified)
        if (done && app == "Cydia") {
            Divide()
            Line(if (running) "Restart in Safe Mode" else "Start in Safe Mode",
                if (ios.safeModeQueued) "No tweaks the next time iOS ${ios.version} starts" else "Once, with no tweaks",
                onClick = if (ios.safeModeQueued) null else ({ ask("safe") }))
        }
        Divide()
        Line("SSH Port", onClick = { ask("ssh") }, end = { Note("${model.sshPort(ios.id)}") })
    }
}

@Composable
private fun SshPort(now: Int, onNo: () -> Unit, onYes: (Int) -> Unit) {
    var text by remember { mutableStateOf(TextFieldValue("$now", TextRange(0, "$now".length))) }   // typing replaces it
    val focus = remember { FocusRequester() }
    LaunchedEffect(Unit) { focus.requestFocus() }
    // Below 1024 only the system may listen on Android.
    val port = text.text.toIntOrNull()?.takeIf { it in 1024..65535 }
    AlertDialog(onDismissRequest = onNo, title = { Text("SSH Port") },
        text = {
            OutlinedTextField(text, { t -> if (t.text.length <= 5 && t.text.all(Char::isDigit)) text = t },
                Modifier.focusRequester(focus), singleLine = true, isError = port == null,
                supportingText = { Text("1024 to 65535") }, keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number))
        },
        confirmButton = { TextButton({ port?.let(onYes); onNo() }, enabled = port != null) { Text("OK") } },
        dismissButton = { TextButton(onNo) { Text("Cancel") } })
}
