package org.n2t.android

import java.io.Closeable
import java.io.DataInputStream
import java.io.IOException
import java.io.OutputStream
import java.net.InetSocketAddress
import java.net.Socket
import java.net.SocketTimeoutException
import java.security.MessageDigest
import java.util.concurrent.CancellationException
import java.util.concurrent.FutureTask
import java.util.concurrent.TimeUnit
import java.util.concurrent.TimeoutException
import javax.crypto.Mac
import javax.crypto.spec.SecretKeySpec
import kotlin.concurrent.thread

internal class EnrollClient(host: String, private val enrollment: PairUri.Enrollment,
                            altHost: String? = null, private val irohId: String? = null,
                            dial: IrohDial = IrohBridge.Companion::startDial) : Closeable {
    private val tcp = listOfNotNull(host, altHost).map { it to Socket() }
    private val bridge = irohId?.let { IrohBridge(dial) }
    @Volatile private var closed = false
    @Volatile private var pending: FutureTask<Result<Unit>>? = null
    @Volatile private var proofSent = false

    private fun connect(deadline: ConnectDeadline): Socket {
        for ((index, route) in tcp.withIndex()) {
            if (closed) throw IOException("Enrollment cancelled.")
            val (host, socket) = route
            try {
                deadline.nanos()
                val address = InetSocketAddress(host, enrollment.port)
                val routesLeft = tcp.size - index + if (bridge == null) 0 else 1
                socket.connect(address, (deadline.millis() / routesLeft).coerceAtLeast(1))
                return socket
            } catch (failure: IOException) {
                if (closed || (index == tcp.lastIndex && bridge == null)) throw failure
                socket.close()
            }
        }
        val selector = MessageDigest.getInstance("SHA-256")
            .digest("n2t-iroh-enroll:${enrollment.token.lowercase()}".toByteArray(Charsets.US_ASCII))
        return checkNotNull(bridge).openSocket(checkNotNull(irohId), "n2t/enroll/1", selector, deadline.millis()).first
    }

    fun enroll(publicKey: String, deadline: ConnectDeadline = ConnectDeadline(5_000)) = use {
        // DNS and native dial may ignore interruption. Closing the sockets also
        // prevents a late result from starting a challenge after cancellation.
        val task = FutureTask {
            runCatching {
                val socket = connect(deadline)
                socket.soTimeout = minOf(5_000, deadline.millis())
                handshake(publicKey, DataInputStream(socket.getInputStream()), socket.getOutputStream(), deadline)
            }
        }
        pending = task
        if (closed) throw IOException("Enrollment cancelled.")
        thread(name = "n2t-enroll", isDaemon = true) { task.run() }
        try {
            task.get(deadline.nanos(), TimeUnit.NANOSECONDS).getOrThrow()
        } catch (_: TimeoutException) {
            if (!proofSent) throw SocketTimeoutException()
        } catch (_: CancellationException) {
            throw IOException("Enrollment cancelled.")
        }
    }

    internal fun handshake(publicKey: String, input: DataInputStream, output: OutputStream,
                           deadline: ConnectDeadline? = null) {
        require(Regex("ssh-ed25519 [A-Za-z0-9+/]{68}").matches(publicKey))
        val keyLine = "$publicKey n2t-android"
        val nonce = ByteArray(64).also(input::readFully).decodeToString()
        if (!Regex("[0-9a-f]{64}").matches(nonce) || input.read() != '\n'.code)
            throw IOException("Invalid enrollment challenge.")

        val mac = Mac.getInstance("HmacSHA256")
        mac.init(SecretKeySpec(enrollment.token.hexToByteArray(), "HmacSHA256"))
        val proof = mac.doFinal("n2t-enroll-v1\n$nonce\n$keyLine".toByteArray()).toHexString()
        val request = "$proof $keyLine\n".toByteArray()
        require(request.size <= 512)
        deadline?.nanos()
        output.write(request)
        proofSent = true
        // The key may already be installed. Only pinned SSH login can resolve a lost acknowledgment.
        for (expected in "OK\n") {
            val byte = try { input.read() } catch (_: IOException) { return }
            if (byte == -1) return
            if (byte != expected.code) throw IOException("Enrollment rejected.")
        }
    }

    override fun close() {
        closed = true
        pending?.cancel(false)
        tcp.forEach { (_, socket) -> runCatching { socket.close() } }
        bridge?.close()
    }
}
