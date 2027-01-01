package org.n2t.android

import com.jcraft.jsch.HostKeyRepository
import com.jcraft.jsch.JSch
import com.jcraft.jsch.KeyPair
import org.n2t.android.SshTransport.Route
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertSame
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.ByteArrayOutputStream
import java.io.Closeable
import java.io.DataInputStream
import java.io.IOException
import java.net.InetAddress
import java.net.ServerSocket
import java.security.GeneralSecurityException
import java.util.Base64
import java.util.concurrent.CancellationException
import java.util.concurrent.ConcurrentLinkedQueue
import java.util.concurrent.CountDownLatch
import java.util.concurrent.FutureTask
import java.util.concurrent.TimeUnit
import javax.crypto.KeyGenerator
import kotlin.concurrent.thread

class SshTransportTest {
    @get:Rule val temporary = TemporaryFolder()
    private val dual = HostProfile("desk", "lan", 22, "", "", "user", "SHA256:" + "A".repeat(43), "tail")
    private val id = "b".repeat(51) + "o"
    private val triple = dual.copy(irohId = id)

    @Test fun uploadTimesOnlyCompleteTextFramesAcrossSplitAndCoalescedReads() {
        fun frame(kind: Int, desktop: Boolean = false): ByteArray {
            val payload = if (desktop) 29 else 7
            return ByteArray(12 + payload).wire().apply {
                putInt(payload)
                putShort(if (desktop) 0x0709 else kind.toShort())
                if (desktop) putShort(28, kind.toShort())
            }.array()
        }
        val first = frame(0x0301) + frame(0x0302)
        val bytes = first + frame(0x0301, true) + frame(0x0302, true)
        for (split in 0..bytes.size) {
            val times = mutableListOf<Long>()
            val probe = TypingUpload { times.add(it) }
            probe.read(bytes, 0, split, 1)
            probe.read(bytes, split, bytes.size - split, 2)
            assertEquals(listOf(if (split >= first.size) 1L else 2L, if (split == bytes.size) 1L else 2L), times)
        }
    }

    @Test fun delayedPresentationKeepsCommittedCommandsAndDoesNotCreditALaterEcho() {
        val scene = Scene()
        scene.configure(1, 80, 24, true)
        val first = ByteArray(4)
        scene.stage(1, first)
        scene.commit(1)
        scene.stage(1, ByteArray(4))
        val frame = scene.snapshot()
        scene.commit(1)
        scene.clear()
        assertSame(first, frame.committedCommands(1).single())

        val timings = TypingTimings()
        timings.sent(0, 1, 2)
        timings.flushed(3)
        timings.committed(5)
        timings.posted(6, through = 4)
        assertFalse(timings.summary()!!.contains("post"))
        timings.posted(7, through = 5)
        assertTrue(timings.summary()!!.contains("Commit to surface post (n=1)"))
    }

    @Test fun sshSampleTracksTheChunkCompletingTheMatchedDraw() {
        val samples = mutableListOf<Pair<Long, Long>>()
        val probe = TypingProbe(1, "X", { _, _, _ -> }) { start, end -> samples.add(start to end) }
        val start = System.nanoTime()
        probe.sent(start, start, start)
        probe.uploaded(10)
        probe.flushed(11)
        probe.uploaded(12)
        probe.downloaded(100, 50, 20)
        probe.downloaded(140, 40, 30)
        probe.downloaded(200, 60, 40)
        val draw = ByteArray(45).wire().apply {
            putInt(41)
            putShort(4) // CELL_GRID_DELTA with one cell at (0, 0)
            putInt(35)
            putInt(22, 19)
            putInt(40, 1)
            put(44, 'X'.code.toByte())
        }.array()
        probe.received(140, 50)
        probe.drawn(draw)
        probe.received(190, 60)
        probe.committed(7, listOf(draw), 70)
        probe.posted(80) { false }
        assertTrue(samples.isEmpty())
        probe.posted(90) { it == 7 }
        if (BuildConfig.BUILD_TYPE == "release") assertFalse(BuildConfig.DEBUG)
        assertEquals(if (BuildConfig.BUILD_TYPE == "debug") listOf(10L to 30L) else emptyList(), samples)
    }

