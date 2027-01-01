package org.n2t.android

import java.io.Closeable
import java.io.DataInputStream
import java.io.IOException
import java.io.OutputStream
import java.net.InetSocketAddress
import java.net.Socket
import javax.crypto.Mac
import javax.crypto.spec.SecretKeySpec

internal class EnrollClient(private val host: String, private val enrollment: PairUri.Enrollment,
                            private val altHost: String? = null) : Closeable {
    private val primary = Socket()
    private val alternate = altHost?.let { Socket() }

    fun enroll(publicKey: String) = use {
        val socket = try {
            primary.connect(InetSocketAddress(host, enrollment.port), 5_000)
            primary
        } catch (failure: IOException) {
            if (alternate == null || alternate.isClosed) throw failure
            primary.close()
            alternate.connect(InetSocketAddress(altHost, enrollment.port), 5_000)
            alternate
        }
        socket.soTimeout = 5_000
        handshake(publicKey, DataInputStream(socket.getInputStream()), socket.getOutputStream())
    }

    internal fun handshake(publicKey: String, input: DataInputStream, output: OutputStream) {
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
        output.write(request)
        // The key may already be installed. Only pinned SSH login can resolve a lost acknowledgment.
        for (expected in "OK\n") {
            val byte = try { input.read() } catch (_: IOException) { return }
            if (byte == -1) return
            if (byte != expected.code) throw IOException("Enrollment rejected.")
        }
    }

    override fun close() {
        try { primary.close() } finally { alternate?.close() }
    }
}
