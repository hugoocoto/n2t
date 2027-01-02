package org.n2t.android

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Paint
import android.graphics.Path
import android.graphics.Rect
import android.graphics.RectF
import android.graphics.Typeface
import android.text.InputType
import android.view.HapticFeedbackConstants
import android.view.KeyCharacterMap
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.VelocityTracker
import android.view.ViewConfiguration
import android.view.inputmethod.EditorInfo
import android.widget.OverScroller
import java.nio.ByteBuffer
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.min
import kotlin.math.roundToInt

private const val USE_HARDWARE_CANVAS = true

internal enum class ScalePreset(val factor: Float) {
    SMALL(1.4f), NORMAL(2f), LARGE(2.5f), NATIVE(1f);

    companion object {
        fun defaultFor(density: Float) = if (density >= 2f) NORMAL else NATIVE
    }
}

internal class Output(val pixelWidth: Int, val pixelHeight: Int, val scale: Float) {
    val width = (pixelWidth / scale).roundToInt().coerceAtLeast(1)
    val height = (pixelHeight / scale).roundToInt().coerceAtLeast(1)
    val center get() = Cursor(pixelWidth / 2f, pixelHeight / 2f)
}

internal data class Cursor(val x: Float, val y: Float)
internal data class Zoom(val factor: Float = 1f, val panX: Float = 0f, val panY: Float = 0f)

internal fun normalizePaste(text: String) = text.replace("\r\n", "\n").replace('\r', '\n')

internal data class ClipboardTarget(val connection: Any, val writer: Any, val focus: Any,
                                    val root: Int, val epoch: Long)

internal class ClipboardUpdate(private val target: ClipboardTarget, utf8: ByteArray) {
    private val text = String(utf8, Charsets.UTF_8)

    fun deliver(current: ClipboardTarget?, focused: Boolean, readOnly: Boolean, write: (String) -> Unit) {
        if (!focused || readOnly || target != current) return
        try {
            write(text)
        } catch (_: Exception) {
            // Clipboard service failures must leave the viewer running.
        }
    }
}

internal inline fun handleBeforeIme(deviceId: Int, flags: Int, action: Int, code: Int,
                                    printing: Boolean, onDown: () -> Unit): Boolean {
    if (deviceId != KeyCharacterMap.VIRTUAL_KEYBOARD || flags and KeyEvent.FLAG_SOFT_KEYBOARD != 0 ||
        (action != KeyEvent.ACTION_DOWN && action != KeyEvent.ACTION_UP) ||
        (!printing && code != KeyEvent.KEYCODE_SPACE && code != KeyEvent.KEYCODE_ENTER &&
            code != KeyEvent.KEYCODE_NUMPAD_ENTER)) return false
    // Own both halves of the pair even if the viewer rejects the down.
    if (action == KeyEvent.ACTION_DOWN) onDown()
    return true
}

internal class ControlTarget(private val frame: Fit, private val writer: Any, private val focus: Any) {
    private fun matches(current: Fit?, generation: Any?, currentFocus: Any?) =
        focus === currentFocus && writer === generation && frame.matches(current)

    fun canReadClipboard(current: Fit?, generation: Any?, currentFocus: Any?, focused: Boolean, readOnly: Boolean) =
        focused && !readOnly && frame.inputEpoch != 0L && matches(current, generation, currentFocus)

    inline fun send(current: Fit?, generation: Any?, currentFocus: Any?, finish: () -> Boolean,
                    enqueue: (DesktopStamp?) -> Unit) {
        if (matches(current, generation, currentFocus) && finish()) enqueue(frame.stamp)
    }
}

// A redraw or a layout revision alone doesn't move the remote insertion point.
internal class ImeTarget {
    private var generation: Any? = null
    private var epoch = 0L
    private var root = 0
    private var token: Any? = null

    fun reset() { token = null }

    fun current(fit: Fit?, writer: Any?): Any? {
        if (writer == null || fit == null || fit.inputEpoch == 0L) {
            reset()
            return null
        }
        val next = fit.inputEpoch
        if (token == null || generation !== writer || epoch != next || root != fit.root) {
            generation = writer
            epoch = next
            root = fit.root
            token = Any()
        }
        return token
    }
}

internal class TabSwipe(private val start: Cursor, density: Float, private val up: (() -> Unit)? = null) {
    private val threshold = 48f * density
    var finished = false
        private set

    fun update(point: Cursor): Char? {
        if (finished) return null
        val dx = point.x - start.x
        val dy = abs(point.y - start.y)
        if (abs(dx) < threshold && dy < threshold) return null
        finished = true
        if (start.y - point.y >= abs(dx) * 1.5f) up?.invoke()
        if (abs(dx) < dy * 1.5f) return null
        return if (dx < 0) 'n' else 'p'
    }
}

internal class ScrollDelta(val dx: Float, val dy: Float) {
    val stops = (if (dx != 0f) 32 else 0) or (if (dy != 0f) 64 else 0)
}

internal fun scrollDelta(last: Cursor, point: Cursor, density: Float, slop: Int): ScrollDelta? {
    val dx = point.x - last.x
    val dy = point.y - last.y
    if (hypot(dx, dy) <= slop) return null
    val step = 32 * density
    return ScrollDelta(dx / step, dy / step)
}

