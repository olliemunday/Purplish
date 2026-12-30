package org.purplish.app.ui

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.core.Animatable
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.slideInVertically
import androidx.compose.animation.slideOutVertically
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.RowScope
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.displayCutout
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Settings
import androidx.compose.material3.Icon
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.StrokeJoin
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.graphics.vector.addPathNodes
import androidx.compose.ui.input.nestedscroll.NestedScrollConnection
import androidx.compose.ui.input.nestedscroll.NestedScrollSource
import androidx.compose.ui.input.nestedscroll.nestedScroll
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.paneTitle
import androidx.compose.ui.semantics.selected
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.Velocity
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import kotlin.math.roundToInt
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch

/** The sheet's signs, drawn here on 24 x 24 as the iPhone app's symbols look. */
private fun sign(path: String) = ImageVector.Builder("", 24.dp, 24.dp, 24f, 24f)
    .addPath(addPathNodes(path), stroke = SolidColor(Color.White), strokeLineWidth = 1.8f,
        strokeLineCap = StrokeCap.Round, strokeLineJoin = StrokeJoin.Round).build()

private object Signs {
    val display = mapOf(
        "fit" to sign("M4 4L10 10M10 5.5V10H5.5M20 20L14 14M14 18.5V14H18.5"),
        "real" to sign("M8.5 2.5H15.5A2 2 0 0 1 17.5 4.5V19.5A2 2 0 0 1 15.5 21.5H8.5A2 2 0 0 1 6.5 19.5V4.5" +
            "A2 2 0 0 1 8.5 2.5ZM10.5 18.7H13.5"),
        "free" to sign("M14 16.4C18.4 16 21.5 14.2 21.5 12C21.5 9.5 17.3 7.5 12 7.5S2.5 9.5 2.5 12C2.5 14 5.2 15.7 9 16.3" +
            "M6.8 13.6L9.3 16.3L6.4 18.6M16.4 10C16 5.6 14.2 2.5 12 2.5C9.5 2.5 7.5 6.7 7.5 12S9.5 21.5 12 21.5" +
            "C14 21.5 15.7 18.8 16.3 15"),
        "adaptive" to sign("M10 10L4 4M4 8.5V4H8.5M14 14L20 20M20 15.5V20H15.5"))
    val power = sign("M12 3V12M7.3 6.2A8 8 0 1 0 16.7 6.2")
    val sleep = sign("M12 2.5A9.5 9.5 0 1 1 12 21.5A9.5 9.5 0 1 1 12 2.5ZM12 7V12M9.3 8.9A4.5 4.5 0 1 0 14.7 8.9")
    val quieter = sign("M4 9.5V14.5H7.5L12 18.5V5.5L7.5 9.5ZM15.5 12H21")
    val louder = sign("M4 9.5V14.5H7.5L12 18.5V5.5L7.5 9.5ZM15.5 12H21M18.25 9.25V14.75")
    val silent = sign("M6 17H18C16.8 15.8 16.5 14.5 16.5 10.5C16.5 7.5 14.6 5.5 12 5.5S7.5 7.5 7.5 10.5" +
        "C7.5 14.5 7.2 15.8 6 17ZM10.2 19.5A2 2 0 0 0 13.8 19.5M4 4L20 20")
    val install = sign("M8.5 9H6.5A1.5 1.5 0 0 0 5 10.5V19A1.5 1.5 0 0 0 6.5 20.5H17.5A1.5 1.5 0 0 0 19 19V10.5" +
        "A1.5 1.5 0 0 0 17.5 9H15.5M12 2.5V15M8.5 11.5L12 15L15.5 11.5")
}

/**
 * The running device's options as rows of round buttons, as DeviceMenuSheet in ui/Sources/Phone.swift has them: how the
 * phone is shown, the keys when they are hidden, then sound, apps, power and settings. Volume and Silent leave the
 * sheet open; everything else closes it, and so do a tap outside and a pull down.
 */
