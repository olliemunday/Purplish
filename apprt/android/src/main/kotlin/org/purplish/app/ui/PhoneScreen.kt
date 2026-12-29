package org.purplish.app.ui

import android.app.Activity
import android.os.SystemClock
import android.view.WindowInsets as AndroidInsets
import android.view.WindowInsetsController
import androidx.activity.compose.BackHandler
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.gestures.waitForUpOrCancellation
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.displayCutout
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Lock
import androidx.compose.material.icons.filled.MoreVert
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.LocalContentColor
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.SideEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.key
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.semantics.CustomAccessibilityAction
import androidx.compose.ui.semantics.LiveRegionMode
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.clearAndSetSemantics
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.customActions
import androidx.compose.ui.semantics.heading
import androidx.compose.ui.semantics.liveRegion
import androidx.compose.ui.semantics.onClick
import androidx.compose.ui.semantics.onLongClick
import androidx.compose.ui.semantics.paneTitle
import androidx.compose.ui.semantics.role
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.viewinterop.AndroidView
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import kotlin.math.floor
import kotlin.math.min
import kotlin.math.roundToInt
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import org.purplish.app.stage.Phones

private val Around = Color(0xFF0B0B0D)
private val Edge = Color(0xFF26262B)
private val Key = Color(0xFF1B1B1F)
private val KeyDown = Color(0xFF34343B)
private val Ink = Color(0xFFB4B4BC)

/** The panel of a device, for the time before the core says it. */
private fun panel(board: String): Pair<Int, Int> = when (board) {
    "m68ap", "n82ap", "n88ap", "n45ap", "n72ap" -> 320 to 480
    "n90ap", "n92ap", "n94ap", "n81ap" -> 640 to 960
    "n61ap", "n71ap" -> 750 to 1334
    "p105ap", "k48ap" -> 768 to 1024
    else -> 640 to 1136
}

/** System bars away while the phone is up; a swipe from an edge shows them for a moment. */
fun hideBars(activity: Activity, hide: Boolean) {
    val c = activity.window.insetsController ?: return
    if (hide) {
        c.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        c.hide(AndroidInsets.Type.systemBars())
    } else c.show(AndroidInsets.Type.systemBars())
}