// Points stay in contact order even if Android reorders the pointer indices.
internal abstract class ViewerGesture(val target: Fit, cursor: Cursor?, private val density: Float,
                                      private val slop: Int, private val directDrag: Boolean = false) {
    private enum class Motion { WAIT, ARMED, DRAG, CURSOR, SCROLL, PAN, PINCH, DONE }

    private val trackpad = cursor != null
    private var motion = Motion.WAIT
    private var origins = emptyList<Cursor>()
    val fingers get() = origins.size
    private var tap = true
    private var start = Cursor(0f, 0f)
    private var last = start
    private var touch = start
    private var span = 0f
    private var lastSpan = 0f
    private var swipe: TabSwipe? = null
    private var stops = 0
    private var point = cursor?.let(target::clamp) ?: start
    private var base = target
    private var zoom = target.zoom
    var flinging = false
        private set

    protected abstract fun pointer(point: Cursor, action: Int, button: Int): Boolean
    protected abstract fun scroll(point: Cursor, dx: Float, dy: Float, stops: Int)
    protected abstract fun transform(zoom: Zoom)
    protected abstract fun switchTab(suffix: Char)
    protected abstract fun openOverview(stamp: DesktopStamp)

    private fun stopMotion() {
        if (motion == Motion.DRAG) pointer(point, 2, 1)
        if (stops != 0) scroll(point, 0f, 0f, stops)
        stops = 0
    }

    fun arm(): Boolean {
        if (fingers != 1 || motion != Motion.WAIT || !tap) return false
        start = touch
        last = touch
        motion = Motion.ARMED
        return true
    }

    fun update(points: List<Cursor>): Cursor {
        val center = when (points.size) {
            1 -> points[0]
            2 -> Cursor((points[0].x + points[1].x) / 2, (points[0].y + points[1].y) / 2)
            else -> Cursor((points[0].x + points[1].x + points[2].x) / 3,
                (points[0].y + points[1].y + points[2].y) / 3)
        }
        if (motion == Motion.DONE || flinging) return center
        touch = center
        val distance = if (points.size == 2) points[0].distance(points[1]) else 0f
        if (tap && origins.indices.any { origins[it].distance(points[it]) > slop }) tap = false
        if (points.size > fingers) {
            stopMotion()
            tap = tap && motion == Motion.WAIT
            motion = Motion.WAIT
            origins = origins + points.drop(fingers)
            start = center
            last = center
            span = distance.coerceAtLeast(1f)
            if (!trackpad) point = center
            if (fingers == 2) base = target.withZoom(zoom)
            if (fingers == 3 && tap) swipe = TabSwipe(center, density) {
                target.stamp?.let(::openOverview)
            }
            return center
        }
        if (fingers == 3) {
            swipe?.update(center)?.let(::switchTab)
            if (swipe?.finished == true) tap = false
            return center
        }
        val spread = abs(distance - span)
        // Trackpad locks to the first gesture. Direct touch can transition from pan or scroll to pinch.
        val startPinch = spread > 2 * slop &&
            (!trackpad || motion == Motion.WAIT && spread > center.distance(start))
        if (fingers == 2 && (motion == Motion.PINCH || startPinch)) {
            if (motion == Motion.PAN) {
                // Clamping may have discarded part of the pan since the second finger landed.
                base = target.withZoom(zoom)
                start = last
                span = lastSpan.coerceAtLeast(1f)
            }
            stopMotion()
            motion = Motion.PINCH
            zoom = base.zoomAt(start, center, distance / span)
            transform(zoom)
            return center
        }
        if (motion == Motion.WAIT || motion == Motion.ARMED) {
            if (center.distance(start) <= slop) return center
            motion = when {
                motion == Motion.ARMED || directDrag && !trackpad && fingers == 1 && zoom.factor == 1f ->
                    if (pointer(point, 1, 1)) Motion.DRAG else Motion.DONE
                trackpad && fingers == 1 -> Motion.CURSOR
                !trackpad && zoom.factor > 1f -> Motion.PAN
                // Standalone scroll carries no coordinates, so position the pointer first.
                (!trackpad || target.root != 0) && !pointer(point, 0, 0) -> Motion.DONE
                else -> Motion.SCROLL
            }
        }
        if (motion == Motion.PAN) lastSpan = distance
        move(center)
        return center
    }

    private fun move(center: Cursor) {
        if (center == last) return
        val dx = center.x - last.x
        val dy = center.y - last.y
        when (motion) {
            Motion.DRAG, Motion.CURSOR -> {
                point = if (trackpad) target.clamp(Cursor(point.x + dx, point.y + dy)) else center
                pointer(point, 0, if (motion == Motion.DRAG) 1 else 0)
            }
            Motion.PAN -> {
                zoom = base.pan(zoom, dx, dy)
                transform(zoom)
            }
            Motion.SCROLL -> scrollDelta(last, center, density, 0)?.let {
                stops = stops or it.stops
                scroll(point, it.dx, it.dy, 0)
            }
            else -> Unit
        }
        last = center
    }

    val leftTap get() = motion == Motion.WAIT && tap && fingers == 1

    // The first lift ends the whole chord. Only a slide can outlive it.
    fun release(inTime: Boolean, speed: Float, minimum: Int): Boolean {
        if (flinging || motion == Motion.DONE) return false
        if (motion == Motion.ARMED || (motion == Motion.WAIT && tap && (fingers == 1 || inTime))) {
            val button = when {
                fingers == 3 -> 2
                fingers == 2 || motion == Motion.ARMED -> 3
                else -> 1
            }
            if (fingers > 1) point = target.clamp(start)
            if (pointer(point, 1, button)) pointer(point, 2, button)
        }
        if ((motion == Motion.PAN || motion == Motion.SCROLL) && speed > minimum) {
            flinging = true
            last = Cursor(0f, 0f)
        } else cancel()
        return flinging
    }

    fun frame(x: Int, y: Int, finished: Boolean) {
        if (!flinging) return
        move(Cursor(x.toFloat(), y.toFloat()))
        if (finished) cancel()
    }

    fun cancel(sendEnd: Boolean = true) {
        if (motion == Motion.DONE) return
        if (sendEnd) stopMotion()
        flinging = false
        motion = Motion.DONE
    }
}

private fun Cursor.distance(other: Cursor) = hypot(x - other.x, y - other.y)

