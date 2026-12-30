package org.purplish.app.ui

import android.graphics.RectF
import android.util.DisplayMetrics
import android.util.Log
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.displayCutout
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.systemBars
import androidx.compose.foundation.layout.union
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.material3.Text
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Row
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.SideEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalWindowInfo
import androidx.compose.ui.semantics.LiveRegionMode
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.liveRegion
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.LayoutDirection
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import org.purplish.app.stage.PhoneKind
import org.purplish.app.stage.PhoneSpec
import org.purplish.app.stage.Stage
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt
import kotlinx.coroutines.delay

/** Where the phone's body goes, in pixels: Stage3DView.target and PhoneView.realLayout in ui/Sources. */
class StageRoom(val width: Float, val height: Float, val top: Float, val bottom: Float, val left: Float, val right: Float,
                private val metrics: DisplayMetrics) {
    private val dp = metrics.density
    /** Pixels in a mm of this screen. What the device says of its pixels is at times nonsense: then by its density. */
    private val mm = ((metrics.xdpi + metrics.ydpi) / 2).let { if (it in 0.75f * 160 * dp..1.35f * 160 * dp) it else 160 * dp } / 25.4f
    private val safe = width - left - right

    /** fit: as big as there is room for, but no bigger than the real thing; else always real size, and what does not fit
     *  runs off the top. */
    fun real(spec: PhoneSpec, fit: Boolean): RectF {
        val k0 = min(mm, (safe - 8 * dp) / (spec.bodyW + 2))
        val gaps = max(bottom, 8 * dp) + max(top, 8 * dp) + 56 * dp
        val pad = fit || width >= 600 * dp && (0.7f + spec.bodyH) * k0 <= height - gaps
        val foot = if (fit) max(bottom - 12 * dp, 8 * dp) else if (pad) max(bottom, 8 * dp) + 8 * dp else 6 * dp + bottom
        val head = if (fit) max(top, 8 * dp) + 8 * dp else if (pad) max(top, 8 * dp) + 48 * dp else top + 6 * dp
        val room = height - foot - head
        val shown = 0.7f + spec.bodyH   // 0.7: the Sleep/Wake button stands out
        val trim = if (pad || spec.pad) 0f else (shown - room / k0).coerceIn(0f, 5f)
        val k = min(k0, room / (shown - trim))
        val h = spec.bodyH * k
        val y = if (pad) head + max(0f, room - h) * (if (fit) 1f else 0.5f) else height - foot - h
        val x = left + (safe - spec.bodyW * k) / 2
        return RectF(x, y, x + spec.bodyW * k, y + h)
    }

    /** The picker: over its panel, which is this high. */
    fun picker(spec: PhoneSpec, panel: Int): RectF {
        val head = top + 12 * dp
        val foot = height - max(bottom, 0f) - PANEL_GAP * dp - panel - 12 * dp
        val h = max(120 * dp, min((foot - head) * 0.92f, (safe - 72 * dp) * spec.bodyH / spec.bodyW))
        val w = h * spec.bodyW / spec.bodyH
        val x = left + (safe - w) / 2
        val y = (head + foot - h) / 2
        return RectF(x, y, x + w, y + h)
    }

    companion object {
        /** dp under the picker's panel: a swipe up from the edge does not begin on its button. */
        const val PANEL_GAP = 8
        const val RESTORE_FOOT = 84
    }

    fun free(spec: PhoneSpec) = floating(spec, 30 * dp)

    /** While iOS is put on it: with a line and a button under it. */
    fun restore(spec: PhoneSpec) = floating(spec, RESTORE_FOOT * dp)

    private fun floating(spec: PhoneSpec, under: Float): RectF {
        val head = top + 50 * dp
        val foot = height - max(bottom, 10 * dp) - under
        val h = max(120 * dp, min((foot - head) * 0.88f, (safe - 80 * dp) * spec.bodyH / spec.bodyW))
        val w = h * spec.bodyW / spec.bodyH
        val x = left + (safe - w) / 2
        val y = (head + foot - h) / 2
        return RectF(x, y, x + w, y + h)
    }
}

/** The room there is in the whole window. */
@Composable
fun rememberRoom(): StageRoom {
    val density = LocalDensity.current
    val cut = WindowInsets.displayCutout.union(WindowInsets.systemBars)
    val size = LocalWindowInfo.current.containerSize
    val metrics = LocalContext.current.resources.displayMetrics
    return StageRoom(size.width.toFloat(), size.height.toFloat(), cut.getTop(density).toFloat(), cut.getBottom(density).toFloat(),
        cut.getLeft(density, LayoutDirection.Ltr).toFloat(), cut.getRight(density, LayoutDirection.Ltr).toFloat(), metrics)
}