@Composable
fun PhoneScreen(model: AppModel, id: String, view: StageView?) {
    val activity = LocalContext.current as Activity
    val page = model.phonePage
    val ios = model.catalog?.find(id)
    var menu by rememberSaveable { mutableStateOf(false) }
    var asking by rememberSaveable { mutableStateOf("") }   // "leave" or "force"
    val deaths by model.core.deaths.collectAsStateWithLifecycle()
    val surface = remember(deaths) { PhoneSurface(activity, model.core) }
    val shown by rememberUpdatedState(surface)
    val kind = Phones.of(ios?.board ?: "")
    val stage = view?.takeIf { model.display != "adaptive" && kind != null }
    val pick = rememberPicker(model::install)

    DisposableEffect(Unit) {
        hideBars(activity, true)
        onDispose {
            hideBars(activity, false)
            activity.window.decorView.keepScreenOn = false
            model.keysToGuest = false
            shown.release()
            model.releaseButtons()
        }
    }
    val covered = menu || asking.isNotEmpty() || model.notice != null
    SideEffect {
        model.keysToGuest = !covered && page !is PhonePage.Ended
        activity.window.decorView.keepScreenOn = page !is PhonePage.Ended
        if (covered) {
            surface.release()
            stage?.release()
            model.releaseButtons()
        }
    }
    BackHandler {
        when {
            menu -> menu = false
            asking.isNotEmpty() -> asking = ""
            page is PhonePage.Ended -> model.pop()
            else -> asking = "leave"
        }
    }

    val status = model.status
    val guess = panel(ios?.board ?: "")
    val gw = status?.width?.takeIf { it > 0 } ?: guess.first
    val gh = status?.height?.takeIf { it > 0 } ?: guess.second
    surface.guestWidth = gw
    surface.guestHeight = gh

    // The 3D view lies under this and takes the touches: no Surface then, which would take them all.
    CompositionLocalProvider(LocalContentColor provides MaterialTheme.colorScheme.onSurface) {
        Box(Modifier.fillMaxSize().then(if (stage == null) Modifier.background(Around) else Modifier)) {
        // What is under the menu or a question is not there for TalkBack.
        if (stage != null && kind != null) Box(Modifier.fillMaxSize()
            .then(if (covered) Modifier.clearAndSetSemantics {} else Modifier)) {
            StagePhone(model, stage, kind, page, status, gw to gh, deaths) { menu = true }
        } else BoxWithConstraints(Modifier.fillMaxSize().windowInsetsPadding(WindowInsets.displayCutout)
            .then(if (covered) Modifier.clearAndSetSemantics {} else Modifier)) {
            val density = LocalDensity.current
            val w = constraints.maxWidth
            val h = constraints.maxHeight
            val below = with(density) { 88.dp.roundToPx() }
            val beside = with(density) { 88.dp.roundToPx() }
            val scaleBelow = min(w.toFloat() / gw, (h - below).coerceAtLeast(1).toFloat() / gh)
            val scaleBeside = min((w - beside).coerceAtLeast(1).toFloat() / gw, h.toFloat() / gh)
            val side = scaleBeside > scaleBelow
            var scale = if (side) scaleBeside else scaleBelow
            // Whole pixels of the panel when that costs next to nothing: the guest's lines stay sharp.
            if (scale >= 1f && scale - floor(scale) < 0.06f * floor(scale)) scale = floor(scale)
            val sw = (gw * scale).roundToInt()
            val sh = (gh * scale).roundToInt()
            val x = if (side) (w - sw - beside) / 2 else (w - sw) / 2
            // Centre Screen: iOS in the middle, as far as the keys leave room; else iOS and keys together.
            val y = if (side) (h - sh) / 2 else if (model.centreScreen) min((h - sh) / 2, h - sh - below) else (h - sh - below) / 2
            val width = with(density) { sw.toDp() }
            val height = with(density) { sh.toDp() }

            Box(Modifier.offset { IntOffset(x, y) }.size(width, height)) {
                key(deaths) {
                    AndroidView({ surface }, Modifier.fillMaxSize())
                }
                if (page !is PhonePage.Live) Cover(model, page)
                else if (status != null && (model.showFps || model.showMonitor)) Badge(model, status)
            }
            // A hairline where the guest's black would run into the background.
            Box(Modifier.offset { IntOffset(x - 1, y - 1) }
                .size(with(density) { (sw + 2).toDp() }, with(density) { (sh + 2).toDp() })
                .border(with(density) { 1.toDp() }, Edge))

            if (side) {
                val room = maxHeight
                // Together in the middle, closer when the window is short.
                val gap = ((room - 260.dp) / 4).coerceIn(4.dp, 24.dp)
                Column(Modifier.offset { IntOffset(x + sw, 0) }.size(88.dp, room),
                    Arrangement.spacedBy(gap, Alignment.CenterVertically), Alignment.CenterHorizontally) {
                    MenuKey { menu = true }
                    if (!model.hideButtons) SleepKey(model)
                    HomeKey(model, if (room < 360.dp) 56.dp else 64.dp)
                    if (!model.hideButtons) Rocker(model, upright = true)
                }
            } else {
                val bar = if (maxWidth < 480.dp) maxWidth else maxOf(width, 360.dp).coerceAtMost(480.dp)
                val left = with(density) { ((w - bar.roundToPx()) / 2).coerceAtLeast(0) }
                Row(Modifier.offset { IntOffset(left, y + sh) }.size(bar, 88.dp),
                    verticalAlignment = Alignment.CenterVertically) {
                    Box(Modifier.weight(1f), Alignment.Center) { if (!model.hideButtons) Rocker(model, upright = false) }
                    HomeKey(model, 64.dp)
                    Row(Modifier.weight(1f), Arrangement.SpaceEvenly, Alignment.CenterVertically) {
                        if (!model.hideButtons) SleepKey(model)
                        MenuKey { menu = true }
                    }
                }
            }
        }

        val queue = status?.takeIf { it.running }?.install
        val line = when {
            queue != null && queue.now.isNotEmpty() ->
                "Installing ${queue.now}" + if (queue.waiting > 0) ", ${queue.waiting} more waiting" else ""
            model.installed.isNotEmpty() -> "${model.installed} installed"
            else -> ""
        }
        if (line.isNotEmpty()) Surface(Modifier.align(Alignment.TopCenter)
            .windowInsetsPadding(WindowInsets.displayCutout).padding(16.dp).semantics { liveRegion = LiveRegionMode.Polite },
            shape = RoundedCornerShape(12.dp), color = Key) {
            Text(line, Modifier.padding(horizontal = 16.dp, vertical = 12.dp),
                style = MaterialTheme.typography.bodyMedium)
        }

        if (menu) PhoneMenu(model, page, { menu = false }, onInstall = { menu = false; pick() },
            onShutDown = { menu = false; model.shutDown(false) }, onForce = { menu = false; asking = "force" },
            onList = { menu = false; model.home() })

        when (asking) {
            "leave" -> Question("Leave iOS?", "It can keep running while you are in the list.",
                onDismiss = { asking = "" }) {
                Choice("Back to List, Keep Running") { asking = ""; model.home() }
                Choice("Shut Down") { asking = ""; model.shutDown(false) }
                Choice("Cancel") { asking = "" }
            }
            "force" -> Question("Force shut down?", "iOS stops at once, like pulling out the battery. What it had " +
                "not saved is lost.", onDismiss = { asking = "" }) {
                Choice("Force Shut Down", MaterialTheme.colorScheme.error) { asking = ""; model.shutDown(true) }
                Choice("Cancel") { asking = "" }
            }
        }
        model.notice?.let { n ->
            Question(n.title, n.text, onDismiss = { model.notice = null }) { Choice("OK") { model.notice = null } }
        }
    } }
}