internal class ViewerSurface(context: Context, private val status: (String, Boolean) -> Unit) :
    SurfaceView(context), SurfaceHolder.Callback {

    var client = NativeClient(this, status)
        private set

    // Only after the old worker has reported its final status. Never reuse its writer or painted fit.
    fun resetConnection() {
        check(client.viewerPhase == NativeClient.ViewerPhase.ERROR)
        inputConnection?.closeConnection()
        inputConnection = null
        cancelLocalInput()
        painted = null
        client = NativeClient(this, status)
        viewport = Viewport(viewport.output, cursor = if (trackpadMode) viewport.output?.center else null)
    }

    var onSwitchTab: ((Int, DesktopStamp) -> Boolean)? = null
    var onOpenOverview: ((DesktopStamp) -> Unit)? = null
    @Volatile var onDesktopStampChanged: (() -> Unit)? = null
    @Volatile var surfaceObserver: ((String, Long) -> Unit)? = null
    @Volatile var probeMarker: String? = null
    @Volatile var markerVisible = false
        private set
    val canvasColor = context.getColor(R.color.n2t_canvas)
    private val cursorInner = context.getColor(R.color.n2t_strong)
    private val inputTarget = ImeTarget()
    private var inputConnection: ViewerInputConnection? = null
    var ctrl = false
    private val mods get() = if (ctrl) 2 else 0
    data class Viewport(val output: Output? = null, val focus: Any? = null,
                        val zoom: Zoom = Zoom(), val cursor: Cursor? = null) {
        val ready get() = output != null
        val focused get() = ready && focus != null

        fun acceptsInput(desktop: Boolean, stamp: DesktopStamp?, painted: DesktopStamp?,
                         pointerRelease: Boolean = false): Boolean {
            if (!focused) return false
            if (!desktop) return true
            if (stamp == null || painted == null || stamp.epoch != painted.epoch) return false
            return stamp == painted || pointerRelease && stamp.revision.toULong() < painted.revision.toULong()
        }

        fun acceptsAction(originalFocus: Any, requested: DesktopStamp, painted: DesktopStamp?) =
            focused && focus === originalFocus && requested == painted

        // An owned sheet borrows Android focus without ending the host's input epoch.
        fun withFocus(resumed: Boolean, gained: Boolean, openingSheet: Boolean = false): Viewport {
            val next = when {
                !resumed -> null
                gained -> focus ?: Any()
                openingSheet -> focus
                else -> null
            }
            return if (next === focus) this else copy(focus = next)
        }
    }

    @Volatile var viewport = Viewport()
        private set(value) {
            field = value
            client.wake()
        }
    @Volatile private var painted: Fit? = null
    private var windowGeneration: Any? = null
    private val fit get() = painted?.takeIf { it.output === viewport.output }
    val presentedDesktop: DesktopStamp? get() = fit?.stamp
    private val density = resources.displayMetrics.density
    var scalePreset = ScalePreset.defaultFor(density)
        set(value) {
            if (value == field) return
            field = value
            viewport.output?.let { resize(it.pixelWidth, it.pixelHeight) }
        }
    var trackpadMode = false
        set(value) {
            if (value == field) return
            cancelGesture()
            field = value
            viewport = viewport.copy(cursor = if (value) viewport.output?.center else null)
        }

    fun resetZoom() {
        cancelGesture()
        viewport = viewport.copy(zoom = Zoom())
    }

    init {
        isFocusableInTouchMode = true
        contentDescription = "Remote session"
        holder.addCallback(this)
    }

    @Volatile private var hardwareCanvas = false
    @Volatile private var initialCanvas = true

    override fun surfaceCreated(holder: SurfaceHolder) {
        hardwareCanvas = USE_HARDWARE_CANVAS && isHardwareAccelerated
        initialCanvas = true
        viewport = viewport.copy()
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        resize(width, height)
    }

    private fun resize(width: Int, height: Int) {
        cancelGesture()
        if (width <= 0 || height <= 0) inputTarget.reset()
        val output = if (width > 0 && height > 0) Output(width, height, scalePreset.factor) else null
        val cleared = synchronized(client) {
            val hadStamp = painted?.stamp != null
            painted = null
            viewport = Viewport(output, viewport.focus,
                cursor = if (trackpadMode) output?.center else null)
            hadStamp
        }
        if (cleared) onDesktopStampChanged?.invoke()
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) = resize(0, 0)

    fun updateFocus(resumed: Boolean, gained: Boolean, openingSheet: Boolean = false) = synchronized(client) {
        if (!resumed) client.thumbnails.clear()
        if (!gained || !resumed) {
            windowGeneration = null
            ctrl = false
            // Queue gesture endings while the old viewport still has focus.
            cancelLocalInput()
        } else if (windowGeneration == null) windowGeneration = Any()
        val next = viewport.withFocus(resumed, gained, openingSheet)
        if (next !== viewport) viewport = next
    }

    private fun cancelLocalInput() {
        inputTarget.reset()
        cancelGesture()
    }

    override fun onFocusChanged(focused: Boolean, direction: Int, previouslyFocusedRect: Rect?) {
        super.onFocusChanged(focused, direction, previouslyFocusedRect)
        if (!focused) cancelLocalInput()
    }

    private val cursorPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        strokeJoin = Paint.Join.ROUND
        strokeWidth = 2f
    }
    private val arrow = Path().apply {
        moveTo(0f, 0f)
        lineTo(0f, 19f)
        lineTo(5f, 14f)
        lineTo(9f, 23f)
        lineTo(13f, 21f)
        lineTo(9f, 12f)
        lineTo(16f, 12f)
        close()
    }

    private fun lockCanvas(): Canvas? {
        if (!holder.surface.isValid) return null
        if (hardwareCanvas) {
            val canvas = try {
                debugTrace("SurfaceHolder.lockHardwareCanvas") { holder.lockHardwareCanvas() }
            } catch (_: IllegalStateException) {
                null
            }
            // Once a hardware frame has been recorded, retry on the same backend until teardown.
            if (canvas != null) {
                initialCanvas = false
                return canvas
            }
            if (!initialCanvas) return null
            hardwareCanvas = false
        }
        return debugTrace("SurfaceHolder.lockCanvas") { holder.lockCanvas() }
    }

    fun present(scene: Scene?, frame: Viewport, current: () -> Boolean,
                published: (DesktopStamp?) -> Unit): Boolean {
        fun valid() = frame.output === viewport.output && current()
        if (!valid()) return false
        val observe = if (BuildConfig.DEBUG && scene != null) surfaceObserver else null
        val lock = if (observe != null) System.nanoTime() else 0L
        val canvas = lockCanvas() ?: run {
            // Lifecycle changes wake the worker directly. Retry transient lock failures on vsync.
            if (holder.surface.isValid && valid()) postOnAnimation {
                if (frame === viewport) viewport = frame.copy()
            }
            return false
        }
        val locked = if (observe != null) System.nanoTime() else 0L
        val render: Long
        val renderedAt: Long
        val unlock: Long
        val rendered = try {
            canvas.drawColor(canvasColor)
            if (!valid()) return false
            render = if (observe != null) System.nanoTime() else 0L
            val fit = scene?.let { debugTrace("Scene.render") { it.render(canvas, frame) } }
            renderedAt = if (observe != null) System.nanoTime() else 0L
            fit?.also { bounds ->
                frame.cursor?.let {
                    val cursor = bounds.clamp(it)
                    val save = canvas.save()
                    canvas.translate(cursor.x, cursor.y)
                    // Keep the tip on the hit point even at the bottom and right edges.
                    canvas.scale(if (cursor.x + 17 * density > canvas.width) -density else density,
                        if (cursor.y + 24 * density > canvas.height) -density else density)
                    cursorPaint.style = Paint.Style.STROKE
                    cursorPaint.color = canvasColor
                    canvas.drawPath(arrow, cursorPaint)
                    cursorPaint.style = Paint.Style.FILL
                    cursorPaint.color = cursorInner
                    canvas.drawPath(arrow, cursorPaint)
                    canvas.restoreToCount(save)
                }
            }
            if (!valid()) {
                canvas.drawColor(canvasColor)
                return false
            }
            fit
        } finally {
            unlock = if (observe != null) System.nanoTime() else 0L
            debugTrace("SurfaceHolder.unlockCanvasAndPost") { holder.unlockCanvasAndPost(canvas) }
        }
        val unlocked = if (observe != null) System.nanoTime() else 0L
        val stamp = rendered?.stamp
        val changed = synchronized(client) {
            if (!valid()) return false
            val previous = painted?.stamp
            painted = rendered
            published(stamp)
            if (previous != stamp) onDesktopStampChanged else null
        }
        debugTrace("ViewerSurface.posted") {}
        if (BuildConfig.DEBUG) probeMarker?.let { markerVisible = scene?.renderedMarker(it) == true }
        if (observe != null && rendered != null) {
            observe("lock", lock)
            observe("locked", locked)
            observe("render", render)
            observe("rendered", renderedAt)
            observe("unlock", unlock)
            observe("unlocked", unlocked)
        }
        if (changed != null) post {
            if (onDesktopStampChanged === changed && frame.output === viewport.output && presentedDesktop == stamp)
                changed()
        }
        val active = gesture
        if (active != null && !active.target.matches(fit)) {
            post { if (gesture === active) cancelGesture() }
        }
        return true
    }

    override fun onCheckIsTextEditor() = true

    override fun onCreateInputConnection(info: EditorInfo): ViewerInputConnection {
        info.inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_AUTO_CORRECT
        info.imeOptions = EditorInfo.IME_FLAG_NO_EXTRACT_UI or EditorInfo.IME_FLAG_NO_PERSONALIZED_LEARNING or
            EditorInfo.IME_ACTION_DONE
        info.initialSelStart = 0
        info.initialSelEnd = 0
        return ViewerInputConnection(this).also { inputConnection = it }
    }

    private fun controlTarget(expected: DesktopStamp? = presentedDesktop): ControlTarget? = synchronized(client) {
        val frame = fit ?: return null
        if (!hasWindowFocus() || client.isReadOnly || frame.stamp != expected) return null
        ControlTarget(frame, client.inputGeneration ?: return null, viewport.focus ?: return null)
    }

    private inline fun ControlTarget.sendControl(enqueue: (DesktopStamp?) -> Unit) {
        synchronized(client) {
            if (hasWindowFocus()) send(fit, client.inputGeneration, viewport.focus,
                { inputConnection?.finishForControl() != false }, enqueue)
        }
    }

    fun clipboardTarget(): ClipboardTarget? {
        val frame = fit ?: return null
        if (frame.inputEpoch == 0L || !viewport.focused) return null
        return ClipboardTarget(client, client.inputGeneration ?: return null, windowGeneration ?: return null,
            frame.root, frame.inputEpoch)
    }

    fun receiveClipboard(update: ClipboardUpdate) {
        update.deliver(clipboardTarget(), isShown && hasWindowFocus(), client.isReadOnly) { text ->
            context.getSystemService(ClipboardManager::class.java)?.setPrimaryClip(ClipData.newPlainText("n2t", text))
        }
    }

    fun pasteClipboard(stamp: DesktopStamp? = presentedDesktop) {
        val target = controlTarget(stamp) ?: return
        fun allowed() = target.canReadClipboard(fit, client.inputGeneration, viewport.focus,
            hasWindowFocus(), client.isReadOnly)
        val clip = try {
            val clipboard = context.getSystemService(ClipboardManager::class.java) ?: return
            synchronized(client) {
                if (!allowed()) return
                clipboard.primaryClip
            }
        } catch (_: SecurityException) {
            return
        } ?: return
        if (clip.itemCount == 0) return
        val text = clip.getItemAt(0).text ?: return
        // Bound conversion by the protocol ceiling. JNI checks the negotiated UTF-8 byte limit.
        if (text.length > 16 * 1024 * 1024) return
        synchronized(client) { if (!allowed()) return }
        val value = normalizePaste(text.toString())
        if (value.isEmpty() || '\u0000' in value) return
        val bytes = value.toByteArray(Charsets.UTF_8)
        if (!client.isReadOnly) target.sendControl { stamp ->
            val window = windowGeneration ?: return@sendControl
            val queued = client.paste(bytes, stamp) { readOnly ->
                target.canReadClipboard(fit, client.inputGeneration, viewport.focus,
                    window === windowGeneration, readOnly)
            }
            if (queued) inputTarget.reset()
        }
    }

    fun toolbarKey(hid: Int, expected: DesktopStamp?) {
        controlTarget(expected)?.sendControl { stamp ->
            if (key(hid, mods, stamp) && hid in 79..82) inputConnection?.resetAfterToolbarArrow()
        }
    }

    fun toolbarSymbol(text: String, expected: DesktopStamp?) {
        controlTarget(expected)?.sendControl { stamp ->
            // Keep the IME's editable suffix in sync for the next Backspace.
            inputConnection?.commitText(text, 1) ?: commit(text, stamp)
        }
    }

    private fun key(hid: Int, modifiers: Int = mods, stamp: DesktopStamp? = presentedDesktop): Boolean {
        if (!client.key(hid, modifiers, stamp)) return false
        inputTarget.reset()
        return true
    }

    fun imeTarget(): Any? = synchronized(client) {
        val active = viewport.focused && isShown && hasFocus() && hasWindowFocus()
        inputTarget.current(fit, if (active) client.inputGeneration else null)
    }

    fun imeEdit(target: Any, before: Int, after: Int, text: String): Boolean {
        val frame = fit ?: return false
        if (target !== imeTarget() || !frame.matches(fit) || before < 0 || after < 0 ||
            '\u0000' in text) return false
        if (before == 0 && after == 0) return commit(text, frame.stamp)
        return client.editText(before, after, text.toByteArray(Charsets.UTF_8), frame.stamp)
    }

    private fun commit(text: String, stamp: DesktopStamp? = presentedDesktop): Boolean {
        if (text.isEmpty()) return true
        if ('\u0000' in text) return false
        val letter = text.singleOrNull()?.lowercaseChar()
        return when {
            text == "\n" || text == "\r" || text == "\r\n" -> key(40, mods, stamp)
            // The IME already discarded its suffix. Keep the target valid for key repeats.
            text == "\b" -> client.key(42, mods, stamp)
            text == "\t" -> key(43, mods, stamp)
            ctrl && text == " " -> key(44, mods, stamp)
            ctrl && letter != null && letter in 'a'..'z' -> key(4 + (letter - 'a'), mods, stamp)
            else -> client.editText(0, 0, text.toByteArray(Charsets.UTF_8), stamp)
        }
    }

    override fun dispatchKeyEventPreIme(event: KeyEvent): Boolean {
        // Gboard can swallow virtual keyboard downs and return only the ups.
        return handleBeforeIme(event.deviceId, event.flags, event.action, event.keyCode, event.isPrintingKey) {
            controlTarget()?.sendControl { onKeyDown(event.keyCode, event) }
        } || super.dispatchKeyEventPreIme(event)
    }

    override fun onKeyDown(code: Int, event: KeyEvent): Boolean {
        if (!hasWindowFocus()) return false
        return when (code) {
            KeyEvent.KEYCODE_DEL -> key(42)
            KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_NUMPAD_ENTER -> key(40)
            KeyEvent.KEYCODE_ESCAPE -> key(41)
            KeyEvent.KEYCODE_TAB -> key(43)
            KeyEvent.KEYCODE_DPAD_RIGHT -> key(79)
            KeyEvent.KEYCODE_DPAD_LEFT -> key(80)
            KeyEvent.KEYCODE_DPAD_DOWN -> key(81)
            KeyEvent.KEYCODE_DPAD_UP -> key(82)
            else -> {
                if (!event.isPrintingKey && code != KeyEvent.KEYCODE_SPACE) {
                    return super.onKeyDown(code, event)
                }
                if (event.isCtrlPressed && code in KeyEvent.KEYCODE_A..KeyEvent.KEYCODE_Z)
                    key(4 + code - KeyEvent.KEYCODE_A, 2)
                else if (code == KeyEvent.KEYCODE_SPACE && (event.isCtrlPressed || ctrl))
                    key(44, 2)
                else if (event.unicodeChar > 0) {
                    commit(String(Character.toChars(event.unicodeChar))).also { if (it) inputTarget.reset() }
                } else {
                    return super.onKeyDown(code, event)
                }
            }
        }
    }

    private val config = ViewConfiguration.get(context)
    private val scroller = OverScroller(context)
    private val velocity = VelocityTracker.obtain()
    private val ids = IntArray(3)
    @Volatile private var gesture: Gesture? = null

    private inner class Gesture(target: Fit) :
        ViewerGesture(target, viewport.cursor, density, config.scaledTouchSlop, client.directDrag), Runnable {
        override fun pointer(point: Cursor, action: Int, button: Int): Boolean {
            if (trackpadMode && viewport.cursor != point) viewport = viewport.copy(cursor = point)
            val sent = client.pointer(target.x(point.x), target.y(point.y), button, action, mods, target.stamp)
            if (sent && action == 1) inputTarget.reset()
            return sent
        }

        override fun scroll(point: Cursor, dx: Float, dy: Float, stops: Int) {
            client.scroll(dx, dy, mods, stops, target.x(point.x), target.y(point.y), target.stamp)
        }

        override fun transform(zoom: Zoom) {
            if (viewport.zoom != zoom) viewport = viewport.copy(zoom = zoom)
        }

        override fun switchTab(suffix: Char) {
            val stamp = target.stamp ?: return
            if (onSwitchTab?.invoke(if (suffix == 'n') 1 else -1, stamp) == true) {
                inputTarget.reset()
                performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
            }
        }

        override fun openOverview(stamp: DesktopStamp) {
            if (hasWindowFocus() && target.matches(fit)) onOpenOverview?.invoke(stamp)
        }

        fun fling(vx: Int, vy: Int) {
            if (!trackpadMode && target.zoom.factor > 1f) {
                val (x, y) = target.panLimit
                val (_, px, py) = viewport.zoom
                scroller.fling(0, 0, vx, vy, (-x - px).roundToInt(), (x - px).roundToInt(),
                    (-y - py).roundToInt(), (y - py).roundToInt())
            } else {
                scroller.fling(0, 0, vx, vy, Int.MIN_VALUE, Int.MAX_VALUE, Int.MIN_VALUE, Int.MAX_VALUE)
            }
            postOnAnimation(this)
        }

        override fun run() {
            if (gesture !== this) return
            if (!target.matches(fit) || !scroller.computeScrollOffset()) return cancelGesture()
            frame(scroller.currX, scroller.currY, scroller.isFinished)
            if (flinging) postOnAnimation(this) else cancelGesture()
        }
    }

    private val longPress = Runnable {
        val active = gesture ?: return@Runnable
        if (!active.target.matches(fit)) cancelGesture()
        else if (active.arm()) performHapticFeedback(HapticFeedbackConstants.LONG_PRESS)
    }

    fun cancelGesture() {
        val active = gesture ?: return
        gesture = null
        removeCallbacks(longPress)
        removeCallbacks(active)
        scroller.forceFinished(true)
        velocity.clear()
        // Desktop releases keep the initiating stamp. A standalone resize keeps the same root.
        active.cancel(active.target.stamp != null || active.target.root == fit?.root)
    }

    override fun performClick(): Boolean {
        super.performClick()
        return true
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        val action = event.actionMasked
        if (action == MotionEvent.ACTION_DOWN) {
            cancelGesture()
            val target = fit ?: return false
            if (!trackpadMode && !target.contains(event.x, event.y)) return false
            requestFocus()
            gesture = Gesture(target)
            postDelayed(longPress, ViewConfiguration.getLongPressTimeout().toLong())
        }
        val active = gesture ?: return true
        val down = action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN
        val up = action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP
        if (!active.target.matches(fit) || action == MotionEvent.ACTION_CANCEL ||
            event.flags and MotionEvent.FLAG_CANCELED != 0 || event.pointerCount > ids.size) {
            cancelGesture()
            return true
        }
        if (active.flinging) {
            if (down) cancelGesture()
            return true
        }
        if (event.pointerCount != active.fingers + (if (down) 1 else 0)) {
            cancelGesture()
            return true
        }
        if (down) {
            if (active.fingers > 0) removeCallbacks(longPress)
            ids[active.fingers] = event.getPointerId(event.actionIndex)
            velocity.clear()
        }
        val indices = IntArray(event.pointerCount) { event.findPointerIndex(ids[it]) }
        if (indices.any { it < 0 }) {
            cancelGesture()
            return true
        }
        for (sample in 0..event.historySize) {
            val current = sample == event.historySize
            val center = active.update(List(indices.size) {
                val i = indices[it]
                if (current) Cursor(event.getX(i), event.getY(i))
                else Cursor(event.getHistoricalX(i, sample), event.getHistoricalY(i, sample))
            })
            // Track the centroid, including the final sample before either finger lifts.
            val time = if (current) event.eventTime else event.getHistoricalEventTime(sample)
            val motion = MotionEvent.obtain(event.downTime, time,
                if (down) MotionEvent.ACTION_DOWN else MotionEvent.ACTION_MOVE, center.x, center.y, 0)
            velocity.addMovement(motion)
            motion.recycle()
        }
        if (up) {
            removeCallbacks(longPress)
            velocity.computeCurrentVelocity(1000, config.scaledMaximumFlingVelocity.toFloat())
            val vx = velocity.xVelocity
            val vy = velocity.yVelocity
            val inTime = event.eventTime - event.downTime <= ViewConfiguration.getTapTimeout()
            val click = active.leftTap
            if (active.release(inTime, hypot(vx, vy), config.scaledMinimumFlingVelocity)) {
                active.fling(vx.roundToInt(), vy.roundToInt())
            } else cancelGesture()
            if (click) performClick()
        }
        return true
    }
}

