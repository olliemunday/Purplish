package org.purplish.app.ui

import android.text.format.Formatter
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material.icons.automirrored.filled.KeyboardArrowRight
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.heading
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import androidx.compose.foundation.selection.toggleable

/** 780 MB, 1.2 GB: as Android writes sizes. */
@Composable
fun size(bytes: Long): String = Formatter.formatShortFileSize(LocalContext.current, bytes)

/** Large text: what sits beside a title goes under it. */
@Composable
fun largeText(): Boolean = LocalDensity.current.fontScale > 1.3f

/**
 * A screen with a title, an optional way back and an optional button that stays at the bottom. The content scrolls and
 * is no wider than a page of text, whatever the window is.
 */
@Composable
fun Page(title: String, onBack: (() -> Unit)? = null, subtitle: String = "", bottom: (@Composable () -> Unit)? = null,
         content: @Composable ColumnScope.() -> Unit) {
    Surface(Modifier.fillMaxSize(), color = MaterialTheme.colorScheme.background) {
        Column(Modifier.windowInsetsPadding(WindowInsets.safeDrawing), horizontalAlignment = Alignment.CenterHorizontally) {
            val scroll = rememberScrollState()
            Column(Modifier.weight(1f).fillMaxWidth().verticalScroll(scroll),
                horizontalAlignment = Alignment.CenterHorizontally) {
                Column(Modifier.widthIn(max = 600.dp).fillMaxWidth().padding(horizontal = 16.dp)) {
                    if (onBack != null) {
                        IconButton(onBack, Modifier.padding(top = 8.dp).offset(x = (-4).dp)) {
                            Icon(Icons.AutoMirrored.Filled.ArrowBack, "Back")
                        }
                    } else Spacer(Modifier.height(24.dp))
                    Text(title, Modifier.padding(start = 8.dp, top = 8.dp, end = 8.dp).semantics { heading() },
                        style = MaterialTheme.typography.headlineMedium)
                    if (subtitle.isNotEmpty()) Text(subtitle, Modifier.padding(horizontal = 8.dp, vertical = 4.dp),
                        style = MaterialTheme.typography.bodyLarge, color = MaterialTheme.colorScheme.onSurfaceVariant)
                    Spacer(Modifier.height(16.dp))
                    content()
                    Spacer(Modifier.height(32.dp))
                }
            }
            if (bottom != null) Box(Modifier.widthIn(max = 600.dp).fillMaxWidth().padding(16.dp, 8.dp, 16.dp, 16.dp)) {
                bottom()
            }
        }
    }
}

/** Rows that belong together, with a heading above and a note below. */
@Composable
fun Section(header: String = "", footer: String = "", content: @Composable ColumnScope.() -> Unit) {
    Column(Modifier.fillMaxWidth().padding(bottom = 24.dp)) {
        if (header.isNotEmpty()) Text(header, Modifier.padding(start = 16.dp, bottom = 8.dp).semantics { heading() },
            style = MaterialTheme.typography.titleSmall, color = MaterialTheme.colorScheme.onSurfaceVariant)
        Surface(shape = RoundedCornerShape(16.dp), color = MaterialTheme.colorScheme.surfaceContainer) {
            Column(Modifier.fillMaxWidth(), content = content)
        }
        if (footer.isNotEmpty()) Note(footer, Modifier.padding(start = 16.dp, end = 16.dp, top = 8.dp))
    }
}

@Composable
fun Divide() = HorizontalDivider(Modifier.padding(start = 16.dp), color = MaterialTheme.colorScheme.outlineVariant)

@Composable
fun Note(text: String, modifier: Modifier = Modifier, color: Color = Color.Unspecified) {
    Text(text, modifier, style = MaterialTheme.typography.bodyMedium,
        color = if (color == Color.Unspecified) MaterialTheme.colorScheme.onSurfaceVariant else color)
}

/**
 * One row: a title, a second line, something at the end (a button, a size), an arrow when a tap opens a page. extra
 * goes under the texts (a progress bar). With large text what is at the end moves under them too, unless it stays:
 * a switch or a mark, which does not grow with the text.
 */
@Composable
fun Line(title: String, second: String = "", modifier: Modifier = Modifier, onClick: (() -> Unit)? = null,
         clickLabel: String? = null, opens: Boolean = false, titleColor: Color = Color.Unspecified,
         secondColor: Color = Color.Unspecified, extra: (@Composable () -> Unit)? = null,
         endStays: Boolean = false, end: (@Composable () -> Unit)? = null) {
    val large = largeText() && !endStays
    Row(modifier.fillMaxWidth()
        .then(if (onClick != null) Modifier.clickable(onClickLabel = clickLabel, role = Role.Button, onClick = onClick)
              else Modifier)
        .heightIn(min = 56.dp).padding(horizontal = 16.dp, vertical = 12.dp),
        verticalAlignment = Alignment.CenterVertically) {
        Column(Modifier.weight(1f)) {
            Text(title, style = MaterialTheme.typography.bodyLarge, color = titleColor)
            if (second.isNotEmpty()) Note(second, color = secondColor)
            extra?.invoke()
            if (large && end != null) Box(Modifier.padding(top = 8.dp)) { end() }
        }
        if (!large && end != null) {
            Spacer(Modifier.width(12.dp))
            end()
        }
        if (opens) Icon(Icons.AutoMirrored.Filled.KeyboardArrowRight, null, Modifier.padding(start = 8.dp),
            tint = MaterialTheme.colorScheme.outline)
    }
}

/** A row that is a switch: the whole row turns it. */
@Composable
fun SwitchLine(title: String, checked: Boolean, onChange: (Boolean) -> Unit, second: String = "") {
    Line(title, second, Modifier.toggleable(checked, role = Role.Switch, onValueChange = onChange),
        endStays = true, end = { Switch(checked, null) })
}

/** The main thing a screen is for. */
@Composable
fun MainButton(text: String, onClick: () -> Unit, modifier: Modifier = Modifier, enabled: Boolean = true) {
    Button(onClick, modifier.fillMaxWidth().heightIn(min = 50.dp), enabled = enabled,
        contentPadding = PaddingValues(horizontal = 24.dp, vertical = 12.dp)) {
        Text(text, textAlign = TextAlign.Center)
    }
}

@Composable
fun OtherButton(text: String, onClick: () -> Unit, modifier: Modifier = Modifier) {
    OutlinedButton(onClick, modifier.fillMaxWidth().heightIn(min = 50.dp),
        colors = ButtonDefaults.outlinedButtonColors(contentColor = MaterialTheme.colorScheme.primary),
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outline.copy(alpha = 0.6f)),
        contentPadding = PaddingValues(horizontal = 24.dp, vertical = 12.dp)) {
        Text(text, textAlign = TextAlign.Center)
    }
}

/** Asks before something that cannot be taken back (or takes long to make again). */
@Composable
fun Confirm(title: String, text: String, yes: String, onYes: () -> Unit, onNo: () -> Unit, destructive: Boolean = true,
            no: String = "Cancel") {
    AlertDialog(onDismissRequest = onNo,
        title = { Text(title) },
        text = { Text(text, Modifier.verticalScroll(rememberScrollState())) },
        confirmButton = {
            TextButton({ onNo(); onYes() }, colors = if (destructive)
                ButtonDefaults.textButtonColors(contentColor = MaterialTheme.colorScheme.error)
                else ButtonDefaults.textButtonColors()) { Text(yes) }
        },
        dismissButton = if (no.isEmpty()) null else ({ TextButton(onNo) { Text(no) } }))
}
