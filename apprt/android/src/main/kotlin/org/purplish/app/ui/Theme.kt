package org.purplish.app.ui

import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Typography
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.sp

// Neutral greys and one accent, the icon's purple, for what can be pressed.

private val Dark = darkColorScheme(
    primary = Color(0xFFB9A0FF), onPrimary = Color(0xFF22104F),
    primaryContainer = Color(0xFF3A2C63), onPrimaryContainer = Color(0xFFE8DEFF),
    secondary = Color(0xFFB9A0FF), onSecondary = Color(0xFF22104F),
    secondaryContainer = Color(0xFF2C2C31), onSecondaryContainer = Color(0xFFECECEE),
    background = Color(0xFF0F0F11), onBackground = Color(0xFFECECEE),
    surface = Color(0xFF0F0F11), onSurface = Color(0xFFECECEE),
    surfaceVariant = Color(0xFF2A2A2F), onSurfaceVariant = Color(0xFFA6A6AE),
    surfaceTint = Color(0xFF0F0F11),
    surfaceContainerLowest = Color(0xFF0B0B0D), surfaceContainerLow = Color(0xFF18181B),
    surfaceContainer = Color(0xFF1C1C1F), surfaceContainerHigh = Color(0xFF242428),
    surfaceContainerHighest = Color(0xFF2E2E33),
    outline = Color(0xFF6C6C75), outlineVariant = Color(0xFF2E2E33),
    error = Color(0xFFFF8F85), onError = Color(0xFF4A0904),
)

private val Light = lightColorScheme(
    primary = Color(0xFF5B30C9), onPrimary = Color.White,
    primaryContainer = Color(0xFFE7DEFF), onPrimaryContainer = Color(0xFF22104F),
    secondary = Color(0xFF5B30C9), onSecondary = Color.White,
    secondaryContainer = Color(0xFFE9E9ED), onSecondaryContainer = Color(0xFF1A1A1E),
    background = Color(0xFFF3F3F5), onBackground = Color(0xFF1A1A1E),
    surface = Color(0xFFF3F3F5), onSurface = Color(0xFF1A1A1E),
    surfaceVariant = Color(0xFFE6E6EA), onSurfaceVariant = Color(0xFF55555E),
    surfaceTint = Color(0xFFF3F3F5),
    surfaceContainerLowest = Color.White, surfaceContainerLow = Color.White,
    surfaceContainer = Color.White, surfaceContainerHigh = Color.White,
    surfaceContainerHighest = Color(0xFFE6E6EA),
    outline = Color(0xFF7C7C85), outlineVariant = Color(0xFFE4E4E8),
    error = Color(0xFFB3261E), onError = Color.White,
)

private fun style(size: Int, line: Int, weight: FontWeight = FontWeight.Normal) =
    TextStyle(fontSize = size.sp, lineHeight = line.sp, fontWeight = weight)

/** One scale: 28 screen titles, 20 page titles, 16 text, 14 the second line and labels, 12 captions. */
private val Type = Typography(
    headlineMedium = style(28, 36, FontWeight.SemiBold),
    headlineSmall = style(24, 32, FontWeight.SemiBold),
    titleLarge = style(20, 28, FontWeight.SemiBold),
    titleMedium = style(16, 24, FontWeight.Medium),
    titleSmall = style(14, 20, FontWeight.Medium),
    bodyLarge = style(16, 24),
    bodyMedium = style(14, 20),
    bodySmall = style(12, 16),
    labelLarge = style(14, 20, FontWeight.Medium),
    labelMedium = style(12, 16, FontWeight.Medium),
    labelSmall = style(12, 16, FontWeight.Medium),
)

@Composable
fun PurplishTheme(dark: Boolean, content: @Composable () -> Unit) {
    MaterialTheme(colorScheme = if (dark) Dark else Light, typography = Type, content = content)
}