internal class Fit(val output: Output, private val w: Int, private val h: Int,
                   val zoom: Zoom = Zoom(), val stamp: DesktopStamp? = null, val root: Int = 0,
                   val inputEpoch: Long = stamp?.epoch ?: root.toLong()) {
    private val width = output.pixelWidth.toFloat()
    private val height = output.pixelHeight.toFloat()
    val scale = min(width / w, height / h) * zoom.factor
    private fun clampPan(pan: Float, offset: Float): Float {
        val limit = (-offset).coerceAtLeast(0f)
        return pan.coerceIn(-limit, limit)
    }

    private val offsetX = (width - w * scale) / 2
    private val offsetY = (height - h * scale) / 2
    val panLimit get() = Cursor((-offsetX).coerceAtLeast(0f), (-offsetY).coerceAtLeast(0f))
    val left = offsetX + clampPan(zoom.panX, offsetX)
    val top = offsetY + clampPan(zoom.panY, offsetY)

    fun matches(other: Fit?) = other != null && output === other.output && stamp == other.stamp &&
        root == other.root && inputEpoch == other.inputEpoch && w == other.w && h == other.h

    fun contains(x: Float, y: Float) = x >= left && y >= top && x < left + w * scale && y < top + h * scale
    fun x(value: Float) = ((value - left) / scale).coerceIn(0f, w - 1f)
    fun y(value: Float) = ((value - top) / scale).coerceIn(0f, h - 1f)

    fun clamp(cursor: Cursor): Cursor {
        fun axis(value: Float, origin: Float, end: Float, limit: Float): Float {
            val low = origin.coerceAtLeast(0f)
            return value.coerceIn(low, (min(limit, end) - 1f).coerceAtLeast(low))
        }
        return Cursor(axis(cursor.x, left, left + w * scale, width),
            axis(cursor.y, top, top + h * scale, height))
    }

    fun withZoom(value: Zoom) = if (zoom == value) this else Fit(output, w, h, value, stamp, root, inputEpoch)

    fun pan(current: Zoom, dx: Float, dy: Float) = Zoom(current.factor,
        clampPan(current.panX + dx, offsetX), clampPan(current.panY + dy, offsetY))

    fun zoomAt(start: Cursor, center: Cursor, ratio: Float): Zoom {
        val factor = (zoom.factor * ratio).coerceIn(1f, 4f)
        val change = factor / zoom.factor
        fun pan(origin: Float, size: Float, extent: Int, from: Float, to: Float): Float {
            val offset = (size - extent * scale * change) / 2
            return clampPan(to - (from - origin) * change - offset, offset)
        }
        return Zoom(factor, pan(left, width, w, start.x, center.x),
            pan(top, height, h, start.y, center.y))
    }
}

