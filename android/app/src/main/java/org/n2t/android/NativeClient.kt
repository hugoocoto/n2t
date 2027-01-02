package org.n2t.android

import android.graphics.Bitmap
import android.os.Handler
import android.os.Looper
import android.system.OsConstants
import java.io.Closeable
import java.io.File
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.atomic.AtomicReference
import java.util.concurrent.locks.LockSupport
import kotlin.concurrent.thread

// The activity may normalize confirmed transport failures, never ambiguous SSH/security errors.
internal fun reconnectDelayMillis(attempt: Int, failure: String, previouslyConnected: Boolean): Long? =
    if (previouslyConnected && failure == "Connection lost" && attempt in 0..2) 1000L shl attempt else null

// A server rejection and the following EOF can arrive in the same native step.
internal fun connectionFailure(desktopError: String?, transportLost: Boolean) =
    desktopError ?: if (transportLost) "Connection lost" else "Connection failed"

internal class NativeClient(
    private val viewer: ViewerSurface,
    private val status: (String, Boolean) -> Unit
) {
    enum class ViewerPhase { CONNECTING, WAITING, CONNECTED, EMPTY, ERROR }
    data class SessionRow(val id: Long, val name: String, val clients: Long)
    class SecureConnectionException(message: String) : IllegalStateException(message)

    private class Sessions {
        val rows = linkedMapOf<Long, SessionRow>()

        // JNI supplies validated standard UTF-8, including four-byte code points.
        fun add(id: Long, name: ByteArray, clients: Long) {
            val row = SessionRow(id, String(name, Charsets.UTF_8), clients)
            check(rows.put(id, row) == null) { "Duplicate session ID in server reply" }
        }
    }

    private class Connection(private val timings: TypingTimings? = null) {
        @Volatile var cancelled = false
            private set
        private val ssh = AtomicReference<Closeable?>()

        fun open(profile: HostProfile, keyDirectory: File, managed: Boolean = false): Long {
            if (profile.sshUser == null) {
                check(!managed) { "A managed workspace requires SSH" }
                return nativeConnect(profile.host, profile.port, profile.pin, profile.psk)
            }

            val setup = SshTransport.Setup()
            ssh.set(setup)
            if (cancelled) setup.close()
            val transport = try {
                SshTransport.open(profile, keyDirectory, managed, setup, timings)
            } catch (failure: SshTransport.HostKeyMismatchException) {
                throw failure
            } catch (failure: SshTransport.LoginException) {
                // Preserve "Cannot reach the SSH host..." separately from authentication failures.
                throw failure
            } catch (_: Exception) {
                error("Unable to connect over SSH. Check the host key and authorized key.")
            }
            val handle = try {
                nativeFromFd(transport.fd)
            } finally {
                // Cancellation can take the socket while JNI duplicates the fd.
                if (!ssh.compareAndSet(setup, transport)) transport.close()
            }
            check(handle != 0L) { "Unable to open the SSH stream" }
            return handle
        }

        fun readSessions(handle: Long): Map<Long, SessionRow> {
            if (cancelled) return emptyMap()
            nativeStart(handle, ssh.get() != null, null, false)
            val sessions = Sessions()
            repeat(100) {
                if (cancelled) return emptyMap()
                val rc = nativeReadSessions(handle, sessions, 100)
                check(rc >= 0) { "Unable to read the session list. Refresh and try again." }
                if (rc > 0) return sessions.rows
            }
            error("Timed out waiting for the session list. Refresh and try again.")
        }

        fun cancel(closeNow: Boolean = true) {
            cancelled = true
            if (closeNow) closeSsh()
        }

        fun drainSsh() {
            (ssh.get() as? SshTransport)?.drainUpload()
        }

        private fun closeSsh() {
            val transport = ssh.getAndSet(null) ?: return
            runCatching { transport.close() }
        }

        fun close(handle: Long) {
            if (handle != 0L) nativeClose(handle)
            closeSsh()
        }
    }

    companion object {
        private val main = Handler(Looper.getMainLooper())
        private const val STALE = "The selected session is no longer available. Refresh the list and choose again."

        @JvmStatic private external fun nativeConnect(host: String, port: Int, pin: String, psk: String): Long
        @JvmStatic private external fun nativeFromFd(fd: Int): Long
        @JvmStatic private external fun nativeStart(handle: Long, ssh: Boolean, desktop: NativeClient?,
                                                    spectator: Boolean)
        @JvmStatic private external fun nativeReadSessions(handle: Long, sessions: Sessions, timeoutMs: Int): Int
        @JvmStatic private external fun nativeClose(handle: Long)

        fun listSessions(profile: HostProfile, keyDirectory: File,
                         result: (Result<List<SessionRow>>) -> Unit): () -> Unit =
            listSessions(result) { open(profile, keyDirectory) }

        fun listSessions(host: String, port: Int, pin: String, psk: String,
                         result: (Result<List<SessionRow>>) -> Unit): () -> Unit =
            listSessions(result) { nativeConnect(host, port, pin, psk) }

        private fun listSessions(result: (Result<List<SessionRow>>) -> Unit,
                                 open: Connection.() -> Long): () -> Unit {
            val connection = Connection()
            thread(name = "n2t-sessions") {
                val reply = runCatching {
                    System.loadLibrary("n2t_android")
                    if (connection.cancelled) return@thread
                    var handle = 0L
                    try {
                        handle = connection.open()
                        connection.readSessions(handle).values.toList()
                    } finally {
                        connection.close(handle)
                    }
                }
                main.post { if (!connection.cancelled) result(reply) }
            }
            return { connection.cancel() }
        }
    }

    private external fun nativeAttach(handle: Long, sessionId: Long): Int
    private external fun nativeOpenWake(handle: Long): Int
    private external fun nativeWake(fd: Int)
    private external fun nativePing(handle: Long, nonce: Long): Int
    private external fun nativeMobileCommand(handle: Long, request: Int, action: Int, session: Long,
                                             launch: String, argument: ByteArray, mode: Int): Int
    private external fun nativeStep(handle: Long, timeoutMs: Int): Int
    private external fun nativeProbeStep(handle: Long, timeoutMs: Int): Int
    private external fun nativeFlush(handle: Long, timeoutMs: Int): Int
    private external fun nativePointer(handle: Long, x: Float, y: Float, button: Int, action: Int, mods: Int,
                                       revision: Long, epoch: Long): Int
    private external fun nativeScroll(handle: Long, dx: Float, dy: Float, mods: Int, x: Float, y: Float,
                                      revision: Long, epoch: Long): Int
    private external fun nativeKey(handle: Long, hid: Int, action: Int, mods: Int, revision: Long, epoch: Long): Int
    private external fun nativeText(handle: Long, utf8: ByteArray, revision: Long, epoch: Long,
                                    before: Int = 0, after: Int = 0): Int
    private external fun nativeFocus(handle: Long, focused: Boolean, revision: Long, epoch: Long): Int
    private external fun nativeResize(handle: Long, width: Int, height: Int, scale: Float): Int

    internal class RootSize(val width: Int, val height: Int, private val root: Any = Any()) {
        fun sameRoot(other: RootSize) = root === other.root

        fun resize(width: Int, height: Int) =
            if (width == this.width && height == this.height) this else RootSize(width, height, root)
    }

    // Track presses on the worker, after the queued event has passed the writer and epoch checks.
    internal class PointerCapture {
        private var button = 0
        private var stamp: DesktopStamp? = null

        fun reset() {
            button = 0
            stamp = null
        }

        fun accept(action: Int, button: Int, stamp: DesktopStamp?): Boolean {
            when (action) {
                0 -> return button == 0 || this.button == button
                1 -> {
                    this.button = button
                    this.stamp = stamp
                }
                2 -> {
                    if (button == 0 || this.button != button || this.stamp != stamp) return false
                    reset()
                }
            }
            return true
        }
    }

    private class Input(val painted: RootSize, val gesture: Boolean, val typed: Long?,
                        val bulk: Boolean, val send: (Long) -> Int)
    private val input = ArrayBlockingQueue<Input>(128)
    private val timings = TypingTimings()
    private val connection = Connection(if (BuildConfig.DEBUG) timings else null)
    private val stopped get() = connection.cancelled
    @Volatile private var writer: Any? = null
    private val writable get() = writer != null
    @Volatile private var overflow = false
    val inputGeneration get() = writer?.takeIf { !stopped && !overflow && paintedSize.sameRoot(rootSize) }
    val canEdit get() = inputGeneration != null
    private var wakeFd = -1
    var typingObserver: ((String, Int, Long) -> Unit)? = null
        set(value) {
            timings.correlated = null
            field = if (BuildConfig.DEBUG) value else null
        }

    fun armTypingProbe(marker: Int, expected: String) {
        if (!BuildConfig.DEBUG) return
        require(marker > 0 && expected.isNotEmpty() && expected.all { it in '!'..'~' })
        timings.correlated = TypingProbe(marker, expected, checkNotNull(typingObserver)) { upload, download ->
            // The benchmark's ordered stages cannot represent an upload concurrent with flush.
            android.util.Log.d("n2t-typing", "marker=$marker ssh_upload_ns=$upload ssh_download_ns=$download")
        }
    }

    private var maxText = 0
    private val scene = Scene()
    private var desktop = false
    private var desktopError: String? = null
    private var readOnly = false
    // Main-thread presentation only.
    var viewerPhase = ViewerPhase.CONNECTING
        private set
    var isReadOnly = false
        private set
    private var gestures = false
    @Volatile private var rootSize = RootSize(0, 0)
    @Volatile private var paintedSize = rootSize
    @Volatile private var presented: DesktopStamp? = null
    private val capture = PointerCapture()
    private var scrolling = false
    private var title = ""
    private var synced: ViewerSurface.Viewport? = null
    private var sentFocus: Any? = null

    private inner class Renderer {
        private val pending = AtomicReference<(() -> Unit)?>()
        @Volatile private var closed = false
        @Volatile private var targetEpoch: Long? = null
        @Volatile var failure: Throwable? = null
            private set
        private val worker = thread(name = "n2t-render") {
            try {
                while (!closed) {
                    val draw = pending.getAndSet(null)
                    if (draw == null) LockSupport.park() else draw()
                }
            } catch (error: Throwable) {
                failure = error
                wake()
            }
        }

        fun submit(viewport: ViewerSurface.Viewport, hide: Boolean) {
            val frame = if (hide) null else scene.snapshot()
            val size = rootSize
            val stamp = frame?.desktopStamp
            val through = System.nanoTime()
            targetEpoch = stamp?.epoch
            pending.set {
                val probe = if (BuildConfig.DEBUG && frame != null)
                    timings.correlated?.takeIf { it.presenting(frame) } else null
                val previous = viewer.presentedDesktop
                val resized = !desktop && paintedSize !== size
                val posted = viewer.present(frame, viewport, {
                    !closed && !stopped && targetEpoch == stamp?.epoch && size.sameRoot(rootSize)
                }) { painted ->
                    if (desktop) {
                        // Keep the last painted stamp for blur across surface teardown.
                        if (painted != null) presented = painted
                    } else paintedSize = size
                }
                if (posted) {
                    val now = System.nanoTime()
                    if (frame != null) {
                        probe?.posted(now, frame::wasRendered)
                        timings.posted(now, through)
                    }
                    if (resized || previous != stamp) wake()
                }
            }
            LockSupport.unpark(worker)
        }

        fun close(wait: Boolean = true) {
            closed = true
            pending.set(null)
            LockSupport.unpark(worker)
            if (wait) worker.join()
        }
    }

    private class Request(val id: Int, val action: MobileAction, val key: MobileKey?,
                          val argument: ByteArray, val mode: Int, val done: (MobileResult?) -> Unit) {
        var sent = false
        val selects = action == MobileAction.OPEN || action == MobileAction.NEW
        val closes = action == MobileAction.CLOSE || action == MobileAction.DETACH || action == MobileAction.STOP
        fun changesInput(selected: MobileKey?) = selects || closes && key == selected
    }

    private val requests = linkedMapOf<Int, Request>()
    private var nextRequest = 0
    private var snapshot: MobileState? = null
    private var awaiting: MobileKey? = null
    private var retiring: MobileKey? = null
    private var lastEpoch = 0L
    private var lastOwner: MobileKey? = null
    private val spectators = mutableSetOf<MobileKey>()

    // Main-thread API. A null result means the connection ended before confirmation.
    var mobileState: MobileState? = null
        private set
    var onMobileStateChanged: ((MobileState) -> Unit)? = null
    lateinit var mobileGroups: MobileGroups
        private set
    val thumbnails = OverviewThumbnails<Bitmap>()

    private var demo: OfflineDemo? = null
    private var demoRenderer: Renderer? = null
    private var demoPending = false
    val directDrag get() = demo?.isGraphics == true

    fun connectDemo() {
        val local = OfflineDemo()
        desktop = true
        maxText = 1024
        mobileGroups = local.groups
        demo = local
        demoRenderer = Renderer()
        publishDemo(local)
    }

    private fun publishDemo(local: OfflineDemo) {
        val state = local.state
        if (mobileState?.inputEpoch != state.inputEpoch)
            writer = if (state.selected != null && !local.readOnly) Any() else null
        mobileState = state
        isReadOnly = local.readOnly
        val name = state.sessions.find { it.key == state.selected }?.name ?: "No active tab"
        viewer.contentDescription = "Offline demo · $name"
        viewerPhase = if (state.selected == null) ViewerPhase.EMPTY else ViewerPhase.CONNECTED
        status("", false)
        wake()
    }

    private fun drawDemo() {
        synchronized(this) { demoPending = false }
        val local = demo ?: return
        val renderer = demoRenderer ?: return
        if (renderer.failure != null) {
            status("Unable to display the demo", true)
            return
        }
        val viewport = viewer.viewport
        val output = viewport.output ?: return
        val selected = local.state.selected
        if (selected != null) local.draw(scene, output, selected)
        renderer.submit(viewport, hide = selected == null)
    }

    fun requestThumbnail() {
        demo?.let { local ->
            val output = viewer.viewport.output ?: return
            for (session in local.state.sessions) {
                val preview = Scene()
                local.draw(preview, output, session.key)
                preview.thumbnail(viewer.canvasColor)?.let { thumbnails.put(session.key, it) }
            }
            return
        }
        thumbnails.request(mobileState, viewer.presentedDesktop)
        wake()
    }

    @Synchronized fun mobileCommand(action: MobileAction, key: MobileKey? = null,
                                    argument: String = "", mode: Int = 0,
                                    done: (MobileResult?) -> Unit = {}): Boolean {
        if (!desktop || stopped) return false
        demo?.let { local ->
            if (!local.command(action, key, argument, mode)) return false
            publishDemo(local)
            done(MobileResult(++nextRequest, 0, key))
            return true
        }
        if (wakeFd < 0 || requests.size >= 64) return false
        val state = snapshot
        if (state == null) {
            if (action != MobileAction.REFRESH || key != null || argument.isNotEmpty() || mode != 0) return false
        } else if (!state.accepts(action, key, argument, mode)) return false
        val bytes = argument.toByteArray()
        if (bytes.size > 1800 || nextRequest == -1) return false // N2T_MOBILE_ARGUMENT_BYTES, increasing u32 IDs.
        val request = Request(++nextRequest, action, key, bytes, mode, done)
        if (request.selects && requests.values.any { it.selects }) return false
        requests[request.id] = request
        if (request.changesInput(state?.selected) && (request.closes || key != state?.selected))
            thumbnails.request(mobileState, viewer.presentedDesktop)
        wake()
        return true
    }

    @Synchronized private fun sendCommands(handle: Long) {
        for (request in requests.values) {
            if (request.sent) continue
            val key = request.key
            checkNative(nativeMobileCommand(handle, request.id, request.action.wire, key?.id ?: 0L,
                key?.launch.orEmpty(), request.argument, request.mode))
            request.sent = true
            if (request.changesInput(snapshot?.selected)) invalidateWriter()
        }
    }

    fun connectDesktop(profile: HostProfile, keyDirectory: File) {
        mobileGroups = MobileGroups(viewer.context.getSharedPreferences("mobile-tabs", 0), profile)
        connect(null, null) { open(profile, keyDirectory, managed = true) }
    }

    fun connect(profile: HostProfile, keyDirectory: File, session: SessionRow) =
        connect(session.id, session.name) { open(profile, keyDirectory) }

    fun connect(host: String, port: Int, pin: String, psk: String, sessionId: Long) =
        connect(sessionId, null) { nativeConnect(host, port, pin, psk) }

    fun connect(host: String, port: Int, pin: String, psk: String, session: SessionRow) =
        connect(session.id, session.name) { nativeConnect(host, port, pin, psk) }

    private fun connect(sessionId: Long?, expectedName: String?,
                        open: Connection.() -> Long) {
        desktop = sessionId == null
        viewerPhase = ViewerPhase.CONNECTING
        isReadOnly = false
        thread(name = "n2t-viewer") {
            var handle = 0L
            var renderer: Renderer? = null
            var attached = false
            var error = "Unable to display the session"
            var lastPhase = ViewerPhase.CONNECTING
            var lastStatus = ""
            var lastReadOnly = false
            fun showStatus(phase: ViewerPhase, label: String, finished: Boolean = false) {
                val showReadOnly = readOnly
                if (!finished && phase == lastPhase && label == lastStatus && showReadOnly == lastReadOnly) return
                lastPhase = phase
                lastStatus = label
                lastReadOnly = showReadOnly
                main.post {
                    if (stopped && !finished) return@post
                    viewerPhase = phase
                    isReadOnly = showReadOnly
                    status(if (stopped) "Disconnected" else label, finished)
                }
            }
            try {
                System.loadLibrary("n2t_android")
                if (stopped) return@thread
                handle = connection.open()
                if (stopped) return@thread
                if (sessionId == null) {
                    nativeStart(handle, true, this, false)
                } else {
                    val session = connection.readSessions(handle)[sessionId]
                    if (stopped) return@thread
                    check(session != null && (expectedName == null || session.name == expectedName)) { STALE }
                    check(nativeAttach(handle, sessionId) == 0) { "Unable to attach to the session" }
                }
                attached = true
                val fd = nativeOpenWake(handle)
                check(fd >= 0)
                synchronized(this) { wakeFd = fd }
                if (desktop) mobileCommand(MobileAction.REFRESH)
                renderer = Renderer()
                var submitted: ViewerSurface.Viewport? = null
                var blank = false
                var focused: Boolean? = null
                fun canSend() = writable && (!desktop || focused == true)
                var blocked = false
                var waitMs = 0
                var inputFirst = false
                while (!stopped && !overflow) {
                    renderer.failure?.let { throw it }
                    // Alternate input bursts with receive turns even when the queue stays full.
                    inputFirst = !inputFirst && !blocked && canSend() && input.isNotEmpty()
                    if (!inputFirst) {
                        val probing = BuildConfig.DEBUG && timings.correlated != null
                        checkNative(if (probing) nativeProbeStep(handle, waitMs) else nativeStep(handle, waitMs))
                    }
                    if (stopped) break
                    val viewport = viewer.viewport
                    if (!blocked || flush(handle)) {
                        if (desktop) {
                            // The first size report triggers the initial scene.
                            syncSize(handle, viewport)
                            sendCommands(handle)
                        }
                        // Native focus is independent of the scene. Send it with the first output size.
                        val active = if (desktop) viewport.ready || focused != null else scene.root != 0 && !readOnly
                        if (!desktop && synced == null) focused = null
                        val hasFocus = viewport.focused
                        val presented = this.presented
                        val blurring = active && focused == true && !hasFocus
                        val prior = if (blurring) input.size else 0
                        if (active && drainInput(handle, prior) == prior) {
                            // Pause and resume can both happen between worker turns.
                            if (desktop && focused == true && hasFocus && sentFocus !== viewport.focus) {
                                checkNative(nativeFocus(handle, false, presented?.revision ?: 0,
                                    presented?.epoch ?: 0))
                                timings.cancelPending()
                                focused = false
                            }
                            if (focused != hasFocus) {
                                checkNative(nativeFocus(handle, hasFocus, presented?.revision ?: 0,
                                    presented?.epoch ?: 0))
                                focused = hasFocus
                                if (!hasFocus) timings.cancelPending()
                            }
                            sentFocus = if (hasFocus) viewport.focus else null
                            if (!desktop) syncSize(handle, viewport)
                            if (!desktop && !writable) writer = Any()
                            if (!blurring && canSend()) drainInput(handle, 32)
                        }
                        timings.probe(System.nanoTime())?.let { checkNative(nativePing(handle, it)) }
                        blocked = !flush(handle)
                    }
                    // Finish the outgoing tab before the next receive can replace its scene.
                    if (desktop && thumbnails.requested) {
                        thumbnails.capture(snapshot, scene.desktopStamp, { viewer.presentedDesktop }) {
                            if (presentable()) scene.thumbnail(viewer.canvasColor) else null
                        }
                    }
                    if (inputFirst) {
                        waitMs = 0
                        continue
                    }
                    waitMs = if (!blocked && canSend() && input.isNotEmpty()) 0 else -1
                    // State and scene can arrive in either order. Never paint the previous tab under a new name.
                    val hide = desktop && (awaiting != null || retiring != null ||
                        snapshot?.matches(scene.desktopStamp) != true)
                    if (viewport.ready && (hide != blank || submitted !== viewport || !hide && scene.dirty)) {
                        renderer.submit(viewport, hide)
                        blank = hide
                        submitted = viewport
                    }
                    if (desktop) updateWriter()
                    val workspaceError = desktopError
                    when {
                        desktop && workspaceError != null -> showStatus(ViewerPhase.ERROR, workspaceError)
                        desktop && snapshot != null && snapshot?.selected == null && awaiting == null ->
                            showStatus(ViewerPhase.EMPTY, "Workspace is empty")
                        desktop && !presentable() -> showStatus(ViewerPhase.WAITING, "Waiting for workspace…")
                        desktop -> showStatus(ViewerPhase.CONNECTED, "Connected")
                        scene.root == 0 || !paintedSize.sameRoot(rootSize) ->
                            showStatus(ViewerPhase.WAITING, "Waiting for session…")
                        readOnly -> showStatus(ViewerPhase.CONNECTED, "Read only · " + title.ifBlank { "n2t" })
                        else -> showStatus(ViewerPhase.CONNECTED, title.ifBlank { "Connected" })
                    }
                }
                if (overflow) error = "Input queue full. Reconnect and check the last input before retrying."
                if (stopped && writable && !overflow) {
                    if (canSend()) drainInput(handle, input.size)
                    // Best effort before close. A step can return early on incoming frames.
                    if (nativeFlush(handle, 50) == 0) connection.drainSsh()
                }
            } catch (_: UnsatisfiedLinkError) {
                error = "Native viewer unavailable"
            } catch (failure: NativeFailure) {
                val result = failure.result
                error = when {
                    result == -OsConstants.ECANCELED -> "Disconnected"
                    !desktop && scene.root == 0 -> when (result) {
                        -OsConstants.ENOENT -> STALE
                        -OsConstants.EACCES -> "Access to the session was denied. Refresh the list and choose again."
                        -OsConstants.EBUSY -> "The session is busy. Refresh the list and try again."
                        else -> "Unable to attach to the session. Refresh the list and try again."
                    }
                    else -> connectionFailure(desktopError, result == -OsConstants.ECONNRESET ||
                        result == -OsConstants.EPIPE || result == -OsConstants.ETIMEDOUT)
                }
            } catch (failure: IllegalStateException) {
                if (!attached) error = failure.message ?: "Unable to connect"
            } catch (_: IllegalArgumentException) {
                error = "Invalid or oversized display data"
            } catch (_: RuntimeException) {
                error = "Unable to display the session"
            } catch (_: OutOfMemoryError) {
                error = "Not enough memory to display the session"
            } finally {
                resetInput()
                thumbnails.clear()
                val unresolved = synchronized(this) {
                    wakeFd = -1
                    requests.values.toList().also { requests.clear() }
                }
                main.post { unresolved.forEach { it.done(null) } }
                connection.close(handle)
                renderer?.close()
                scene.clear()
                showStatus(ViewerPhase.ERROR, error, finished = true)
            }
        }
    }

    // Interrupt setup immediately. A writable viewer owns the final drain and close.
    fun stop() {
        thumbnails.clear()
        connection.cancel(closeNow = !writable)
        demoRenderer?.close(wait = false)
        demoRenderer = null
        demo = null
        wake()
    }

    // Serialize writes with descriptor retirement so a late UI event cannot hit a reused fd.
    @Synchronized fun wake() {
        if (wakeFd >= 0) nativeWake(wakeFd)
        if (demo != null && !stopped && !demoPending) {
            demoPending = true
            main.post(::drawDemo)
        }
    }

    fun latencySummary(): String? = timings.summary()

    private class NativeFailure(val result: Int) : RuntimeException()

    private fun checkNative(result: Int) {
        if (result < 0) throw NativeFailure(result)
    }

    private fun flush(handle: Long): Boolean {
        val result = nativeFlush(handle, 0)
        if (result == -OsConstants.EAGAIN) return false
        if (result != 0) throw NativeFailure(result)
        onFlushed()
        return true
    }

    private fun drainInput(handle: Long, limit: Int): Int {
        val count = if (stopped) limit else minOf(32, limit)
        repeat(count) { i ->
            val event = input.poll() ?: return i
            if (!event.painted.sameRoot(rootSize)) return@repeat
            if (!stopped || event.gesture) {
                val start = event.typed
                val dequeued = if (start != null) System.nanoTime() else 0
                checkNative(event.send(handle))
                if (start != null) timings.sent(start, dequeued, System.nanoTime())
                if (event.bulk) return i + 1
            }
        }
        return count
    }

    private fun syncSize(handle: Long, viewport: ViewerSurface.Viewport) {
        // Local redraws share an output. A recreated surface may have the same logical dimensions.
        val size = viewport.output
        if (size != null && size !== synced?.output)
            checkNative(nativeResize(handle, size.width, size.height, size.scale))
        synced = viewport
    }

    private inline fun enqueue(stamp: DesktopStamp? = viewer.presentedDesktop, move: Boolean = false,
                               gesture: Boolean = false, pointerRelease: Boolean = false,
                               typing: Boolean = false, bytes: Int = 0,
                               local: OfflineDemo.() -> Unit,
                               crossinline send: (Long, Long, Long) -> Int): Boolean {
        // A root can be replaced between checking writability and offering the event.
        val painted = paintedSize
        val generation = inputGeneration ?: return false
        if (!viewer.viewport.acceptsInput(desktop, stamp, viewer.presentedDesktop, pointerRelease) ||
            bytes > maxText) return false
        demo?.let {
            if (!it.state.matches(stamp)) return false
            it.local()
            wake()
            return true
        }
        val start = if (typing) System.nanoTime() else null
        val queued = input.offer(Input(painted, gesture, start, bytes >= 65536) {
            if (desktop && (generation !== writer || snapshot?.matches(stamp) != true ||
                    stamp?.epoch != scene.desktopStamp?.epoch)) 0
            else send(it, stamp?.revision ?: 0L, stamp?.epoch ?: 0L)
        })
        if (!queued && !move) overflow = true
        if (queued || overflow) wake()
        return queued
    }

    fun pointer(x: Float, y: Float, button: Int, action: Int, mods: Int,
                stamp: DesktopStamp? = viewer.presentedDesktop): Boolean {
        val size = paintedSize
        return enqueue(stamp, action == 0, gesture = true, pointerRelease = action == 2,
            local = { pointer(checkNotNull(viewer.viewport.output), x, y, button, action) }) { handle, revision, epoch ->
            if (!desktop && action != 2 && size !== rootSize) return@enqueue 0
            if (!capture.accept(action, button, stamp)) return@enqueue 0
            if (desktop) return@enqueue nativePointer(handle, x, y, button, action, mods, revision, epoch)
            // A cancellation can still carry the old fit's coordinates after a shrink.
            nativePointer(handle, x.coerceIn(0f, rootSize.width - 1f), y.coerceIn(0f, rootSize.height - 1f),
                button, action, mods, 0, 0)
        }
    }

    fun scroll(dx: Float, dy: Float, mods: Int, stops: Int = 0, x: Float = 0f, y: Float = 0f,
               stamp: DesktopStamp? = viewer.presentedDesktop): Boolean {
        val size = paintedSize
        return enqueue(stamp, gesture = true, local = { scroll(dy) }) { handle, revision, epoch ->
            if (!gestures && stops != 0) return@enqueue 0
            if (!desktop) {
                if (stops == 0 && size !== rootSize) return@enqueue 0
                if (stops != 0 && !scrolling) return@enqueue 0
                scrolling = stops == 0
            }
            nativeScroll(handle, dx, dy, if (gestures) mods or 16 or stops else mods, x, y, revision, epoch)
        }
    }

    fun key(hid: Int, mods: Int, stamp: DesktopStamp?, text: ByteArray? = null) =
        enqueue(stamp, typing = true, bytes = text?.size ?: 0, local = { key(hid, mods) }) { handle, revision, epoch ->
            val press = nativeKey(handle, hid, 1, mods, revision, epoch)
            if (press < 0) return@enqueue press
            // The router pairs a commit with the preceding press, including unbound shortcuts.
            val commit = if (text == null) 0 else nativeText(handle, text, revision, epoch)
            val release = nativeKey(handle, hid, 0, mods, revision, epoch)
            if (commit < 0) commit else release
        }

    fun paste(bytes: ByteArray, stamp: DesktopStamp?, authorized: (readOnly: Boolean) -> Boolean): Boolean =
        enqueue(stamp, bytes = bytes.size, local = { return false }) { handle, revision, epoch ->
            synchronized(this) {
                // A receive batch can change the scene before the next paint.
                if (desktop && (!scene.desktopHasLayers || stamp != scene.desktopStamp)) return@enqueue 0
                if (sentFocus !== viewer.viewport.focus) return@enqueue 0
                if (!authorized(readOnly)) return@enqueue 0
                nativeText(handle, bytes, revision, epoch)
            }
        }

    fun editText(before: Int, after: Int, text: ByteArray, stamp: DesktopStamp?): Boolean {
        if (before !in 0..64 || after !in 0..64) return false
        return enqueue(stamp, typing = true, bytes = text.size,
            local = { if (!edit(before, text.decodeToString())) return false }) { handle, revision, epoch ->
            nativeText(handle, text, revision, epoch, before, after)
        }
    }

    @Synchronized private fun invalidateWriter() {
        writer = null
        input.clear()
        capture.reset()
        timings.cancelPending()
    }

    @Synchronized private fun resetInput() {
        invalidateWriter()
        scrolling = false
        synced = null
    }

    // JNI calls these synchronously inside nativeStep, on the handle's sole owner.
    private fun onFlushed() = timings.flushed(System.nanoTime())

    private fun onDesktopScene(id: Int, payload: ByteArray) {
        require(id == 0)
        scene.applyDesktop(payload)
        if (!scene.desktopHasLayers || snapshot?.matches(scene.desktopStamp) != true) invalidateWriter()
        desktopError = null
    }

    private fun hasDesktopStream(id: Int) = scene.hasDesktopStream(id)

    private fun onDesktopError(code: Int) {
        desktopError = if (code == -OsConstants.EACCES) "Workspace request denied"
            else "Workspace request rejected ($code)"
    }

    private fun onConfigure(id: Int, width: Int, height: Int, scale: Float, root: Boolean) {
        require(scale.isFinite() && scale > 0)
        if (root) {
            if (scene.root != id) {
                resetInput()
                title = ""
                rootSize = RootSize(width, height)
            } else rootSize = rootSize.resize(width, height)
        }
        scene.configure(id, width, height, root)
    }

    private fun onProbeReceive(end: Long) {
        if (BuildConfig.DEBUG) timings.correlated?.received(end, System.nanoTime())
    }
    private fun onDraw(id: Int, payload: ByteArray) {
        scene.stage(id, payload)
        if (BuildConfig.DEBUG) timings.correlated?.drawn(payload)
    }
    private fun onRaster(id: Int, x: Int, y: Int, width: Int, height: Int, argb: IntArray) =
        scene.tile(id, x, y, width, height, argb)
    private fun onEmbed(parent: Int, payload: ByteArray) = scene.embed(parent, payload)
    private fun onRemove(parent: Int, child: Int) = scene.remove(parent, child)
    private fun onDestroy(id: Int) {
        if (id == scene.root) {
            resetInput()
            rootSize = RootSize(0, 0)
        }
        scene.destroy(id)
    }
    private fun onCommit(id: Int) {
        scene.commit(id)
        val now = System.nanoTime()
        timings.committed(now)
        if (BuildConfig.DEBUG) timings.correlated?.committed(id, scene.committedCommands(id), now)
    }
    private fun onTitle(id: Int, utf8: ByteArray) {
        if (id == scene.root) title = String(utf8, 0, minOf(256, utf8.size), Charsets.UTF_8)
    }
    private fun onClipboard(id: Int, utf8: ByteArray) {
        val target = synchronized(this) {
            if (readOnly || sentFocus !== viewer.viewport.focus || changingInput()) return
            viewer.clipboardTarget() ?: return
        }
        if (target.connection !== this || !desktop && target.root != id) return
        val update = ClipboardUpdate(target, utf8)
        main.post {
            synchronized(this) {
                if (!changingInput()) viewer.receiveClipboard(update)
            }
        }
    }

    private fun onReadOnly(readOnly: Boolean) {
        if (this.readOnly == readOnly) return // Resize policy alone doesn't invalidate queued input.
        this.readOnly = readOnly
        resetInput()
    }
    private fun onCapabilities(scrollGestures: Boolean, textLimit: Int) {
        gestures = scrollGestures
        maxText = textLimit
    }
    private fun onPong(nonce: Long) = timings.pong(nonce, System.nanoTime())

    private fun presentable(): Boolean {
        val painted = viewer.presentedDesktop
        // A pending layout revision must not cancel an active IME in the same input epoch.
        return awaiting == null && retiring == null && scene.desktopHasLayers &&
            snapshot?.matches(scene.desktopStamp) == true &&
            (scene.desktopStamp == painted || writable && snapshot?.matches(painted) == true)
    }

    private fun changingInput() = requests.values.any { it.changesInput(snapshot?.selected) }

    @Synchronized private fun updateWriter() {
        if (readOnly || !presentable() || changingInput()) {
            if (writable) invalidateWriter()
        } else if (!writable) writer = Any()
    }

    private fun onMobileState(sequence: Long, session: Long, launch: String, epoch: Long, body: ByteArray) {
        val previous = snapshot
        require(previous == null || sequence.toULong() > previous.sequence.toULong())
        val key = if (session == 0L) null else MobileKey(session, launch)
        val state = try {
            MobileState.decode(sequence, key, epoch, body)
        } catch (failure: Exception) {
            throw IllegalArgumentException("Invalid workspace state", failure)
        }
        synchronized(this) {
            if (epoch != 0L) {
                require(epoch.toULong() > lastEpoch.toULong() || epoch == lastEpoch && key == lastOwner)
                lastEpoch = epoch
                lastOwner = key
            }
            if (previous?.selected != key || previous?.inputEpoch != epoch) invalidateWriter()
            snapshot = state
            if (awaiting == key || awaiting != null && state.sessions.none { it.key == awaiting }) awaiting = null
            if (retiring != key) retiring = null
            if (spectators.isNotEmpty()) spectators.retainAll(state.sessions.mapTo(mutableSetOf()) { it.key })
            readOnly = key in spectators
        }
        main.post {
            if (stopped) return@post
            val resume = if (mobileState == null && key == null) mobileGroups.selected else null
            mobileState = state
            mobileGroups.reconcile(state)
            if (resume != null && state.sessions.any { it.key == resume.key })
                mobileCommand(MobileAction.OPEN, resume.key, mode = if (resume.spectator) 1 else 0)
            onMobileStateChanged?.invoke(state)
        }
    }

    @Synchronized private fun onMobileResult(id: Int, code: Int, session: Long, launch: String) {
        val request = requests[id] ?: return
        require(request.sent)
        val key = if (session == 0L) null else MobileKey(session, launch)
        if (code == 0 && request.key != null && key != null) require(request.key == key)
        val target = key ?: request.key
        if (code == 0 && request.selects) {
            requireNotNull(target)
            if (request.mode == 1) spectators.add(target) else spectators.remove(target)
            awaiting = target.takeUnless { snapshot?.selected == it }
            readOnly = snapshot?.selected in spectators
        }
        if (code == 0 && request.closes && snapshot?.selected == target) retiring = target
        requests.remove(id)
        main.post {
            if (!stopped && code == 0 && target != null) {
                if (request.selects) mobileGroups.opened(target, request.mode == 1)
                if (request.closes) mobileGroups.closed(target)
                if (request.selects || request.closes) mobileState?.let { onMobileStateChanged?.invoke(it) }
            }
            request.done(MobileResult(id, code, key))
        }
    }
}
