package org.purplish.app.ui

import androidx.compose.foundation.layout.padding
import androidx.compose.material3.MaterialTheme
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
    if (ios == null) {
        LaunchedEffect(Unit) { model.refresh() }   // iOS may have written since the sizes were taken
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
                Line("iOS", end = { Note(size(ios.packageBytes - ios.userBytes)) })
                Divide()
                Line("Your data", "Apps, files and settings", end = { Note(size(ios.userBytes)) })
                Divide()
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
    when (asking) {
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
