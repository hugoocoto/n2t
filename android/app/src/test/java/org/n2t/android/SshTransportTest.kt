package org.n2t.android

import com.jcraft.jsch.HostKeyRepository
import com.jcraft.jsch.JSch
import com.jcraft.jsch.KeyPair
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
import java.net.InetAddress
import java.net.ServerSocket
import java.security.GeneralSecurityException
import java.util.Base64
import java.util.concurrent.CancellationException
import java.util.concurrent.CountDownLatch
import java.util.concurrent.FutureTask
import java.util.concurrent.TimeUnit
import javax.crypto.KeyGenerator
import kotlin.concurrent.thread

class SshTransportTest {
    @get:Rule val temporary = TemporaryFolder()
    private val dual = HostProfile("desk", "lan", 22, "", "", "user", "SHA256:" + "A".repeat(43), "tail")

    @Test fun fastPrimarySkipsAlternateAndFastFailureStartsItImmediately() {
        val hosts = mutableListOf<String>()
        val connection = Closeable {}
        val key = byteArrayOf(42)
        SshTransport.Setup().use { setup ->
            assertSame(connection, setup.authenticate(dual, key) { host, _, _ ->
                hosts.add(host)
                connection
            })
        }
        assertEquals(listOf("lan"), hosts)
        hosts.clear()
        SshTransport.Setup().use { setup ->
            val start = System.nanoTime()
            assertSame(connection, setup.authenticate(dual, key) { host, _, _ ->
                hosts.add(host)
                if (host == "lan") throw SshTransport.LoginException("unreachable")
                assertTrue(TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - start) < 250)
                connection
            })
        }
        assertEquals(listOf("lan", "tail"), hosts)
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
                if (host == "lan") {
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

    @Test fun failedRacePreservesMismatchAndAuthenticationErrorsInEitherOrder() {
        val mismatch = SshTransport.HostKeyMismatchException()
        val auth = SshTransport.AuthenticationException()
        val network = SshTransport.LoginException("unreachable")
        for ((reason, other) in listOf(mismatch to network, auth to network, mismatch to auth)) {
            for (endpoint in listOf("lan", "tail")) {
                val failure = assertThrows(IllegalStateException::class.java) {
                    SshTransport.Setup().authenticate<Closeable>(dual, byteArrayOf()) { host, _, _ ->
                        throw if (host == endpoint) reason else other
                    }
                }
                assertSame(reason, failure)
            }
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