/** Over the screen while there is none to see: starting, stopping, stopped. */
@Composable
fun Cover(model: AppModel, page: PhonePage) {
    Column(Modifier.fillMaxSize().background(Color.Black).verticalScroll(rememberScrollState()).padding(24.dp),
        Arrangement.Center, Alignment.CenterHorizontally) {
        when (page) {
            is PhonePage.Waiting -> {
                HomeGlyph(Ink, 40)
                Spacer(Modifier.height(24.dp))
                CircularProgressIndicator(Modifier.size(24.dp), strokeWidth = 2.dp, color = Ink)
                Spacer(Modifier.height(16.dp))
                Text(page.text, style = MaterialTheme.typography.bodyLarge, textAlign = TextAlign.Center)
            }
            is PhonePage.Ended -> {
                Text(page.title, Modifier.semantics { heading() }, style = MaterialTheme.typography.titleLarge,
                    textAlign = TextAlign.Center)
                if (page.text.isNotEmpty()) Note(page.text, Modifier.padding(top = 8.dp))
                Spacer(Modifier.height(24.dp))
                MainButton("Start Again", model::startAgain, Modifier.widthIn(max = 280.dp))
                Spacer(Modifier.height(8.dp))
                OtherButton("Back to List", model::pop, Modifier.widthIn(max = 280.dp))
            }
            PhonePage.Live -> {}
        }
    }
}

/** Settings > Graphics > Debug: rates over the time between two statuses, which come each second then. */
@Composable
fun Badge(model: AppModel, status: Status) {
    class Seen(val at: Long, val gl: Long, val frames: Long, val pid: Int)
    var seen by remember { mutableStateOf<Seen?>(null) }
    var rates by remember { mutableStateOf(0 to 0) }
    LaunchedEffect(status) {
        val now = Seen(SystemClock.elapsedRealtime(), status.gl, status.frames, status.pid)
        val last = seen
        if (last != null && last.pid == now.pid) {
            val ms = now.at - last.at
            if (ms < 700) return@LaunchedEffect   // a status between two of them
            rates = ((now.gl - last.gl) * 1000f / ms).roundToInt() to ((now.frames - last.frames) * 1000f / ms).roundToInt()
        }
        seen = now
    }
    val lines = buildList {
        if (model.showFps) add("GL ${rates.first}  Screen ${rates.second}")
        if (model.showMonitor) {
            add("Memory ${status.memory shr 20} MB")
            add("JIT ${status.jitUsed shr 20}" + (if (status.jitSize > 0) " / ${status.jitSize shr 20}" else "") + " MB")
        }
    }
    Text(lines.joinToString("\n"), Modifier.padding(8.dp).background(Color.Black.copy(alpha = 0.6f), RoundedCornerShape(8.dp))
        .padding(horizontal = 8.dp, vertical = 4.dp), color = Color.White, fontSize = 12.sp, fontFamily = FontFamily.Monospace)
}

