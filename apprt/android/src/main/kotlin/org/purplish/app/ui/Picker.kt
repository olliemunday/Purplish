package org.purplish.app.ui

import android.animation.ValueAnimator
import android.content.Context
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.spring
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxScope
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
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.selection.selectable
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Check
import androidx.compose.material.icons.filled.KeyboardArrowDown
import androidx.compose.material.icons.filled.Settings
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.Icon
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
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.semantics.CustomAccessibilityAction
import androidx.compose.ui.semantics.LiveRegionMode
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.customActions
import androidx.compose.ui.semantics.heading
import androidx.compose.ui.semantics.liveRegion
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.delay
import org.purplish.app.stage.PhoneKind
import org.purplish.app.stage.Stage

/**
 * The first screen: the devices in a row that goes round, one in the middle to look at, and under it what can be done
 * with it (DevicePickerPanel in ui/Sources/Phone3D.swift: the same rows, sizes and gaps).
 */
@Composable
fun Picker(model: AppModel, view: StageView) {
    val kinds = model.kinds
    val at = kinds.indexOf(model.pickedKind)
    var heading by remember { mutableIntStateOf(0) }   // the device a swipe is about to stop at, from the picked one
    // The panel with nothing to say: a note makes it taller, and the phone is not to move for that.
    var panelHeight by remember(LocalDensity.current) { mutableIntStateOf(0) }
    var bannerHeight by remember { mutableIntStateOf(0) }
    val room = rememberRoom()
    fun kindAt(i: Int): PhoneKind? = if (at < 0 || kinds.isEmpty()) null else kinds[(at + i).mod(kinds.size)]

    Lean(view.stage)
    DisposableEffect(view) {
        view.stage.light(false)
        view.stage.art(null)
        view.onHeading = { heading = it }
        onDispose {
            view.release()
            view.onHeading = {}
            view.onPick = {}
        }
    }
    fun move(way: Int) {
        val to = kindAt(way) ?: return
        heading = 0
        view.moved = way
        model.pick(to)
    }
    if (at >= 0) {
        val sides = kinds.size > 2
        val row = listOf(kindAt(0), if (sides) kindAt(-1) else null, if (sides) kindAt(1) else null).map { kind ->
            kind?.let { Stage.Place(it.spec, model.lookOf(it).model, room.picker(it.spec, panelHeight + bannerHeight)) }
        }
        SideEffect {
            view.onPick = ::move
            view.stage.silent(false)
            if (panelHeight > 0) view.show(Stage.Mode.PICKER, row[0]!!, row[1], row[2])
        }
    }

    // The panel waits under the edge and comes up while the phone still settles.
    val up = remember { Animatable(1f) }
    val first = remember { !view.ready }
    LaunchedEffect(view.ready) {
        if (!view.ready) return@LaunchedEffect
        delay(if (first) 850 else 250)
        up.animateTo(0f, spring(dampingRatio = 0.8f, stiffness = 130f))
    }

    Box(Modifier.fillMaxSize()) {
        Awaited(view)

        val catalog = model.catalog
        val job = model.job
        Column(Modifier.align(Alignment.BottomCenter).graphicsLayer {
            translationY = up.value * (size.height + 60.dp.toPx())
        }.windowInsetsPadding(WindowInsets.safeDrawing)
            .padding(start = 16.dp, end = 16.dp, bottom = StageRoom.PANEL_GAP.dp).widthIn(max = 420.dp).fillMaxWidth()) {
            // One that is not this device's: a file not recognised yet, or the person has gone on to another.
            val banner = (job.active || job.state == Job.FAILED) && job.device != kindAt(0)?.let(model::iosOf)?.id
            if (banner) Box(Modifier.onSizeChanged { bannerHeight = it.height }) { JobBanner(model) }
            else SideEffect { bannerHeight = 0 }
            Surface(shape = RoundedCornerShape(28.dp), color = MaterialTheme.colorScheme.surfaceContainer) {
                val kind = kindAt(heading)
                val ios = kind?.let(model::iosOf)
                Column(Modifier.fillMaxWidth().onSizeChanged {
                    if (ios != null) panelHeight = if (panelHeight == 0) it.height else minOf(panelHeight, it.height)
                }.padding(start = 14.dp, top = 12.dp, end = 14.dp, bottom = 14.dp), horizontalAlignment = Alignment.CenterHorizontally) {
                    // The version, the colours and the cog are one line. Many colours sit between the two, few in the middle.
                    val many = kind != null && kind.looks.size > 4
                    Box(Modifier.fillMaxWidth().height(36.dp)) {
                        Row(Modifier.fillMaxSize(), verticalAlignment = Alignment.CenterVertically) {
                            if (ios != null) Versions(model, kind, ios)
                            Box(Modifier.weight(1f), Alignment.Center) { if (many && heading == 0) Colours(model, kind!!) }
                            Cog { model.push("settings") }
                        }
                        if (kind != null && !many && heading == 0) Box(Modifier.align(Alignment.Center)) { Colours(model, kind) }
                    }
                    if (kind == null || ios == null) {
                        Note(if (catalog == null && model.listFailed) "The list of iOS versions cannot be read. Restart Purplish."
                             else "Reading the list", Modifier.padding(vertical = 24.dp))
                        return@Column
                    }
                    Text(ios.name, Modifier.padding(top = 6.dp).semantics {
                        heading()
                        liveRegion = LiveRegionMode.Polite
                        customActions = listOf(CustomAccessibilityAction("Next device") { move(1); true },
                            CustomAccessibilityAction("Previous device") { move(-1); true })
                    }, style = MaterialTheme.typography.titleLarge, fontWeight = FontWeight.Bold, textAlign = TextAlign.Center)
                    Word(model, ios)
                    Spacer(Modifier.height(12.dp))
                    Action(model, ios)
                }
            }
        }
    }
}