@Composable
fun PhoneMenu(model: AppModel, open: Boolean, page: PhonePage, close: () -> Unit, onInstall: () -> Unit,
              onShutDown: () -> Unit) {
    val scope = rememberCoroutineScope()   // not the sheet's own: a key is let go after the sheet has closed
    AnimatedVisibility(open, enter = fadeIn(), exit = fadeOut()) {
        Box(Modifier.fillMaxSize().background(Color(0x66000000)).semantics { contentDescription = "Close" }
            .clickable(remember { MutableInteractionSource() }, null, onClick = close))
    }
    Box(Modifier.fillMaxSize(), Alignment.BottomCenter) {
        AnimatedVisibility(open, enter = slideInVertically { it }, exit = slideOutVertically { it }) {
            Sheet(close) {
                if (!model.stageFailed) {
                    Circles {
                        displays.forEach { (value, title) ->
                            Circle(title, Signs.display.getValue(value), model.display == value) {
                                model.display(value)
                                close()
                            }
                        }
                    }
                    Box(Modifier.fillMaxWidth().size(1.dp).background(Color.White.copy(alpha = 0.14f)))
                }
                if ((model.hideButtons || model.display == "real") && page is PhonePage.Live) Circles {
                    Circle("Sleep/Wake", Signs.sleep) { scope.tap(model, Core.POWER); close() }
                    Circle("Volume Down", Signs.quieter) { scope.tap(model, Core.VOLUME_DOWN) }
                    Circle("Volume Up", Signs.louder) { scope.tap(model, Core.VOLUME_UP) }
                }
                Circles {
                    Circle("Silent", Signs.silent, model.silent) { model.toggleSilent() }
                    Circle("Install App", Signs.install, enabled = page is PhonePage.Live, onClick = onInstall)
                    // Always here, whatever state iOS is in: the way back to the devices.
                    Circle("Shut Down", Signs.power, onClick = onShutDown)
                    Circle("Settings", Icons.Outlined.Settings) { close(); model.push("settings") }
                }
            }
        }
    }
}

private fun CoroutineScope.tap(model: AppModel, button: Int) = launch {
    model.press(button, true)
    delay(100)
    model.press(button, false)
}

/** As tall as its rows, scrolls where the display is shorter. */
@Composable
private fun Sheet(close: () -> Unit, content: @Composable () -> Unit) {
    val scope = rememberCoroutineScope()
    val down = remember { Animatable(0f) }
    val far = with(LocalDensity.current) { 72.dp.toPx() }
    val pull = remember(far) {
        object : NestedScrollConnection {
            fun move(by: Float): Offset {
                val to = (down.value + by).coerceAtLeast(0f)
                val moved = to - down.value
                scope.launch { down.snapTo(to) }
                return Offset(0f, moved)
            }
            override fun onPreScroll(available: Offset, source: NestedScrollSource) =
                if (available.y < 0 && down.value > 0) move(available.y) else Offset.Zero
            override fun onPostScroll(consumed: Offset, available: Offset, source: NestedScrollSource) =
                if (available.y > 0 && source == NestedScrollSource.UserInput) move(available.y) else Offset.Zero
            override suspend fun onPreFling(available: Velocity): Velocity {
                if (down.value == 0f) return Velocity.Zero
                if (down.value > far || available.y > 1500) close() else down.animateTo(0f)
                return available
            }
        }
    }
    val shape = RoundedCornerShape(topStart = 28.dp, topEnd = 28.dp)
    Column(Modifier.offset { IntOffset(0, down.value.roundToInt()) }
        .widthIn(max = 520.dp).fillMaxWidth().clip(shape).background(Color(0xFA1C1C1F))
        .semantics { paneTitle = "Menu" }
        .pointerInput(Unit) { detectTapGestures {} }   // a tap inside is not one outside
        .windowInsetsPadding(WindowInsets.displayCutout)
        .nestedScroll(pull).verticalScroll(rememberScrollState())
        .padding(start = 16.dp, end = 16.dp, top = 8.dp, bottom = 28.dp),
        Arrangement.spacedBy(22.dp), Alignment.CenterHorizontally) {
        Box(Modifier.size(36.dp, 5.dp).background(Color.White.copy(alpha = 0.3f), CircleShape))
        content()
    }
}

@Composable
private fun Circles(content: @Composable RowScope.() -> Unit) =
    Row(Modifier.widthIn(max = 460.dp).fillMaxWidth(), Arrangement.spacedBy(4.dp), Alignment.Top, content)

/** A round button with its name under it. selected: filled white; null where there is nothing to select. */
@Composable
private fun RowScope.Circle(title: String, sign: ImageVector, chosen: Boolean? = null, enabled: Boolean = true,
                            onClick: () -> Unit) {
    val lit = chosen == true
    Column(Modifier.weight(1f).alpha(if (enabled) 1f else 0.4f).clip(RoundedCornerShape(16.dp))
        .clickable(enabled, role = Role.Button, onClick = onClick)
        .semantics(mergeDescendants = true) { if (chosen != null) selected = chosen },
        Arrangement.spacedBy(8.dp), Alignment.CenterHorizontally) {
        Box(Modifier.size(58.dp).background(if (lit) Color.White else Color.White.copy(alpha = 0.14f), CircleShape),
            Alignment.Center) {
            Icon(sign, null, Modifier.size(25.dp), tint = if (lit) Color.Black else Color.White)
        }
        Text(title, color = Color.White, fontSize = 12.sp, lineHeight = 15.sp, textAlign = TextAlign.Center)
    }
}