/** What TalkBack does with a key. */
@Composable
fun Modifier.keyFor(model: AppModel, button: Int, label: String, twice: Boolean): Modifier {
    val scope = rememberCoroutineScope()
    fun pressFor(millis: Long, times: Int = 1) = scope.launch {
        repeat(times) {
            model.press(button, true)
            delay(millis)
            model.press(button, false)
            delay(100)
        }
    }
    return semantics(mergeDescendants = true) {
        contentDescription = label
        role = Role.Button
        onClick("Press") { pressFor(80); true }
        onLongClick("Hold") { pressFor(1500); true }
        if (twice) customActions = listOf(CustomAccessibilityAction("Press twice") { pressFor(80, 2); true })
    }
}

/**
 * A key of the phone's case: down and up are sent as the finger does them, so that a double press and a hold are the
 * guest's to tell. TalkBack presses it, or holds it.
 */
@Composable
private fun HardKey(model: AppModel, button: Int, label: String, modifier: Modifier, twice: Boolean = false,
                    content: @Composable (down: Boolean) -> Unit) {
    var down by remember { mutableStateOf(false) }
    Box(modifier
        .pointerInput(button) {
            awaitEachGesture {
                awaitFirstDown().consume()
                down = true
                model.press(button, true)
                try {
                    waitForUpOrCancellation()?.consume()
                } finally {
                    down = false
                    model.press(button, false)
                }
            }
        }
        .keyFor(model, button, label, twice), Alignment.Center) {
        content(down)
    }
}

@Composable
private fun HomeKey(model: AppModel, side: Dp) {
    HardKey(model, Core.HOME, "Home", Modifier.size(side), twice = true) { down ->
        Box(Modifier.fillMaxSize().clip(CircleShape).background(if (down) KeyDown else Key)
            .border(1.dp, Color(0xFF3A3A41), CircleShape), Alignment.Center) {
            HomeGlyph(Ink, 22)
        }
    }
}

@Composable
private fun SleepKey(model: AppModel) {
    HardKey(model, Core.POWER, "Sleep/Wake", Modifier.size(48.dp)) { down ->
        Box(Modifier.fillMaxSize().clip(CircleShape).background(if (down) KeyDown else Key), Alignment.Center) {
            Icon(Icons.Filled.Lock, null, Modifier.size(20.dp), tint = Ink)
        }
    }
}

@Composable
fun MenuKey(open: () -> Unit) {
    Box(Modifier.size(48.dp).clip(CircleShape).background(Key).clickable(role = Role.Button, onClick = open)
        .semantics { contentDescription = "Menu" }, Alignment.Center) {
        Icon(Icons.Filled.MoreVert, null, tint = Ink)
    }
}

/** Volume down and up in one piece, as on the side of the phone. */
@Composable
private fun Rocker(model: AppModel, upright: Boolean) {
    // The signs are pictures of keys, so they do not grow with the text size.
    val glyph = with(LocalDensity.current) { 22.dp.toSp() }
    val key = @Composable { button: Int, label: String, sign: String ->
        HardKey(model, button, label, Modifier.size(52.dp, 48.dp)) { down ->
            Box(Modifier.fillMaxSize().background(if (down) KeyDown else Key), Alignment.Center) {
                Text(sign, color = Ink, fontSize = glyph, lineHeight = glyph)
            }
        }
    }
    if (upright) Column(Modifier.clip(RoundedCornerShape(24.dp))) {
        key(Core.VOLUME_UP, "Volume up", "+")
        Box(Modifier.width(52.dp).height(1.dp).background(Around))
        key(Core.VOLUME_DOWN, "Volume down", "\u2212")
    } else Row(Modifier.clip(RoundedCornerShape(24.dp))) {
        key(Core.VOLUME_DOWN, "Volume down", "\u2212")
        Box(Modifier.size(1.dp, 48.dp).background(Around))
        key(Core.VOLUME_UP, "Volume up", "+")
    }
}