    @Test fun fastPrimarySkipsAlternateAndFastFailureStartsItImmediately() {
        val hosts = mutableListOf<Route>()
        val connection = Closeable {}
        val key = byteArrayOf(42)
        SshTransport.Setup().use { setup ->
            assertSame(connection, setup.authenticate(triple, key) { host, _, _ ->
                hosts.add(host)
                connection
            })
        }
        assertEquals(listOf(Route.Tcp("lan")), hosts)
        hosts.clear()
        SshTransport.Setup().use { setup ->
            val start = System.nanoTime()
            assertSame(connection, setup.authenticate(dual, key) { host, _, _ ->
                hosts.add(host)
                if (host == Route.Tcp("lan")) throw SshTransport.LoginException("unreachable")
                assertTrue(TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - start) < 250)
                connection
            })
        }
        assertEquals(listOf(Route.Tcp("lan"), Route.Tcp("tail")), hosts)
        assertArrayEquals(byteArrayOf(42), key)
    }

    @Test fun pendingLoginGivesPrimaryAHeadStartAndClosesEvenALateAuthenticatedLoser() {
        val entered = CountDownLatch(1)
        val release = CountDownLatch(1)
        val closed = CountDownLatch(1)
        val connection = Closeable {}
        lateinit var primary: SshTransport.Setup
        val start = System.nanoTime()
        SshTransport.Setup().use { setup ->
            val winner = setup.authenticate(dual, byteArrayOf(42)) { host, _, attempt ->
                if (host == Route.Tcp("lan")) {
                    primary = attempt
                    entered.countDown()
                    release.await(5, TimeUnit.SECONDS)
                    Closeable { closed.countDown() }
                } else {
                    assertTrue(entered.await(2, TimeUnit.SECONDS))
                    assertTrue(TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - start) >= 200)
                    connection
                }
            }
            assertSame(connection, winner)
            assertThrows(CancellationException::class.java) { primary.checkActive() }
            release.countDown()
            assertTrue(closed.await(2, TimeUnit.SECONDS))
        }
    }

    @Test fun unavailableNativeLibraryLeavesTcpUsable() {
        assertFalse(IrohBridge.available)
        IrohBridge().use { bridge ->
            assertThrows(IOException::class.java) { bridge.openSocket(id, "n2t/ssh/1", null, 1000) }
        }
        SshTransport.Setup().use { setup ->
            val connection = Closeable {}
            assertSame(connection, setup.authenticate(triple, byteArrayOf()) { route, _, attempt ->
                when (route) {
                    Route.Tcp("lan") -> throw SshTransport.LoginException("unreachable")
                    Route.Tcp("tail") -> connection
                    else -> attempt.createSocket("lan", 22)
                }
            })
        }
    }

    @Test fun authenticatedAlternateCancelsPendingIrohWithoutWaitingForLogin() {
        ServerSocket(0, 1, InetAddress.getByName("127.0.0.1")).use { server ->
            val cancelled = CountDownLatch(1)
            val reading = CountDownLatch(1)
            val connection = Closeable {}
            lateinit var expectedToken: ByteArray
            val setup = SshTransport.Setup { endpoint, alpn, preface, timeout, token ->
                assertEquals(id, endpoint)
                assertEquals("n2t/ssh/1", alpn)
                assertEquals(null, preface)
                assertTrue(timeout > 0)
                expectedToken = token.copyOf()
                server.localPort to Closeable { cancelled.countDown() }
            }
            setup.use {
                val winner = setup.authenticate(triple, byteArrayOf(42)) { route, _, attempt ->
                    when (route) {
                        Route.Tcp("lan") -> throw SshTransport.LoginException("unreachable")
                        Route.Tcp("tail") -> {
                            assertTrue(reading.await(2, TimeUnit.SECONDS))
                            connection
                        }
                        else -> {
                            assertEquals(Route.Iroh(id), route)
                            val socket = attempt.createSocket("lan", 22)
                            reading.countDown()
                            socket.getInputStream().read()
                            error("Iroh login never authenticated")
                        }
                    }
                }
                assertSame(connection, winner)
                assertEquals(0L, cancelled.count)
                server.accept().use { peer ->
                    peer.soTimeout = 2_000
                    val input = DataInputStream(peer.getInputStream())
                    assertTrue(expectedToken.contentEquals(ByteArray(32).also(input::readFully)))
                    assertEquals(-1, input.read())
                }
            }
        }
    }

    @Test fun irohCanWinAfterTcpFailuresAndItsHandleLivesUntilClose() {
        ServerSocket(0, 1, InetAddress.getByName("127.0.0.1")).use { server ->
            var closes = 0
            SshTransport.Setup { _, _, _, _, _ -> server.localPort to Closeable { closes++ } }.use { setup ->
                val winner = setup.authenticate(triple, byteArrayOf(42)) { route, _, attempt ->
                    if (route is Route.Tcp) throw SshTransport.AuthenticationException()
                    attempt.createSocket("lan", 22)
                    attempt
                }
                assertEquals(0, closes)
                winner.close()
            }
            assertEquals(1, closes)
        }
    }

    @Test fun cancellationDuringNativeDialReleasesLateHandle() {
        val entered = CountDownLatch(1)
        val release = CountDownLatch(1)
        val closed = CountDownLatch(1)
        SshTransport.Setup { _, _, _, _, _ ->
            entered.countDown()
            release.await(5, TimeUnit.SECONDS)
            1 to Closeable { closed.countDown() }
        }.use { setup ->
            val pending = FutureTask {
                runCatching {
                    setup.authenticate(triple.copy(altHost = null), byteArrayOf()) { route, _, attempt ->
                        if (route is Route.Tcp) throw SshTransport.LoginException("unreachable")
                        attempt.createSocket("lan", 22)
                    }
                }
            }
            thread(isDaemon = true) { pending.run() }
            assertTrue(entered.await(2, TimeUnit.SECONDS))
            setup.close()
            assertTrue(pending.get(2, TimeUnit.SECONDS).exceptionOrNull() is CancellationException)
            release.countDown()
            assertTrue(closed.await(2, TimeUnit.SECONDS))
        }
    }

    @Test fun cancellationInterruptsBothPendingSockets() {
        ServerSocket(0, 2, InetAddress.getLoopbackAddress()).use { server ->
            server.soTimeout = 5_000
            SshTransport.Setup().use { setup ->
                val pending = FutureTask {
                    runCatching {
                        setup.authenticate(dual, byteArrayOf()) { _, _, attempt ->
                            val socket = attempt.createSocket(server.inetAddress.hostAddress!!, server.localPort)
                            socket.getInputStream().read()
                            socket
                        }
                    }
                }
                thread(isDaemon = true) { pending.run() }
                server.accept().use { primary ->
                    server.accept().use { alternate ->
                        setup.close()
                        assertTrue(pending.get(2, TimeUnit.SECONDS).exceptionOrNull() is CancellationException)
                        for (socket in listOf(primary, alternate)) {
                            socket.soTimeout = 2_000
                            assertEquals(-1, socket.getInputStream().read())
                        }
                    }
                }
            }
        }
    }

    @Test fun deadlineClosesSingleAndRacingAttemptsAndDiscardsLateWinners() {
        for (profile in listOf(dual.copy(altHost = null), dual)) {
            val count = if (profile.altHost == null) 1 else 2
            val attempts = ConcurrentLinkedQueue<SshTransport.Setup>()
            val release = CountDownLatch(1)
            val closed = CountDownLatch(count)
            val setup = SshTransport.Setup(deadline = ConnectDeadline(600))
            val result = FutureTask {
                runCatching {
                    setup.authenticate(profile, byteArrayOf(42)) { _, _, attempt ->
                        assertSame(setup.deadline, attempt.deadline)
                        attempts.add(attempt)
                        release.await(5, TimeUnit.SECONDS)
                        Closeable { closed.countDown() }
                    }
                }
            }
            thread(isDaemon = true) { result.run() }
            try {
                assertTrue(result.get(2, TimeUnit.SECONDS).exceptionOrNull() is SshTransport.LoginException)
                assertEquals(count, attempts.size)
                for (attempt in attempts) assertThrows(CancellationException::class.java) { attempt.checkActive() }
            } finally {
                release.countDown()
                setup.close()
            }
            assertTrue(closed.await(2, TimeUnit.SECONDS))
        }
    }

    @Test fun failedRacePreservesMismatchAndAuthenticationErrorsInEitherOrder() {
        val mismatch = SshTransport.HostKeyMismatchException()
        val auth = SshTransport.AuthenticationException()
        val network = SshTransport.LoginException("unreachable")
        for ((reason, other) in listOf(mismatch to network, auth to network, mismatch to auth)) {
            for (endpoint in listOf("lan", "tail")) {
                val failure = assertThrows(IllegalStateException::class.java) {
                    SshTransport.Setup().authenticate<Closeable>(triple, byteArrayOf()) { host, _, _ ->
                        throw if (host == Route.Tcp(endpoint)) reason else other
                    }
                }
                assertSame(reason, failure)
            }
        }
    }

    @Test fun stalledAlternateDoesNotMaskAPrimaryPinMismatch() {
        val release = CountDownLatch(1)
        try {
            assertThrows(SshTransport.HostKeyMismatchException::class.java) {
                SshTransport.Setup(deadline = ConnectDeadline(400)).authenticate(dual, byteArrayOf()) { route, _, _ ->
                    if (route == Route.Tcp("lan")) throw SshTransport.HostKeyMismatchException()
                    release.await(2, TimeUnit.SECONDS)
                    Closeable {}
                }
            }
        } finally {
            release.countDown()
        }
    }

    @Test fun cancelledSetupStopsBeforeKeyLoadingOrAuthentication() {
        val profile = HostProfile("desk", "desk", 22, "", "", "user", "SHA256:" + "A".repeat(43))
        val setup = SshTransport.Setup()
        setup.close()
        assertThrows(CancellationException::class.java) {
            SshTransport.verify(profile, temporary.root, setup)
        }
        assertThrows(CancellationException::class.java) {
            SshTransport.open(profile, temporary.root, true, setup)
        }
        assertThrows(CancellationException::class.java) {
            SshTransport.connect(profile, byteArrayOf(), false, byteArrayOf().inputStream(), ByteArrayOutputStream(), setup)
        }
    }

    @Test fun openSshKeyReloadsAndExportsOnlyThePublicBlob() {
        val key = SshTransport.generateKey()
        assertTrue(key.decodeToString().startsWith("-----BEGIN OPENSSH PRIVATE KEY-----"))
        val exported = SshTransport.publicKey(key)
        assertTrue(Regex("ssh-ed25519 [A-Za-z0-9+/]{68}").matches(exported))
        assertEquals(exported, SshTransport.publicKey(key))
        assertNotEquals(exported, SshTransport.publicKey(SshTransport.generateKey()))

        val pair = KeyPair.load(JSch(), key, null)
        try {
            assertArrayEquals(pair.publicKeyBlob, Base64.getDecoder().decode(exported.substringAfter(' ')))
            val message = "n2t".toByteArray()
            val verifier = pair.verifier
            verifier.update(message)
            assertTrue(verifier.verify(pair.getSignature(message)))
        } finally {
            pair.dispose()
        }
    }

    @Test fun encryptedIdentitySurvivesReloadAndIsNeverReplacedOnReadFailure() {
        val directory = temporary.newFolder()
        val generator = KeyGenerator.getInstance("AES").apply { init(256) }
        val key = generator.generateKey()
        val exported = SshTransport.publicKey(directory) { create ->
            assertTrue(create)
            key
        }
        fun reload() = SshTransport.publicKey(directory) { create ->
            assertFalse(create)
            key
        }
        val file = directory.listFiles()!!.single()
        val encrypted = file.readBytes()
        assertFalse(encrypted.decodeToString().contains("PRIVATE KEY"))
        assertEquals(exported, reload())
        assertThrows(GeneralSecurityException::class.java) {
            SshTransport.publicKey(directory) { generator.generateKey() }
        }
        assertArrayEquals(encrypted, file.readBytes())
        encrypted[0] = (encrypted[0].toInt() xor 1).toByte()
        file.writeBytes(encrypted)
        assertThrows(GeneralSecurityException::class.java) { reload() }
        assertArrayEquals(encrypted, file.readBytes())
        for (size in listOf(0, 4097)) {
            file.writeBytes(ByteArray(size))
            assertThrows(IllegalArgumentException::class.java) { reload() }
            assertEquals(size.toLong(), file.length())
        }
    }

    @Test fun pinCoversTheExactOpenSshBlob() {
        val blob = Base64.getDecoder().decode(
            "AAAAC3NzaC1lZDI1NTE5AAAAIAABAgMEBQYHCAkKCwwNDg8QERITFBUWFxgZGhscHR4f")
        val repository = SshTransport.PinnedHostKeys("SHA256:ZkAslGjFiUHdGf/WUL8rQvkib4PTvQatUV0OUQSncCA")
        val host = "[desk]:2222"
        assertEquals(HostKeyRepository.OK, repository.check(host, blob))
        assertEquals(HostKeyRepository.CHANGED, repository.check(host, blob.copyOfRange(19, blob.size)))
        assertEquals(HostKeyRepository.CHANGED, repository.check(host, blob + 0))
        blob[blob.lastIndex] = 0
        assertEquals(HostKeyRepository.CHANGED, repository.check(host, blob))
    }

    @Test fun onlyFixedExecCommandsAreUsed() {
        assertEquals("n2t bridge", SshTransport.command(false))
        assertEquals("n2t desktop-stdio --headless", SshTransport.command(true))
    }
}