// The connection owns staging. Each presentation has independent traversal state.
internal class Scene {
    private data class Embed(val child: Int, val x: Float, val y: Float, val w: Float, val h: Float, val z: Short)

    private class Layer(val width: Int, val height: Int) {
        var tree = 0
        var raster: Bitmap? = null
        var shared = false
        var pending: Bitmap? = null
        var commands = listOf<ByteArray>()
        var staged = mutableListOf<ByteArray>()
        var commandBytes = 0
        var stagedBytes = 0
        val children = mutableListOf<Embed>()
        var drawing = false
        var lastRender = 0L

        fun recycleRaster() {
            // Snapshots and Android's RenderThread can outlive the next commit.
            if (!shared) raster?.recycle()
            shared = false
        }

        fun recycle() {
            recycleRaster()
            pending?.recycle()
        }
    }

    private val layers = mutableMapOf<Int, Layer>()
    private var renderNumber = 0L
    fun committedCommands(id: Int) = layers[id]?.commands.orEmpty()
    fun wasRendered(id: Int) = BuildConfig.DEBUG && renderNumber != 0L && layers[id]?.lastRender == renderNumber
    fun renderedMarker(expected: String) = layers.any { (id, layer) ->
        wasRendered(id) && layer.commands.containsTypingMarker(expected)
    }
    private var desktop: DesktopScene? = null
    val desktopStamp: DesktopStamp? get() = desktop?.stamp
    val desktopHasLayers get() = desktop?.placements?.isNotEmpty() == true
    fun hasDesktopStream(id: Int) = desktop != null && id in layers

