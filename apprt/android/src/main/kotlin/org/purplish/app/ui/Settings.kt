package org.purplish.app.ui

import android.content.Context
import android.content.Intent
import android.net.Uri
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.selection.selectable
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.RadioButton
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.unit.dp
import androidx.core.content.FileProvider
import java.io.File

/** ui/Sources/Pages.swift for Android. page: "" is the first one; "notice:<name>" and "text:<file>" are below About. */
@Composable
fun SettingsScreen(model: AppModel, page: String) = when (page.substringBefore(':')) {
    "graphics" -> Graphics(model)
    "interface" -> Interface(model)
    "storage" -> Storage(model)
    "about" -> About(model)
    "notice" -> NoticePage(model, page.substringAfter(':'))
    "text" -> LicenceText(model, page.substringAfter(':'))
    else -> Start(model)
}

@Composable
private fun Start(model: AppModel) {
    val context = LocalContext.current
    // The device this is about: the running one, else the one the first screen shows.
    val ios = model.catalog?.find(model.runningId) ?: model.pickedKind?.let(model::iosOf)
    Page("Settings", onBack = model::pop) {
        if (ios != null && (ios.onPhone || ios.id == model.runningId)) Section {
            Line("${ios.name} ${ios.version} Settings", "Files, storage, erase", onClick = { model.push("manage:${ios.id}") }, opens = true)
        }
        if (model.hasGps) Section {   // the running iOS has a GPS
            SwitchLine("Location", model.location, { model.toggleLocation() }, "Let iOS use this device's location")
        }
        Section {
            Line("Interface", "How the phone is shown, buttons", onClick = { model.push("settings:interface") }, opens = true)
            Divide()
            Line("Graphics", "Upscaling, frames per second", onClick = { model.push("settings:graphics") }, opens = true)
            Divide()
            Line("Storage", onClick = { model.push("settings:storage") }, opens = true)
        }
        Section(footer = "The log has what iOS and Purplish did in the last run. It can name your apps and files.") {
            Line("Share Log", onClick = {
                if (!shareLog(context)) model.notice = AppModel.Notice("There is no log yet", "Start an iOS first.")
            })
        }
        Section {
            Line("About", "Purplish ${version(context)}", onClick = { model.push("settings:about") }, opens = true)
        }
    }
}

@Composable
private fun <T> Choose(options: List<Pair<T, String>>, chosen: T, onChoose: (T) -> Unit) {
    options.forEachIndexed { i, (value, title) ->
        if (i > 0) Divide()
        Line(title, "", Modifier.selectable(value == chosen, role = Role.RadioButton) { onChoose(value) },
            endStays = true, end = { RadioButton(value == chosen, null) })
    }
}

val displays = listOf("fit" to "Best Fit", "real" to "Real Size", "free" to "Free", "adaptive" to "Adaptive")

@Composable
private fun Interface(model: AppModel) {
    Page("Interface", onBack = model::pop) {
        if (model.stageFailed) Section(footer = "The 3D view did not start on this device, so the flat one is used.") {
            Line("Try the 3D View Again", onClick = model::tryStageAgain)
        } else Section("Phone", when (model.display) {
            "fit" -> "The whole phone in 3D, never bigger than the real one."
            "real" -> "The phone in 3D at its real size. What does not fit runs off the top."
            "free" -> "The phone in 3D, to turn with a finger and zoom with two."
            else -> "The screen of the phone alone, as big as there is room for."
        }) { Choose(displays, model.display) { model.display(it) } }
        Section(footer = "Hidden buttons are in the menu.") {
            SwitchLine("Hide Buttons", model.hideButtons, { model.hideButtons(it) }, "Only Home and the menu stay")
            Divide()
            SwitchLine("Centre Screen", model.centreScreen, { model.centreScreen(it) }, "iOS in the middle of the display")
        }
    }
}

