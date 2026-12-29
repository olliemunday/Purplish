package org.purplish.app.ui

import android.animation.ValueAnimator
import android.content.Context
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.selection.selectable
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.KeyboardArrowLeft
import androidx.compose.material.icons.automirrored.filled.KeyboardArrowRight
import androidx.compose.material.icons.automirrored.filled.List
import androidx.compose.material.icons.filled.ArrowDropDown
import androidx.compose.material.icons.filled.Check
import androidx.compose.material.icons.filled.Settings
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.SideEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.semantics.LiveRegionMode
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.heading
import androidx.compose.ui.semantics.liveRegion
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import org.purplish.app.stage.PhoneKind
import org.purplish.app.stage.Stage
import kotlinx.coroutines.delay

/**
 * The first screen: the devices in a row, one in the middle to look at, and under it what can be done with it
 * (DevicePickerPanel in ui/Sources/Phone3D.swift). All iOS versions as a list are behind the button beside Settings.
 */
@Composable
fun Picker(model: AppModel, view: StageView) {
    val kinds = model.kinds
    val at = kinds.indexOf(model.pickedKind)
    var heading by remember { mutableIntStateOf(0) }   // the device a swipe is about to stop at, from the picked one
    var panelHeight by remember { mutableIntStateOf(0) }
    val room = rememberRoom()

    Lean(view.stage)
    DisposableEffect(view) {
        view.stage.light(false)
        view.onHeading = { heading = it }
        onDispose {
            view.release()
            view.onHeading = {}
            view.onPick = {}
        }
    }
    fun move(way: Int) {
        val to = kinds.getOrNull(at + way) ?: return
        heading = 0
        view.moved = way
        model.pick(to)
    }
    if (at >= 0) {
        val row = listOf(at, at - 1, at + 1).map { i ->
            kinds.getOrNull(i)?.let { Stage.Place(it.spec, model.lookOf(it).model, room.picker(it.spec, panelHeight)) }
        }
        SideEffect {
            view.onPick = ::move
            view.stage.silent(false)
            if (panelHeight > 0) view.show(Stage.Mode.PICKER, row[0]!!, row[1], row[2])
        }
    }

    Box(Modifier.fillMaxSize()) {
        // The first phone takes a moment: the graphics driver has its programs to make.
        var late by remember { mutableStateOf(false) }
        LaunchedEffect(Unit) { delay(600); late = true }
        if (late && !view.ready) CircularProgressIndicator(Modifier.align(Alignment.Center).size(24.dp), strokeWidth = 2.dp)

        val catalog = model.catalog
        val job = model.job
        Column(Modifier.align(Alignment.BottomCenter).windowInsetsPadding(WindowInsets.safeDrawing).padding(12.dp)
            .widthIn(max = 420.dp).fillMaxWidth().onSizeChanged { panelHeight = it.height }) {
          // One that is not this device's: a file not recognised yet, or the person has gone on to another.
          if ((job.active || job.state == Job.FAILED) && job.device != kinds.getOrNull(at)?.let(model::iosOf)?.id) JobBanner(model)
          Surface(shape = RoundedCornerShape(24.dp), color = MaterialTheme.colorScheme.surfaceContainer) {
            Column(Modifier.heightIn(min = 208.dp).padding(16.dp, 12.dp, 16.dp, 16.dp),
                horizontalAlignment = Alignment.CenterHorizontally) {
                val kind = kinds.getOrNull(at + heading) ?: kinds.getOrNull(at)
                val ios = kind?.let(model::iosOf)
                Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
                    if (ios != null) Versions(model, kind, ios)
                    Spacer(Modifier.weight(1f))
                    IconButton({ model.push("all") }) { Icon(Icons.AutoMirrored.Filled.List, "All iOS Versions") }
                    IconButton({ model.push("settings") }) { Icon(Icons.Filled.Settings, "Settings") }
                }
                if (kind == null || ios == null) {
                    Spacer(Modifier.weight(1f, fill = false).height(24.dp))
                    Note(if (catalog == null && model.listFailed) "The list of iOS versions cannot be read. Restart Purplish."
                         else "Reading the list")
                    return@Column
                }
                Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
                    IconButton({ move(-1) }, enabled = at > 0) {
                        Icon(Icons.AutoMirrored.Filled.KeyboardArrowLeft, "Previous device")
                    }
                    Text(ios.name, Modifier.weight(1f).semantics { heading(); liveRegion = LiveRegionMode.Polite },
                        style = MaterialTheme.typography.titleLarge, textAlign = TextAlign.Center)
                    IconButton({ move(1) }, enabled = at < kinds.lastIndex) {
                        Icon(Icons.AutoMirrored.Filled.KeyboardArrowRight, "Next device")
                    }
                }
                Box(Modifier.fillMaxWidth().heightIn(min = 40.dp), Alignment.Center) { Under(model, kind, ios) }
                Spacer(Modifier.height(8.dp))
                Action(model, ios)
            }
          }
        }
    }
}