    var root = 0
        private set
    private var rootEpoch = 0L
    var dirty = true
        private set

    fun snapshot(): Scene {
        val copy = Scene()
        copy.desktop = desktop
        copy.root = root
        copy.rootEpoch = rootEpoch
        for ((id, layer) in layers) {
            // Committed payloads and rasters are replaced, never modified in place.
            val frozen = Layer(layer.width, layer.height)
            frozen.tree = layer.tree
            frozen.commands = layer.commands
            frozen.commandBytes = layer.commandBytes
            frozen.children.addAll(layer.children)
            frozen.raster = layer.raster
            if (layer.raster != null) {
                layer.shared = true
                frozen.shared = true
            }
            copy.layers[id] = frozen
        }
        dirty = false
        return copy
    }

    fun applyDesktop(payload: ByteArray) {
        val next = DesktopScene(payload, desktopStamp)
        layers.entries.removeAll { (id, layer) ->
            val node = next.nodes[id]
            val discard = node == null || node.generation != desktop?.nodes?.get(id)?.generation ||
                node.width != layer.width || node.height != layer.height
            if (discard) layer.recycle() else layer.children.clear()
            discard
        }
        for (node in next.nodes.values) {
            val layer = layers.getOrPut(node.id) { Layer(node.width, node.height) }
            layer.tree = node.tree
            if (node.parent != 0) {
                val r = node.rect
                layers.getValue(node.parent).children.add(
                    Embed(node.id, r.x.toFloat(), r.y.toFloat(), r.w.toFloat(), r.h.toFloat(), 0))
            }
        }
        root = 0
        desktop = next
        dirty = true
    }

