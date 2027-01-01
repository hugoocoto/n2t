package org.n2t.android

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.ByteArrayOutputStream
import java.io.Closeable
import java.io.DataInputStream
import java.io.IOException
import java.net.InetAddress
import java.net.ServerSocket
import java.net.SocketTimeoutException
import java.security.MessageDigest
import java.util.concurrent.CountDownLatch
import java.util.concurrent.FutureTask
import java.util.concurrent.TimeUnit
import kotlin.concurrent.thread

private val nonce = "0123456789abcdef".repeat(4)
private const val publicKey = "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIAABAgMEBQYHCAkKCwwNDg8QERITFBUWFxgZGhscHR4f"
private val token = "FA01".repeat(16)
private val id = "b".repeat(51) + "o"
private const val proof = "3c90d639974d9ebd4430ba90b5e494d5663aa0ca051dcd9359572df587ae6b4f"
private val request = "$proof $publicKey n2t-android\n".toByteArray()

class EnrollClientTest {
    private val output = ByteArrayOutputStream()

    private fun handshake(data: String, key: String = publicKey) {
        EnrollClient("localhost", PairUri.Enrollment(1, token)).use {
            it.handshake(key, DataInputStream(data.byteInputStream()), output)
        }
    }

    @Test fun sendsExactHmacAndKeyLine() {
        handshake("$nonce\nOK\n")
        assertArrayEquals(request, output.toByteArray())
    }

    @Test fun aLateChallengeCannotAuthorizeAKey() {
        EnrollClient("localhost", PairUri.Enrollment(1, token)).use { client ->
            val input = DataInputStream("$nonce\n".byteInputStream())
            assertThrows(SocketTimeoutException::class.java) {
                client.handshake(publicKey, input, output, ConnectDeadline(0))
            }
        }
        assertEquals(0, output.size())
    }

    @Test fun rejectsMalformedChallengesWithoutSendingTheKey() {
        for (challenge in listOf("", nonce, nonce.drop(1) + "\n", nonce + "0\n", nonce + "\r\n",
                nonce.uppercase() + "\n", "z" + nonce.drop(1) + "\n")) {
            assertThrows(IOException::class.java) { handshake(challenge) }
        }
        assertEquals(0, output.size())
    }

    @Test fun rejectsExtraLinesAndOversizedKeys() {
        for (key in listOf("$publicKey\n$publicKey", publicKey + "x".repeat(512))) {
            assertThrows(IllegalArgumentException::class.java) { handshake("$nonce\nOK\n", key) }
        }
        assertEquals(0, output.size())
    }

    @Test fun lostAcknowledgmentDefersToSshButInvalidRepliesFail() {
        for (reply in listOf("", "O", "OK")) {
            output.reset()
            handshake("$nonce\n$reply")
            assertArrayEquals(request, output.toByteArray())
        }
        for (reply in listOf("N", "ON", "ok\n", "OK\r\n", "OK \n", "NO\n")) {
            assertThrows(IOException::class.java) { handshake("$nonce\n$reply") }
        }
    }

    @Test fun irohRunsOnlyAfterBothTcpConnectionsFailAndSendsRawSelector() {
        val expected = MessageDigest.getInstance("SHA-256")
            .digest(("n2t-iroh-enroll:" + token.lowercase()).toByteArray(Charsets.US_ASCII))
        val lowercase = irohSelector(token.lowercase())
        assertArrayEquals(expected, lowercase)
        assertArrayEquals(lowercase, irohSelector(token.uppercase()))
    }

    private fun irohSelector(token: String): ByteArray {
        ServerSocket(0, 1, InetAddress.getByName("127.0.0.1")).use { server ->
            server.soTimeout = 5_000
            val enrollment = PairUri.Enrollment(server.localPort, token)
            lateinit var selector: ByteArray
            var closes = 0
            val client = EnrollClient("127.0.0.2", enrollment, "127.0.0.3", id) { endpoint, alpn, preface, timeout, _ ->
                assertEquals(id, endpoint)
                assertEquals("n2t/enroll/1", alpn)
                assertTrue(timeout > 0)
                selector = checkNotNull(preface)
                server.localPort to Closeable { closes++ }
            }
            client.use {
                val result = FutureTask { client.enroll(publicKey) }
                thread(isDaemon = true) { result.run() }
                server.accept().use { peer ->
                    peer.soTimeout = 5_000
                    val input = DataInputStream(peer.getInputStream())
                    input.readFully(ByteArray(32))
                    peer.getOutputStream().write("$nonce\n".toByteArray())
                    assertArrayEquals(request, ByteArray(request.size).also(input::readFully))
                    peer.getOutputStream().write("OK\n".toByteArray())
                    result.get(2, TimeUnit.SECONDS)
                }
            }
            assertEquals(1, closes)
            return selector
        }
    }
}