/** The 3D view, for as long as the app is up: its first frame takes long. null: this device cannot do it (then the flat screen is shown). */
@Composable
fun rememberStage(model: AppModel): StageView? {
    val context = LocalContext.current
    val view = remember {
        try {
            model.stageBegins()
            StageView(context, model.core, model::press).also { v ->
                v.stage.onFirstFrame = { v.ready = true; model.stageWorks() }
            }
        } catch (e: Throwable) {   // no OpenGL ES 3 to speak of, or a library that does not load
            Log.e("PurplishStage", "no 3D view", e)
            model.stageWorks()   // the app goes on: nothing to count
            null
        }
    }
    if (view == null) SideEffect { model.stageFailed = true }
    DisposableEffect(view) { onDispose { view?.destroy() } }
    return view
}

/** The running phone in 3D. */
@Composable
fun StagePhone(model: AppModel, view: StageView, kind: PhoneKind, ios: Ios?, page: PhonePage, status: Status?,
               panel: Pair<Int, Int>, deaths: Int, openMenu: () -> Unit) {
    val density = LocalDensity.current
    val cut = WindowInsets.displayCutout
    val room = rememberRoom()
    Box(Modifier.fillMaxSize()) {
        DisposableEffect(view, panel, deaths) {
            view.openScreen(panel.first, panel.second)
            onDispose { view.closeScreen() }
        }
        val free = model.display == "free"
        val body = if (free) room.free(kind.spec) else room.real(kind.spec, model.display == "fit")
        val look = model.lookOf(kind)
        // The logo stays behind the first pictures of iOS, which can take a moment to get here; a phone that is only looked
        // at again never shows it.
        val logo = remember(deaths) { mutableStateOf(false) }
        SideEffect {
            if (page !is PhonePage.Live) logo.value = page is PhonePage.Waiting && page.logo
            view.stage.art(if (logo.value && ios != null) model.artOf(ios) else null)
            view.show(if (free) Stage.Mode.FREE else Stage.Mode.PHONE, Stage.Place(kind.spec, look.model, body))
            view.stage.light(page is PhonePage.Live)
            view.stage.simulateLcd(model.lcd)
            view.stage.guestHz = model.guestHz(ios?.version ?: "")
            view.stage.silent(model.silent)
        }
        // The parts for TalkBack: places without a touch of their own, the view under them has that.
        val k = body.width() / kind.spec.bodyW
        val left = body.left + (body.width() - kind.spec.screenW * k) / 2
        val screen = RectF(left, body.top + kind.spec.screenTop * k, left + kind.spec.screenW * k,
            body.top + (kind.spec.screenTop + kind.spec.screenH) * k)
        fun at(r: RectF) = Modifier.offset { IntOffset(r.left.roundToInt(), r.top.roundToInt()) }
            .size(with(density) { r.width().toDp() }, with(density) { r.height().toDp() })
        Box(at(screen).semantics {
            contentDescription = if (page is PhonePage.Waiting) page.text else "iOS screen"
            liveRegion = LiveRegionMode.Polite
        })
        val home = kind.spec.homeD * k / 2
        val homeY = body.top + kind.spec.homeY * k
        Box(at(RectF(body.centerX() - home, homeY - home, body.centerX() + home, homeY + home))
            .keyFor(model, Core.HOME, "Home", twice = true))
        var keys by remember { mutableStateOf<List<Triple<Int, String, RectF>>>(emptyList()) }
        LaunchedEffect(body, look, view.ready) {
            for (i in 1..12) {   // until the phone has come to rest
                delay(400)
                val now = listOf(Core.POWER to "Sleep/Wake", Core.VOLUME_UP to "Volume up", Core.VOLUME_DOWN to "Volume down")
                    .mapNotNull { (b, name) -> view.stage.keyBounds(b)?.let { Triple(b, name, it) } }
                if (now == keys && view.ready) break
                keys = now
            }
            Log.d("PurplishStage", "screen ${view.stage.screenBounds()?.toShortString()}, its place for TalkBack ${screen.toShortString()}")
        }
        for ((button, name, r) in keys) {
            val less = with(density) { 12.dp.toPx() }
            Box(at(RectF(r).apply { inset(-less, -less) }).keyFor(model, button, name, twice = false))
        }

        if (page is PhonePage.Ended) Box(if (free) Modifier.align(Alignment.Center).size(320.dp, 420.dp) else at(screen)) {
            Cover(model, page)
        } else if (page is PhonePage.Live && status != null && (model.showFps || model.showMonitor)) Box(Modifier.windowInsetsPadding(cut)) {
            Badge(model, status)
        }
        Row(Modifier.align(Alignment.TopEnd).windowInsetsPadding(cut).padding(top = 8.dp, end = 16.dp),
            Arrangement.spacedBy(10.dp)) {
            MenuKey(openMenu)
            // Real Size on a short display: the phone's own button is beyond the edge.
            if (model.display == "real" && body.top < cut.getTop(density)) SleepKey(model)
        }
        if (free) Text("Drag to turn · Pinch to zoom · Double-tap to reset", Modifier.align(Alignment.BottomCenter)
            .windowInsetsPadding(cut).padding(bottom = 10.dp), color = Color.White.copy(alpha = 0.45f), fontSize = 12.sp)
    }
}