@Composable
private fun Graphics(model: AppModel) {
    val sharp = model.sharpness != "smooth"
    Page("Graphics", onBack = model::pop) {
        Section("Upscaling", if (sharp) "Sharp uses AMD FSR to keep edges and text crisp when iOS is shown bigger than its own screen."
                             else "Smooth scales with simple filtering. Softer, but never adds sharpening.") {
            Choose(listOf(true to "Sharp (FSR)", false to "Smooth"), sharp) { model.sharpen(it) }
        }
        if (sharp) Section("Sharpness") {
            Choose(listOf("low" to "Low", "medium" to "Medium", "high" to "High"), model.sharpness) { model.sharpness(it) }
        }
        if (model.display != "adaptive") Section(footer = "The pixels of the phone's screen, seen from close by.") {
            SwitchLine("LCD Simulation", model.lcd, { model.lcd(it) })
        }
        Section("Debug", "GL is what iOS draws with its 3D graphics, Screen what it shows.") {
            SwitchLine("Show FPS", model.showFps, { model.showFps(it) })
            Divide()
            SwitchLine("Performance Monitor", model.showMonitor, { model.showMonitor(it) }, "Memory and translated code")
        }
    }
}

@Composable
private fun Storage(model: AppModel) {
    val catalog = model.catalog
    val pick = rememberPicker(model::picked)
    val mine = catalog?.devices.orEmpty().filter { it.totalBytes > 0 }.sortedByDescending { it.totalBytes }
    Page("Storage", onBack = model::pop) {
        if (model.job.active || model.job.state == Job.FAILED) JobBanner(model)   // while iOS runs the first screen is not there to show it
        if (mine.isEmpty()) Note("No iOS is installed.", Modifier.padding(start = 16.dp, end = 16.dp, top = 8.dp, bottom = 24.dp))
        else {
            Section(footer = if (catalog == null) "" else "${size(catalog.freeBytes)} free on this device") {
                Line("Total", end = { Note(size(mine.sumOf { it.totalBytes })) })
            }
            Section(footer = "Your settings, apps and data in an iOS are part of its size. Open one to erase or delete it.") {
                mine.forEachIndexed { i, ios ->
                    if (i > 0) Divide()
                    Line(ios.name, "iOS ${ios.version}", onClick = { model.push("manage:${ios.id}") }, opens = true,
                        end = { Note(size(ios.totalBytes)) })
                }
            }
        }
        Section(footer = "An IPSW file you already have. Purplish finds out which device it is for.") {
            Line("Add from IPSW File", onClick = pick, opens = true)
        }
    }
}

// ---- About: THIRD_PARTY_NOTICES.md and the licence texts, as assets/legal (ui/Sources/About.swift reads the same file)

@Composable
private fun About(model: AppModel) {
    val context = LocalContext.current
    val groups = remember { Notices.load(context) }
    Page("About", onBack = model::pop, subtitle = "Purplish ${version(context)}") {
        Note("Purplish runs old iPhone, iPod touch and iPad software on other devices. It is free software under the " +
            "GNU General Public License, version 3 or later, and comes with no warranty. It is not made or endorsed by Apple.",
            Modifier.padding(start = 16.dp, end = 16.dp, bottom = 24.dp))
        groups.forEach { group ->
            Section(group.title) {
                group.notices.forEachIndexed { i, n ->
                    if (i > 0) Divide()
                    Line(n.name, n.licence, onClick = { model.push("settings:notice:${n.name}") }, opens = true)
                }
            }
        }
    }
}

@Composable
private fun NoticePage(model: AppModel, name: String) {
    val context = LocalContext.current
    val notice = remember(name) { Notices.load(context).flatMap { it.notices }.firstOrNull { it.name == name } }
    Page(name, onBack = model::pop) {
        SelectionContainer {
            androidx.compose.foundation.layout.Column {
                notice?.lines?.forEach {
                    Text(it, Modifier.padding(start = 16.dp, end = 16.dp, bottom = 12.dp), style = MaterialTheme.typography.bodyMedium)
                }
            }
        }
        if (notice != null) {
            val link = Regex("https?://[^\\s)>]+").find(notice.lines.joinToString("\n"))?.value
            Section {
                if (link != null) Line("Open Website", link, onClick = {
                    try {
                        context.startActivity(Intent(Intent.ACTION_VIEW, Uri.parse(link)))
                    } catch (ignored: android.content.ActivityNotFoundException) {   // a device with no browser
                    }
                })
                notice.texts.forEachIndexed { i, file ->
                    if (i > 0 || link != null) Divide()
                    Line(if (notice.texts.size == 1) "Licence Text" else file.removeSuffix(".txt"),
                        onClick = { model.push("settings:text:$file") }, opens = true)
                }
            }
        }
    }
}

