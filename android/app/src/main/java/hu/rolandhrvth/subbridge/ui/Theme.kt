package hu.rolandhrvth.subbridge.ui

import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.graphics.Color

data class Palette(val bg: Color, val surface: Color, val surface2: Color, val line: Color, val text: Color,
                   val muted: Color, val accent: Color, val accentInk: Color, val ok: Color, val warn: Color, val dark: Boolean)

// 2.0 "clean pro": graphite neutrals and one blue accent, the same as the desktop app and the phone page
val DarkPalette = Palette(Color(0xFF0D0E10), Color(0xFF16171A), Color(0xFF1E2024), Color(0xFF26292E), Color(0xFFE9EAED),
    Color(0xFF8A8F99), Color(0xFF4C8DFF), Color(0xFFFFFFFF), Color(0xFF3CCF7A), Color(0xFFE8A33D), true)
val LightPalette = Palette(Color(0xFFF6F7F9), Color(0xFFFFFFFF), Color(0xFFF1F3F6), Color(0xFFE3E6EB), Color(0xFF16181D),
    Color(0xFF667085), Color(0xFF2F6BFF), Color(0xFFFFFFFF), Color(0xFF12A150), Color(0xFFC27C0E), false)

val LocalPalette = staticCompositionLocalOf { DarkPalette }

/** Same speaker hue order as the desktop app and the web page. */
private val HUES = floatArrayOf(38f, 205f, 140f, 330f, 265f, 15f, 175f, 85f, 300f, 230f)
private val assigned = mutableMapOf<String, Float>()
fun speakerColor(name: String, dark: Boolean): Color {
    val k = name.lowercase()
    val h = assigned.getOrPut(k) { HUES.firstOrNull { it !in assigned.values } ?: HUES[assigned.size % HUES.size] }
    return Color.hsl(h, if (dark) 0.75f else 0.65f, if (dark) 0.66f else 0.36f)
}

@Composable
fun SubBridgeTheme(dark: Boolean, content: @Composable () -> Unit) {
    val p = if (dark) DarkPalette else LightPalette
    val scheme = if (dark) darkColorScheme(primary = p.accent, onPrimary = p.accentInk, background = p.bg, surface = p.surface,
        onBackground = p.text, onSurface = p.text, surfaceVariant = p.surface2, outline = p.line)
    else lightColorScheme(primary = p.accent, onPrimary = p.accentInk, background = p.bg, surface = p.surface,
        onBackground = p.text, onSurface = p.text, surfaceVariant = p.surface2, outline = p.line)
    androidx.compose.runtime.CompositionLocalProvider(LocalPalette provides p) {
        MaterialTheme(colorScheme = scheme, content = content)
    }
}