class EnrollLoopbackTest {
    @Test fun tricklingChallengeCannotRestartTheDeadlineOrSendAProof() {
        ServerSocket(0, 1, InetAddress.getLoopbackAddress()).use { server ->
            server.soTimeout = 2_000
            val enrollment = PairUri.Enrollment(server.localPort, token)
            EnrollClient(server.inetAddress.hostAddress!!, enrollment).use { client ->
                val result = FutureTask { runCatching { client.enroll(publicKey, ConnectDeadline(400)) } }
                thread(isDaemon = true) { result.run() }
                server.accept().use { peer ->
                    peer.soTimeout = 1_500
                    thread(isDaemon = true) {
                        runCatching {
                            for (byte in "$nonce\n".toByteArray()) {
                                peer.getOutputStream().write(byte.toInt())
                                Thread.sleep(40)
                            }
                        }
                    }
                    assertTrue(result.get(2, TimeUnit.SECONDS).exceptionOrNull() is SocketTimeoutException)
                    assertEquals(-1, peer.getInputStream().read())
                }
            }
        }
    }

    @Test fun timeoutCancelsNativeDialEvenWhenItsHandleArrivesLate() {
        val entered = CountDownLatch(1)
        val release = CountDownLatch(1)
        val closed = CountDownLatch(1)
        val enrollment = PairUri.Enrollment(1, token)
        EnrollClient("127.0.0.1", enrollment, irohId = id) { _, _, _, _, _ ->
            entered.countDown()
            release.await(5, TimeUnit.SECONDS)
            1 to Closeable { closed.countDown() }
        }.use { client ->
            val result = FutureTask { runCatching { client.enroll(publicKey, ConnectDeadline(400)) } }
            thread(isDaemon = true) { result.run() }
            assertTrue(entered.await(2, TimeUnit.SECONDS))
            assertTrue(result.get(2, TimeUnit.SECONDS).exceptionOrNull() is SocketTimeoutException)
            release.countDown()
            assertTrue(closed.await(2, TimeUnit.SECONDS))
        }
    }

    @Test fun aConnectedPrimaryNeverRetriesTheChallengeOrProofOnTheAlternate() {
        ServerSocket(0, 1, InetAddress.getByName("127.0.0.1")).use { primary ->
            ServerSocket(primary.localPort, 1, InetAddress.getByName("127.0.0.2")).use { alternate ->
                primary.soTimeout = 5_000
                alternate.soTimeout = 200
                val enrollment = PairUri.Enrollment(primary.localPort, token)
                EnrollClient("127.0.0.1", enrollment, "127.0.0.2", id) { _, _, _, _, _ ->
                    error("Never retry a rejected enrollment over Iroh")
                }.use { client ->
                    val result = FutureTask { runCatching { client.enroll(publicKey) } }
                    thread(isDaemon = true) { result.run() }
                    primary.accept().use { peer ->
                        peer.getOutputStream().write("$nonce\nNO\n".toByteArray())
                        assertTrue(result.get(2, TimeUnit.SECONDS).exceptionOrNull() is IOException)
                    }
                    assertThrows(SocketTimeoutException::class.java) { alternate.accept().close() }
                }
            }
        }
    }

    private fun exchange(reply: String, fallback: Boolean = false): Result<Unit> {
        val loopback = InetAddress.getByName("127.0.0.1")
        return ServerSocket(0, 1, loopback).use { server ->
            server.soTimeout = 5_000
            val enrollment = PairUri.Enrollment(server.localPort, token)
            val host = if (fallback) "127.0.0.2" else "127.0.0.1"
            EnrollClient(host, enrollment, if (fallback) "127.0.0.1" else null, id) { _, _, _, _, _ ->
                error("Never retry a connected TCP enrollment over Iroh")
            }.use { client ->
                val result = FutureTask { runCatching { client.enroll(publicKey) } }
                thread(isDaemon = true) { result.run() }
                server.accept().use { peer ->
                    peer.soTimeout = 5_000
                    val output = peer.getOutputStream()
                    output.write(nonce.take(21).toByteArray())
                    output.write((nonce.drop(21) + "\n").toByteArray())
                    val input = DataInputStream(peer.getInputStream())
                    assertArrayEquals(request, ByteArray(request.size).also(input::readFully))
                    output.write(reply.toByteArray())
                    peer.shutdownOutput()
                    assertEquals(-1, input.read())
                }
                result.get(6, TimeUnit.SECONDS)
            }
        }
    }

    @Test fun pairsOverLoopback() {
        exchange("OK\n").getOrThrow()
        exchange("OK\n", fallback = true).getOrThrow()
        exchange("").getOrThrow()
        assertTrue(exchange("NO\n").exceptionOrNull() is IOException)
    }
}