    fun configure(id: Int, width: Int, height: Int, root: Boolean) {
        require(id != 0 && width in 1..16384 && height in 1..16384)
        val old = layers[id]
        if (old == null || width != old.width || height != old.height) {
            require(old != null || layers.size < 128)
            val layer = Layer(width, height)
            if (old != null) {
                layer.commands = old.commands
                layer.commandBytes = old.commandBytes
                layer.children.addAll(old.children)
                old.recycle()
            }
            layers[id] = layer
        }
        if (root && this.root != id) {
            this.root = id
            rootEpoch++ // Standalone root IDs can be reused after destruction.
        }
        dirty = true
    }

    fun clear() {
        layers.values.forEach { it.recycle() }
        layers.clear()
        desktop = null
        root = 0
    }

    fun destroy(id: Int) {
        layers.remove(id)?.recycle()
        layers.values.forEach { it.children.removeAll { child -> child.child == id } }
        if (root == id) root = 0
        dirty = true
    }

    private fun layer(id: Int) = requireNotNull(layers[id])

    private fun reserve(bytes: Int) {
        val retained = layers.values.sumOf { layer ->
            (layer.raster?.byteCount ?: 0) + (layer.pending?.byteCount ?: 0) +
                layer.commandBytes + layer.stagedBytes
        }
        require(bytes <= 96 * 1024 * 1024 - retained)
    }

    fun stage(id: Int, payload: ByteArray) {
        val layer = layer(id)
        require(payload.wire().int == payload.size - 4)
        require(layer.staged.size < 1024 && payload.size <= 16 * 1024 * 1024 - layer.stagedBytes)
        reserve(payload.size)
        layer.staged.add(payload)
        layer.stagedBytes += payload.size
    }

    fun tile(id: Int, x: Int, y: Int, width: Int, height: Int, argb: IntArray) {
        val layer = layer(id)
        require(width in 1..layer.width && height in 1..layer.height && argb.size == width * height)
        require(x in 0..layer.width - width && y in 0..layer.height - height)
        val target = layer.pending ?: run {
            reserve(layer.width * layer.height * 4)
            val previous = layer.raster
            val bitmap = if (previous != null) checkNotNull(previous.copy(Bitmap.Config.ARGB_8888, true))
                else Bitmap.createBitmap(layer.width, layer.height, Bitmap.Config.ARGB_8888)
            layer.pending = bitmap
            bitmap
        }
        target.setPixels(argb, 0, width, x, y, width, height)
    }

    fun commit(id: Int) {
        val layer = layer(id)
        if (layer.staged.isNotEmpty()) {
            layer.commands = layer.staged
            layer.commandBytes = layer.stagedBytes
            layer.staged = mutableListOf()
            layer.stagedBytes = 0
        }
        layer.pending?.let {
            layer.recycleRaster()
            layer.raster = it
            layer.pending = null
        }
        dirty = true
    }

    fun remove(parent: Int, child: Int) {
        layers[parent]?.children?.removeAll { it.child == child }
        dirty = true
    }

    fun embed(parent: Int, payload: ByteArray) {
        val b = payload.wire()
        val e = Embed(b.int, b.int.toFloat(), b.int.toFloat(), b.uint(), b.uint(), b.short)
        require(!b.hasRemaining() && e.child != 0 && e.child != parent && e.w > 0 && e.h > 0)
        val children = layer(parent).children
        remove(parent, e.child)
        require(children.size < 128)
        children.add(e)
        children.sortWith(compareBy({ it.z }, { it.child.toUInt() }))
    }

    private val paint by lazy {
        Paint(Paint.ANTI_ALIAS_FLAG or Paint.FILTER_BITMAP_FLAG).apply { typeface = Typeface.MONOSPACE }
    }
    private var visits = 0
    private var budget = 0
    private var previewing = false

    fun thumbnail(background: Int): Bitmap? {
        if (!desktopHasLayers) return null
        previewing = true
        try {
            val bitmap = Bitmap.createBitmap(160, 90, Bitmap.Config.ARGB_8888)
            val canvas = Canvas(bitmap)
            canvas.drawColor(background)
            drawScene(canvas, Output(bitmap.width, bitmap.height, 1f), Zoom())
            return bitmap
        } catch (_: RuntimeException) {
            // A software preview can visit layers clipped out of the zoomed presentation.
        } catch (_: OutOfMemoryError) {
            // An optional preview must not disconnect the viewer.
        } finally {
            previewing = false
        }
        layers.values.forEach { it.drawing = false }
        return null
    }

    fun render(canvas: Canvas, frame: ViewerSurface.Viewport): Fit? {
        if (BuildConfig.DEBUG) renderNumber++
        dirty = false
        return drawScene(canvas, frame.output ?: return null, frame.zoom)
    }

