package org.n2t.android

import android.content.Context
import java.io.Closeable
import java.io.IOException
import java.net.InetSocketAddress
import java.net.Socket
import java.security.SecureRandom
import java.util.concurrent.atomic.AtomicReference

internal typealias IrohDial = (String, String, ByteArray?, Int, ByteArray) -> Pair<Int, Closeable>

// One bridge per attempt. Native lookup and QUIC setup run behind the loopback listener.
internal class IrohBridge(private val dial: IrohDial = ::startDial) : Closeable {
    val socket = Socket()
    private val handle = AtomicReference<Closeable>()

    fun openSocket(endpointId: String, alpn: String, preface: ByteArray?, timeoutMs: Int): Pair<Socket, Closeable> {
        require(PairUri.irohId.matches(endpointId))
        if (socket.isClosed) throw IOException("P2P connection cancelled.")
        try {
            val token = ByteArray(32).also(SecureRandom()::nextBytes)
            val (port, cancellation) = dial(endpointId, alpn, preface, timeoutMs, token)
            handle.set(cancellation)
            // close() may have raced with dial before it returned the handle.
            if (socket.isClosed) throw IOException("P2P connection cancelled.")
            socket.connect(InetSocketAddress("127.0.0.1", port), timeoutMs)
            socket.getOutputStream().write(token)
            return socket to this
        } catch (failure: Throwable) {
            close()
            throw failure
        }
    }

    override fun close() {
        try { socket.close() } finally { handle.getAndSet(null)?.close() }
    }

    companion object {
        @Volatile private var context: Context? = null

        fun setContext(application: Context) {
            context = application.applicationContext
        }

        val supported = BuildConfig.IROH_ENABLED

        val available by lazy {
            supported && try {
                System.loadLibrary("n2t_iroh")
                nativeInit(checkNotNull(context))
                true
            } catch (_: LinkageError) {
                false
            } catch (_: Exception) {
                false
            }
        }

        fun startDial(id: String, alpn: String, preface: ByteArray?, timeoutMs: Int,
                      token: ByteArray): Pair<Int, Closeable> {
            if (!available) throw IOException("Iroh P2P is unavailable.")
            val result = nativeDialAuthenticated(id, alpn, preface, timeoutMs, token)
            if (result.size != 2 || result[1] !in 1L..65535L) {
                result.firstOrNull()?.let { nativeClose(it) }
                throw IOException("Invalid P2P listener.")
            }
            return result[1].toInt() to Closeable { nativeClose(result[0]) }
        }

        @JvmStatic private external fun nativeInit(context: Context)
        @JvmStatic private external fun nativeDialAuthenticated(id: String, alpn: String, preface: ByteArray?,
                                                                timeoutMs: Int, token: ByteArray): LongArray
        @JvmStatic private external fun nativeClose(handleId: Long)
    }
}
