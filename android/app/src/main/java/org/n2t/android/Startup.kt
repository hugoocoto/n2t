package org.n2t.android

import android.animation.ValueAnimator
import android.graphics.Canvas
import android.graphics.ComposeShader
import android.graphics.LinearGradient
import android.graphics.Paint
import android.graphics.Path
import android.graphics.PorterDuff
import android.graphics.RadialGradient
import android.graphics.Shader.TileMode.CLAMP
import androidx.compose.animation.core.CubicBezierEasing
import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.animate
import androidx.compose.animation.core.tween
import androidx.compose.foundation.background
import androidx.compose.foundation.focusGroup
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.*
import androidx.compose.ui.Modifier
import androidx.compose.ui.MotionDurationScale
import androidx.compose.ui.draw.drawWithCache
import androidx.compose.ui.focus.focusProperties
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.graphics.nativeCanvas
import androidx.compose.ui.graphics.toArgb
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.semantics.clearAndSetSemantics
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.dp
import androidx.core.graphics.ColorUtils.setAlphaComponent
import org.n2t.android.N2tTheme.Companion.MARK_HEIGHT
import org.n2t.android.N2tTheme.Companion.MARK_WIDTH

private const val DELAY_MS = 250
private const val SWEEP_MS = 1100
private const val FADE_MS = 180
private val easeInOut = CubicBezierEasing(0.42f, 0f, 0.58f, 1f)

@Composable
internal fun Startup(
    starting: Boolean, onFinished: () -> Unit,
    motionEnabled: Boolean = ValueAnimator.areAnimatorsEnabled(),
    content: @Composable () -> Unit
) {
    val scale = rememberCoroutineScope().coroutineContext[MotionDurationScale]
    val visible = starting && motionEnabled && scale?.scaleFactor != 0f
    // Keep the loaded page ready for the fade, but don't expose its actions through the logo.
    val page = if (visible) Modifier.clearAndSetSemantics {}
        .focusProperties { onEnter = { cancelFocusChange() } }.focusGroup() else Modifier
    Box(page) { content() }
    if (!starting) return
    if (!visible) {
        SideEffect(onFinished)
        return
    }

    val finish by rememberUpdatedState(onFinished)
    var offset by remember { mutableFloatStateOf(0f) }
    var opacity by remember { mutableFloatStateOf(1f) }
    LaunchedEffect(Unit) {
        val duration = SWEEP_MS + FADE_MS
        animate(0f, duration.toFloat(), animationSpec = tween(duration, DELAY_MS, LinearEasing)) { ms, _ ->
            offset = 320f * easeInOut.transform((ms / SWEEP_MS).coerceAtMost(1f))
            opacity = ((duration - ms) / FADE_MS).coerceAtMost(1f)
        }
        finish()
    }
    val colors = MaterialTheme.colorScheme
    Spacer(Modifier.fillMaxSize()
        .graphicsLayer { alpha = opacity }
        .background(colors.background)
        .semantics { contentDescription = "n2t" }
        .pointerInput(Unit) { awaitPointerEventScope { while (true) awaitPointerEvent() } }
        .drawWithCache {
            val width = (size.width * 0.2f).coerceIn(168.dp.toPx(), 264.dp.toPx())
                .coerceAtMost(minOf(size.width * 0.85f, size.height))
            val zoom = width / MARK_WIDTH
            val x = (size.width - width) / 2f
            val y = (size.height - MARK_HEIGHT * zoom) / 2f
            val halfWidth = minOf(width * 2.5f, size.width * 0.85f) / 2f
            val halfHeight = 65.dp.toPx() / 2f
            val horizon = y + MARK_HEIGHT * zoom * 0.94f - 32.dp.toPx() + halfHeight
            val halfLine = 1.dp.toPx() / 2f
            val slate = colors.secondary.toArgb()
            val rose = colors.primary.toArgb()
            val mark = StartupMark(slate, rose)
            val line = Paint().apply {
                shader = LinearGradient(-halfWidth, 0f, halfWidth, 0f,
                    intArrayOf(setAlphaComponent(slate, 0), setAlphaComponent(slate, 0x33),
                        setAlphaComponent(rose, 0x99), setAlphaComponent(slate, 0x33), setAlphaComponent(slate, 0)),
                    floatArrayOf(0f, 0.32f, 0.5f, 0.68f, 1f), CLAMP)
            }
            val glow = Paint().apply {
                // CSS radial-gradient defaults to farthest-corner. Its 70% stop is 0.7 * sqrt(2).
                shader = RadialGradient(0f, 0f, 0.9899495f, setAlphaComponent(rose, 0x12),
                    setAlphaComponent(rose, 0), CLAMP)
            }
            onDrawBehind {
                val canvas = drawContext.canvas.nativeCanvas
                canvas.save()
                canvas.translate(size.width / 2f, horizon)
                canvas.save()
                canvas.scale(halfWidth, halfHeight)
                canvas.drawRect(-1f, -1f, 1f, 1f, glow)
                canvas.restore()
                canvas.drawRect(-halfWidth, -halfLine, halfWidth, halfLine, line)
                canvas.restore()
                canvas.save()
                canvas.translate(x, y)
                canvas.scale(zoom, zoom)
                mark.draw(canvas, offset)
                canvas.restore()
            }
        })
}

private class StartupMark(slate: Int, rose: Int) {
    private val letterPath = N2tTheme.letters
    private val twoPath = N2tTheme.two
    private val light = LinearGradient(-40f, 0f, 0f, 0f,
        intArrayOf(0x00ffffff, 0x52ffffff, 0x00ffffff), null, CLAMP)

    // SRC_ATOP keeps the mask's alpha even as the light moves across the reflection.
    private fun fill(color: Int, mirror: Boolean): Paint {
        val base = if (mirror) {
            LinearGradient(0f, MARK_HEIGHT.toFloat(), 0f, 0f,
                intArrayOf(setAlphaComponent(color, 0x66), setAlphaComponent(color, 0x22), setAlphaComponent(color, 0)),
                floatArrayOf(0.13f, 0.33f, 0.64f), CLAMP)
        } else LinearGradient(0f, 0f, 0f, 1f, color, color, CLAMP)
        return Paint().apply { shader = ComposeShader(base, light, PorterDuff.Mode.SRC_ATOP) }
    }

    private val letters = fill(slate, false)
    private val two = fill(rose, false)
    private val mirroredLetters = fill(slate, true)
    private val mirroredTwo = fill(rose, true)

    fun draw(canvas: Canvas, offset: Float) {
        paint(canvas, letterPath, letters, offset)
        paint(canvas, twoPath, two, offset)
        // The flipped CSS box starts at 88% of the original height.
        canvas.translate(0f, 1.88f * MARK_HEIGHT)
        canvas.scale(1f, -1f)
        paint(canvas, letterPath, mirroredLetters, offset)
        paint(canvas, twoPath, mirroredTwo, offset)
    }

    private fun paint(canvas: Canvas, path: Path, fill: Paint, offset: Float) {
        canvas.save()
        canvas.clipPath(path)
        // SVG skewX(-20deg) and translateX leave the vertical mask unchanged.
        canvas.skew(-0.36397022f, 0f)
        canvas.translate(offset, 0f)
        canvas.drawPaint(fill)
        canvas.restore()
    }
}