/** The first phone takes a moment: the graphics driver has its programs to make. */
@Composable
fun BoxScope.Awaited(view: StageView) {
    var late by remember { mutableStateOf(false) }
    LaunchedEffect(Unit) { delay(600); late = true }
    if (late && !view.ready) CircularProgressIndicator(Modifier.align(Alignment.Center).size(24.dp), strokeWidth = 2.dp)
}

private val chip = Color.White.copy(alpha = 0.12f)

@Composable
private fun Cog(onClick: () -> Unit) = Box(Modifier.size(36.dp).clip(CircleShape).background(chip)
    .clickable(role = Role.Button, onClick = onClick), Alignment.Center) {
    Icon(Icons.Filled.Settings, "Settings", Modifier.size(20.dp))
}

/** What the person needs to know before the next step; mostly nothing. */
@Composable
private fun Word(model: AppModel, ios: Ios) {
    val job = model.job
    val bad = ios.state == Ios.BROKEN || job.state == Job.FAILED && job.device == ios.id
    val word = when {
        job.active && job.device == ios.id -> jobLine(job)
        job.state == Job.FAILED && job.device == ios.id -> job.message
        ios.state == Ios.BROKEN -> "This copy is damaged. Delete it, then add it again."
        !ios.onPhone && !ios.buildable -> ios.why
        else -> return
    }
    Text(word, Modifier.padding(top = 6.dp), style = MaterialTheme.typography.bodySmall, textAlign = TextAlign.Center,
        maxLines = 3, overflow = TextOverflow.Ellipsis,
        color = if (bad) MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.onSurfaceVariant)
}

/** The colours of a device, for one that has more than one: the metal, and in it the front. */
@Composable
private fun Colours(model: AppModel, kind: PhoneKind) {
    if (kind.looks.size < 2) return
    val now = model.lookOf(kind)
    Row {
        for (look in kind.looks) Box(Modifier.width(if (kind.looks.size > 4) 29.dp else 36.dp).height(36.dp)
            .selectable(look === now, remember { MutableInteractionSource() }, null, role = Role.RadioButton) { model.look(kind, look) }
            .semantics { contentDescription = look.name }, Alignment.Center) {
            Box(Modifier.size(24.dp).border(1.5.dp, if (look === now) Color.White else Color.Transparent, CircleShape).padding(3.dp)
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
        Row(Modifier.height(36.dp).clip(CircleShape).background(chip).clickable(role = Role.DropdownList) { open = true }
            .semantics(mergeDescendants = true) { contentDescription = "iOS version ${ios.version}" }
            .padding(start = 14.dp, end = 8.dp), verticalAlignment = Alignment.CenterVertically) {
            Text(ios.version, style = MaterialTheme.typography.titleSmall, fontWeight = FontWeight.SemiBold)
            Icon(Icons.Filled.KeyboardArrowDown, null, Modifier.padding(start = 2.dp).size(18.dp))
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
        }
    }
}

/** The one thing to do next with it. */
@Composable
private fun Action(model: AppModel, ios: Ios) {
    val job = model.job
    when {
        job.active && job.device == ios.id -> Box(Modifier.fillMaxWidth(), Alignment.BottomCenter) {
            FilledTonalButton({ model.push("job") }, Modifier.fillMaxWidth().heightIn(min = 50.dp)) { Text("Show Progress") }
            LinearProgressIndicator({ job.fraction }, Modifier.fillMaxWidth().padding(28.dp, 0.dp, 28.dp, 7.dp).height(3.dp),
                gapSize = 0.dp, drawStopIndicator = {})
        }
        ios.state == Ios.RUNNING || ios.id == model.runningId -> MainButton("Power On", {}, enabled = false)   // for a moment: the phone comes
        ios.state == Ios.READY -> MainButton("Power On", { model.boot(ios.id) })
        ios.state == Ios.BROKEN -> MainButton("Manage", { model.push("manage:${ios.id}") })
        ios.state == Ios.DOWNLOADED -> MainButton("Restore iOS ${ios.version}", { model.restore(ios) })
        ios.state == Ios.PARTIAL || ios.partialBytes > 0 -> MainButton("Resume Restore", { model.restore(ios) })
        ios.onPhone -> MainButton("Manage", { model.push("manage:${ios.id}") })
        else -> MainButton("Restore iOS ${ios.version}", { model.restore(ios) }, enabled = ios.buildable)
    }
}

/** The phone leans with the hand that holds this device, a little less than it, and comes back when the hand is still. */
@Composable
fun Lean(stage: Stage) {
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