    private fun drawScene(canvas: Canvas, output: Output, zoom: Zoom): Fit? {
        val scene = desktop
        val base = layers[root]
        val fit = when {
            scene != null -> Fit(output, scene.width, scene.height, zoom, scene.stamp,
                inputEpoch = if (desktopHasLayers) scene.stamp.epoch else 0)
            base != null -> Fit(output, base.width, base.height, zoom, root = root, inputEpoch = rootEpoch)
            else -> return null
        }
        val save = canvas.save()
        canvas.translate(fit.left, fit.top)
        canvas.scale(fit.scale, fit.scale)
        visits = 0
        budget = 32 * 1024 * 1024
        if (base != null) draw(canvas, base, 0)
        for (placement in scene?.placements.orEmpty()) {
            val saved = canvas.save()
            val clip = placement.visible
            if (canvas.clipRect(clip.x, clip.y, clip.x + clip.w, clip.y + clip.h)) {
                val layer = layers.getValue(placement.root)
                val dst = placement.content
                canvas.translate(dst.x.toFloat(), dst.y.toFloat())
                canvas.scale(dst.w.toFloat() / layer.width, dst.h.toFloat() / layer.height)
                draw(canvas, layer, 0)
            }
            canvas.restoreToCount(saved)
        }
        canvas.restoreToCount(save)
        return fit
    }

    private fun draw(c: Canvas, layer: Layer, depth: Int) {
        if (layer.drawing) return
        require(depth < DesktopScene.MAX_DEPTH && ++visits <= 4096)
        if (!c.clipRect(0, 0, layer.width, layer.height)) return
        if (BuildConfig.DEBUG && !previewing) layer.lastRender = renderNumber
        layer.drawing = true
        layer.raster?.let {
            paint.alpha = 255
            if (c.isHardwareAccelerated) layer.shared = true
            c.drawBitmap(it, 0f, 0f, paint)
        }
        budget -= layer.commandBytes
        require(budget >= 0)
        for (payload in layer.commands) if (payload.size > 4) {
            commands(c, payload.wire(), depth, layer.tree)
        }
        for (e in layer.children) {
            val child = layers[e.child] ?: continue
            val save = c.save()
            c.translate(e.x, e.y)
            c.scale(e.w / child.width, e.h / child.height)
            draw(c, child, depth + 1)
            c.restoreToCount(save)
        }
        layer.drawing = false
    }

    // The JNI iterator already checked body lengths, UTF-8 and clip balance.
    private fun commands(c: Canvas, b: ByteBuffer, depth: Int, tree: Int) {
        b.position(4)
        while (b.hasRemaining()) {
            val opcode = b.u16()
            val length = b.int
            val end = b.position() + length
            when (opcode) {
                1 -> {
                    val rect = b.rect()
                    paint.color = b.color()
                    c.drawRect(rect, paint)
                }
                2 -> {
                    val rect = b.rect()
                    val radius = b.float.coerceAtLeast(0f)
                    paint.color = b.color()
                    c.drawRoundRect(rect, radius, radius, paint)
                }
                3 -> {
                    val x1 = b.float
                    val y1 = b.float
                    val x2 = b.float
                    val y2 = b.float
                    paint.strokeWidth = b.float
                    paint.color = b.color()
                    c.drawLine(x1, y1, x2, y2, paint)
                }
                4 -> grid(c, b)
                5 -> {
                    val x = b.float
                    val y = b.float
                    b.int // font_id, use the platform monospace font
                    paint.textSize = b.float.takeIf { it >= 1 } ?: 16f
                    paint.color = b.color()
                    c.drawText(b.utf8(), x, y - paint.ascent(), paint)
                }
                6 -> {
                    val source = layers[b.int]
                    val sx = b.int
                    val sy = b.int
                    val dst = b.rect()
                    if (source != null && source.tree == tree) {
                        val save = c.save()
                        if (c.clipRect(dst)) {
                            c.translate(dst.left - sx, dst.top - sy)
                            draw(c, source, depth + 1)
                        }
                        c.restoreToCount(save)
                    }
                }
                7 -> {
                    c.save()
                    c.clipRect(b.rect())
                }
                8 -> c.restore()
                9 -> c.drawColor(b.color())
                else -> throw IllegalArgumentException()
            }
            require(b.position() == end)
        }
    }

    private fun grid(c: Canvas, b: ByteBuffer) {
        val left = b.int.toFloat()
        val top = b.int.toFloat()
        val w = b.u16().takeIf { it > 0 } ?: 10
        val h = b.u16().takeIf { it > 0 } ?: 20
        val bytes = b.int
        val end = b.position() + bytes
        paint.textSize = min(w / 0.6f, h / 1.2f).coerceIn(1f, 256f)
        val baseline = (h - paint.ascent() - paint.descent()) / 2
        while (b.position() < end) {
            val x = left + b.u16() * w.toFloat()
            val y = top + b.u16() * h.toFloat()
            val fg = b.color()
            paint.color = b.color()
            val style = b.u16()
            val text = b.utf8()
            c.drawRect(x, y, x + w, y + h, paint)
            val glyph = text.isNotEmpty() && text != " "
            if (!glyph && style and 12 == 0) continue
            paint.color = fg
            if (glyph) {
                paint.isFakeBoldText = style and 1 != 0
                paint.textSkewX = if (style and 2 != 0) -0.25f else 0f
                c.drawText(text, x, y + baseline, paint)
            }
            if (style and 4 != 0) c.drawRect(x, y + h - 2, x + w, y + h - 1, paint)
            if (style and 8 != 0) c.drawRect(x, y + h / 2, x + w, y + h / 2 + 1, paint)
        }
        paint.isFakeBoldText = false
        paint.textSkewX = 0f
    }
}

private fun ByteBuffer.u16() = short.toInt() and 0xffff
private fun ByteBuffer.uint() = int.toUInt().toFloat()
private fun ByteBuffer.color() = Integer.rotateRight(int, 8)
private fun ByteBuffer.rect(): RectF {
    val x = int.toFloat()
    val y = int.toFloat()
    return RectF(x, y, x + uint(), y + uint())
}
private val ascii = Array(128) { it.toChar().toString() }

internal fun ByteBuffer.utf8(): String {
    val length = int
    if (length == 0) return ""
    if (length == 1) return ascii[get().toInt()] // JNI validated UTF-8.
    val text = String(array(), position(), length, Charsets.UTF_8)
    position(position() + length)
    return text
}