/** The colours of a device; or, when something is up with its iOS, a word on that. */
@Composable
private fun Under(model: AppModel, kind: PhoneKind, ios: Ios) {
    val job = model.job
    val word = when {
        job.active && job.device == ios.id -> jobLine(job)
        job.state == Job.FAILED && job.device == ios.id -> job.message
        ios.state == Ios.BROKEN -> "This copy is damaged. Delete it, then add it again."
        !ios.onPhone && !ios.buildable -> ios.why
        else -> ""
    }
    if (word.isNotEmpty()) {
        Text(word, style = MaterialTheme.typography.bodyMedium, textAlign = TextAlign.Center,
            color = if (ios.state == Ios.BROKEN || job.state == Job.FAILED) MaterialTheme.colorScheme.error
                    else MaterialTheme.colorScheme.onSurfaceVariant)
        return
    }
    if (kind.looks.size < 2) return
    val now = model.lookOf(kind)
    Row {
        for (look in kind.looks) Box(Modifier.size(40.dp).selectable(look === now, role = Role.RadioButton) { model.look(kind, look) }
            .semantics { contentDescription = look.name }, Alignment.Center) {
            Box(Modifier.size(26.dp).border(1.5.dp, if (look === now) Color.White else Color.Transparent, CircleShape).padding(4.dp)
                .clip(CircleShape).background(Color(0xFF000000 or look.metal))
                .border(0.5.dp, Color.White.copy(alpha = 0.25f), CircleShape), Alignment.Center) {
                Box(Modifier.size(7.dp).clip(CircleShape).background(Color(0xFF000000 or look.front)))
            }
        }
    }
}

/** The iOS versions of the device: what is on this phone, and what can be. */
@Composable
private fun Versions(model: AppModel, kind: PhoneKind, ios: Ios) {
    var open by remember { mutableStateOf(false) }
    Box {
        Row(Modifier.heightIn(min = 48.dp).clip(RoundedCornerShape(24.dp)).clickable(role = Role.DropdownList) { open = true }
            .semantics(mergeDescendants = true) { contentDescription = "iOS version ${ios.version}" }
            .padding(start = 12.dp, end = 6.dp), verticalAlignment = Alignment.CenterVertically) {
            Text("iOS ${ios.version}", style = MaterialTheme.typography.titleMedium)
            Icon(Icons.Filled.ArrowDropDown, null)
        }
        DropdownMenu(open, { open = false }) {
            for (v in model.versionsOf(kind)) DropdownMenuItem({
                Column {
                    Text("iOS ${v.version}", style = MaterialTheme.typography.bodyLarge)
                    Note(when {
                        v.id == model.runningId -> "Running"
                        v.built -> "Installed, ${size(v.totalBytes)}"
                        v.onPhone -> "Not complete"
                        v.buildable -> "${size(v.ipswBytes)} download"
                        else -> "Not available"
                    })
                }
            }, { open = false; model.pick(v) }, trailingIcon = if (v.id == ios.id) ({ Icon(Icons.Filled.Check, "Selected") }) else null)
            if (ios.onPhone) {
                HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant)
                DropdownMenuItem({ Text("Manage iOS ${ios.version}", style = MaterialTheme.typography.bodyLarge) },
                    { open = false; model.push("manage:${ios.id}") })
            }
        }
    }
}

/** The one thing to do next with it. */
@Composable
private fun Action(model: AppModel, ios: Ios) {
    val job = model.job
    when {
        job.active && job.device == ios.id -> Column(Modifier.fillMaxWidth()) {
            FilledTonalButton({ model.push("job") }, Modifier.fillMaxWidth().heightIn(min = 48.dp)) { Text("Show Progress") }
            LinearProgressIndicator({ job.fraction }, Modifier.fillMaxWidth().padding(top = 4.dp), gapSize = 0.dp, drawStopIndicator = {})
        }
        ios.state == Ios.RUNNING || ios.id == model.runningId -> MainButton("Show", { model.boot(ios.id) })
        ios.state == Ios.READY -> MainButton("Start", { model.boot(ios.id) })
        ios.state == Ios.BROKEN -> MainButton("Manage", { model.push("manage:${ios.id}") })
        ios.state == Ios.DOWNLOADED -> MainButton("Build iOS ${ios.version}", { model.download(ios.id) })
        ios.state == Ios.PARTIAL || ios.partialBytes > 0 -> MainButton("Resume Download", { model.download(ios.id) })
        ios.onPhone -> MainButton("Manage", { model.push("manage:${ios.id}") })
        else -> MainButton("Download iOS ${ios.version}", { model.push("add:${ios.id}") }, enabled = ios.buildable)
    }
}

/** The phone leans with the hand that holds this device, a little less than it, and comes back when the hand is still. */
@Composable
private fun Lean(stage: Stage) {
    val context = LocalContext.current
    DisposableEffect(stage) {
        val sensors = context.getSystemService(Context.SENSOR_SERVICE) as SensorManager
        val gyro = sensors.getDefaultSensor(Sensor.TYPE_GYROSCOPE)
        val still = !ValueAnimator.areAnimatorsEnabled()   // "Remove animations" in Android's settings
        stage.sway(gyro == null && !still)
        val listen = object : SensorEventListener {
            private var last = 0L
            private var x = 0f
            private var y = 0f
            override fun onAccuracyChanged(s: Sensor?, accuracy: Int) {}
            override fun onSensorChanged(e: SensorEvent) {
                val dt = if (last == 0L) 0f else ((e.timestamp - last) / 1e9f).coerceIn(0f, 0.1f)
                last = e.timestamp
                val back = 1 - dt / 3   // most of the way in some seconds
                x = ((x + e.values[0] * dt * 0.8f) * back).coerceIn(-0.35f, 0.35f)
                y = ((y + e.values[1] * dt * 0.8f) * back).coerceIn(-0.35f, 0.35f)
                stage.lean(x, y)
            }
        }
        if (gyro != null && !still) sensors.registerListener(listen, gyro, SensorManager.SENSOR_DELAY_GAME)
        onDispose {
            sensors.unregisterListener(listen)
            stage.sway(false)
            stage.lean(0f, 0f)
        }
    }
}
