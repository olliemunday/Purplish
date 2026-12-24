package org.purplish.app.ui

import androidx.compose.foundation.Canvas
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.unit.dp

/** The icon's rounded square: an iPhone's Home button. */
@Composable
fun HomeGlyph(color: Color, side: Int, modifier: Modifier = Modifier) {
    Canvas(modifier.size(side.dp)) {
        val w = size.width * 0.11f
        drawRoundRect(color, Offset(w / 2, w / 2), Size(size.width - w, size.height - w),
            CornerRadius(size.width * 0.22f), style = Stroke(w))
    }
}

/** Shown once: what this is, and where iOS comes from. */
@Composable
fun Welcome(model: AppModel) {
    Page("Purplish", bottom = { MainButton("Continue", model::welcome) }) {
        val words = Modifier.padding(horizontal = 8.dp)
        Text("Runs old iPhone, iPod touch and iPad software on this device.", words,
            style = MaterialTheme.typography.titleLarge)
        Spacer(Modifier.height(24.dp))
        Text("You bring your own iOS: pick an IPSW file you have, or have Purplish download one from Apple. " +
            "None comes with the app.", words, style = MaterialTheme.typography.bodyLarge)
        Spacer(Modifier.height(16.dp))
        Text("Each iOS takes a few gigabytes of space and some minutes to set up.", words,
            style = MaterialTheme.typography.bodyLarge)
        Spacer(Modifier.height(24.dp))
        Note("Purplish is not made or endorsed by Apple.", words)
    }
}