@Composable
private fun LicenceText(model: AppModel, file: String) {
    val context = LocalContext.current
    val text = remember(file) { Notices.text(context, file) }
    Page(file.removeSuffix(".txt"), onBack = model::pop) {
        // One Text for each paragraph: a single one of this length is slow to lay out.
        Notices.paragraphs(text).forEach {
            Text(it, Modifier.padding(start = 16.dp, end = 16.dp, bottom = 10.dp), style = MaterialTheme.typography.bodySmall)
        }
    }
}

object Notices {
    class Group(val title: String, val notices: MutableList<Notice> = mutableListOf())
    class Notice(val name: String, val lines: MutableList<String> = mutableListOf(), val texts: MutableList<String> = mutableListOf()) {
        val licence: String get() = lines.firstOrNull { it.startsWith("Licence: ") }
            ?.removePrefix("Licence: ")?.replace(Regex("\\s*\\(?https?://\\S+"), "") ?: ""
    }

    fun text(context: Context, file: String): String = try {
        context.assets.open("legal/$file").bufferedReader().use { it.readText() }
    } catch (e: java.io.IOException) {
        "This text is missing from the app."
    }

    /** Without the fixed line breaks (72 columns), so that the text wraps to the screen. */
    fun paragraphs(text: String): List<String> {
        val out = mutableListOf<String>()
        var last = 0   // length of the line just added; 0: a new paragraph
        for (raw in text.lines()) {
            val line = raw.trim()
            if (line.all { it in "=-*" }) {   // empty, or a rule
                last = 0
                continue
            }
            val own = line.startsWith("- ") || line.startsWith("* ") || line.startsWith("copyright", ignoreCase = true)
            if (last == 0) out.add(line) else out[out.size - 1] += (if (last >= 45 && !own) " " else "\n") + line
            last = line.length
        }
        return out
    }

    fun load(context: Context) = parse(text(context, "THIRD_PARTY_NOTICES.md"))

    /** The format is described at the top of the file itself. What only the iPhone app has is left out. */
    fun parse(md: String): List<Group> {
        val groups = mutableListOf<Group>()
        var comment = false
        for (raw in md.lines()) {
            val line = raw.trim()
            if (line.startsWith("<!--")) comment = true
            if (comment) {
                if (line.endsWith("-->")) comment = false
                continue
            }
            when {
                line.startsWith("### ") -> groups.lastOrNull()?.notices?.add(Notice(line.drop(4)))
                line.startsWith("## ") -> groups.add(Group(line.drop(3)))
                line.isEmpty() || line.startsWith("# ") -> {}
                else -> groups.lastOrNull()?.notices?.lastOrNull()?.let { n ->
                    if (line.startsWith("Licence text: `")) n.texts.add(line.substringAfter('`').substringBefore('`').substringAfterLast('/'))
                    else n.lines.add(line.removePrefix("- "))
                }
            }
        }
        return groups.filter { it.notices.isNotEmpty() && "iPhone and iPad" !in it.title }
    }
}

private fun version(context: Context): String =
    context.packageManager.getPackageInfo(context.packageName, 0).versionName ?: "?"

/** The last run's log, handed to whatever app the person picks. false: there is none. */
private fun shareLog(context: Context): Boolean {
    val log = File(context.filesDir, "log/core.log")
    if (log.length() == 0L) return false
    val uri = FileProvider.getUriForFile(context, context.packageName + ".files", log)
    context.startActivity(Intent.createChooser(Intent(Intent.ACTION_SEND).setType("text/plain")
        .putExtra(Intent.EXTRA_STREAM, uri).addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION), "Share Log"))
    return true
}