/** Dims what is behind; a tap outside closes. */
@Composable
private fun Scrim(onDismiss: () -> Unit, at: Alignment, content: @Composable () -> Unit) {
    Box(Modifier.fillMaxSize()) {
        Box(Modifier.fillMaxSize().background(Color(0x99000000))
            .semantics { contentDescription = "Close" }
            .clickable(remember { MutableInteractionSource() }, null, onClick = onDismiss))
        Box(Modifier.align(at).windowInsetsPadding(WindowInsets.displayCutout).padding(16.dp)) { content() }
    }
}

@Composable
private fun Panel(title: String, content: @Composable () -> Unit) {
    Surface(Modifier.widthIn(max = 400.dp).fillMaxWidth().semantics { paneTitle = title }
        .pointerInput(Unit) { detectTapGestures {} },   // a tap inside is not one outside
        shape = RoundedCornerShape(20.dp), color = MaterialTheme.colorScheme.surfaceContainerHigh) {
        Column(Modifier.verticalScroll(rememberScrollState())) { content() }
    }
}

@Composable
private fun PhoneMenu(model: AppModel, page: PhonePage, close: () -> Unit, onInstall: () -> Unit,
                      onShutDown: () -> Unit, onForce: () -> Unit, onList: () -> Unit) {
    Scrim(close, Alignment.BottomCenter) {
        Panel("Menu") {
            if ((model.hideButtons || model.display == "real") && page is PhonePage.Live) {
                Row(Modifier.fillMaxWidth().padding(16.dp), Arrangement.SpaceEvenly, Alignment.CenterVertically) {
                    Rocker(model, upright = false)
                    SleepKey(model)
                }
                Divide()
            }
            if (!model.stageFailed) {
                Displays(model)
                Divide()
            }
            SwitchLine("Silent", model.silent, { model.toggleSilent() }, "The switch on the side")
            Divide()
            if (model.hasGps) {
                SwitchLine("Location", model.location, { model.toggleLocation() }, "Let iOS use this device's location")
                Divide()
            }
            if (page is PhonePage.Live) {
                Line("Install App", "From an IPA file", onClick = onInstall)
                Divide()
            }
            if (page !is PhonePage.Ended) {
                Line("Shut Down", onClick = onShutDown)
                Divide()
                Line("Force Shut Down", onClick = onForce, titleColor = MaterialTheme.colorScheme.error)
                Divide()
            }
            Line("Settings", onClick = { close(); model.push("settings") })
            Divide()
            Line("Back to List", if (page is PhonePage.Ended) "" else "iOS keeps running", onClick = onList)
        }
    }
}

@Composable
private fun Question(title: String, text: String, onDismiss: () -> Unit, choices: @Composable () -> Unit) {
    Scrim(onDismiss, Alignment.Center) {
        Panel(title) {
            Text(title, Modifier.padding(start = 24.dp, top = 24.dp, end = 24.dp).semantics { heading() },
                style = MaterialTheme.typography.titleLarge)
            Note(text, Modifier.padding(horizontal = 24.dp, vertical = 12.dp))
            Column(Modifier.fillMaxWidth().padding(start = 12.dp, end = 12.dp, bottom = 12.dp),
                horizontalAlignment = Alignment.End) { choices() }
        }
    }
}

@Composable
private fun Choice(text: String, color: Color = Color.Unspecified, onClick: () -> Unit) {
    TextButton(onClick, Modifier.heightIn(min = 48.dp)) {
        Text(text, color = if (color == Color.Unspecified) MaterialTheme.colorScheme.primary else color,
            textAlign = TextAlign.End)
    }
}
