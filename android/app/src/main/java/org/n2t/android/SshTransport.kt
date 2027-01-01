package org.n2t.android

import android.os.ParcelFileDescriptor
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import android.system.ErrnoException
import android.system.Os
import android.system.OsConstants
import com.jcraft.jsch.ChannelExec
import com.jcraft.jsch.HostKey
import com.jcraft.jsch.HostKeyRepository
import com.jcraft.jsch.JSch
import com.jcraft.jsch.JSchChangedHostKeyException
import com.jcraft.jsch.JSchException
import com.jcraft.jsch.KeyPair
import com.jcraft.jsch.Session
import com.jcraft.jsch.SocketFactory
import com.jcraft.jsch.UserInfo
import com.jcraft.jsch.bc.KeyPairGenEdDSA
import com.jcraft.jsch.bc.SignatureEd25519
import java.io.ByteArrayOutputStream
import java.io.Closeable
import java.io.DataInputStream
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.net.InetSocketAddress
import java.net.Socket
import java.net.SocketException
import java.net.SocketTimeoutException
import java.net.UnknownHostException
import java.nio.file.Files
import java.nio.file.NoSuchFileException
import java.nio.file.StandardCopyOption
import java.security.KeyStore
import java.security.MessageDigest
import java.util.Base64
import java.util.concurrent.CancellationException
import java.util.concurrent.CompletableFuture
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.TimeoutException
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec
import kotlin.concurrent.thread

internal class ConnectDeadline(timeoutMs: Int) {
    private val end = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(timeoutMs.toLong())

    fun nanos(): Long = (end - System.nanoTime()).also {
        if (it <= 0) throw SocketTimeoutException()
    }

    // Both Socket and JSch interpret zero as an indefinite wait.
    fun millis() = TimeUnit.NANOSECONDS.toMillis(nanos()).toInt().coerceAtLeast(1)
}

internal class SshTransport private constructor(
    private val local: ParcelFileDescriptor,
    private val upload: Upload,
    private val connection: Closeable
) : Closeable {
    val fd: Int get() = local.fd
    private var closed = false

    private class Upload(bridge: ParcelFileDescriptor, timings: TypingTimings?) :
        ParcelFileDescriptor.AutoCloseInputStream(bridge) {
        val done = CountDownLatch(1)
        private val probe = timings?.let { TypingUpload { now -> it.correlated?.uploaded(now) } }

        // ChannelExec finishes each synchronous SSH write before reading again for EOF.
        override fun read(bytes: ByteArray, off: Int, len: Int): Int =
            debugTrace("SshTransport.upload") { super.read(bytes, off, len) }
                .also { count ->
                    if (count < 0) done.countDown()
                    else if (BuildConfig.DEBUG) probe?.read(bytes, off, count, System.nanoTime())
                }

        override fun close() {
            done.countDown() // Channel failure can close the stream before EOF.
            super.close()
        }
    }

    private class Download(bridge: ParcelFileDescriptor, private val timings: TypingTimings?) :
        ParcelFileDescriptor.AutoCloseOutputStream(bridge) {
        private var end = 0L

        override fun write(bytes: ByteArray, off: Int, len: Int) {
            if (BuildConfig.DEBUG) {
                end += len
                timings?.correlated?.downloaded(end, len, System.nanoTime())
            }
            debugTrace("SshTransport.download") { super.write(bytes, off, len) }
        }
    }

    fun drainUpload() {
        try {
            Os.shutdown(local.fileDescriptor, OsConstants.SHUT_WR)
            upload.done.await(100, TimeUnit.MILLISECONDS)
        } catch (_: ErrnoException) {
            // The socket has already failed. Proceed with teardown.
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        }
    }

    @Synchronized override fun close() {
        if (closed) return
        closed = true
        // JNI may still own a duplicate. Wake both ends before releasing our descriptors.
        runCatching { Os.shutdown(local.fileDescriptor, OsConstants.SHUT_RDWR) }
        runCatching { local.close() }
        runCatching { upload.close() }
        thread(name = "n2t-ssh-close") { connection.close() }
    }

    class HostKeyMismatchException : IllegalStateException("SSH host key does not match the saved fingerprint.")
    open class LoginException(message: String) : IllegalStateException(message)
    class AuthenticationException : LoginException("SSH authentication failed. Check the user and add this device’s public key to ~/.ssh/authorized_keys on the host.")

    internal class PinnedHostKeys(private val pin: String) : HostKeyRepository {
        override fun check(host: String, key: ByteArray): Int {
            val digest = MessageDigest.getInstance("SHA-256").digest(key)
            val fingerprint = "SHA256:" + Base64.getEncoder().withoutPadding().encodeToString(digest)
            return if (fingerprint == pin) HostKeyRepository.OK else HostKeyRepository.CHANGED
        }

        override fun getKnownHostsRepositoryID() = "n2t"
        override fun getHostKey() = emptyArray<HostKey>()
        override fun getHostKey(host: String?, type: String?) = getHostKey()
        override fun add(key: HostKey, user: UserInfo?) = throw UnsupportedOperationException()
        override fun remove(host: String?, type: String?) = throw UnsupportedOperationException()
        override fun remove(host: String?, type: String?, key: ByteArray?) = throw UnsupportedOperationException()
    }

    sealed interface Route {
        data class Tcp(val host: String) : Route
        data class Iroh(val endpointId: String) : Route
    }

    class Setup(private val route: Route? = null,
                internal val deadline: ConnectDeadline = ConnectDeadline(TIMEOUT_MS),
                private val dial: IrohDial = IrohBridge.Companion::startDial) : SocketFactory, Closeable {
        private val bridge = if (route is Route.Iroh) IrohBridge(dial) else null
        private val socket = bridge?.socket ?: Socket()
        @Volatile private var cancelRace: (() -> Unit)? = null

        fun checkActive() {
            if (socket.isClosed) throw CancellationException()
        }

        override fun createSocket(host: String, port: Int): Socket {
            checkActive()
            if (route is Route.Iroh)
                return checkNotNull(bridge).openSocket(route.endpointId, "n2t/ssh/1", null, deadline.millis()).first
            val address = InetSocketAddress(host, port)
            checkActive()
            socket.connect(address, deadline.millis())
            return socket
        }
        override fun getInputStream(socket: Socket) = socket.getInputStream()
        override fun getOutputStream(socket: Socket) = socket.getOutputStream()

        override fun close() {
            runCatching { (bridge ?: socket).close() }
            cancelRace?.invoke()
        }

        internal fun <T : Closeable> authenticate(profile: HostProfile, key: ByteArray,
                                                  login: (Route, ByteArray, Setup) -> T): T {
            checkActive()
            val routes = listOfNotNull(Route.Tcp(profile.host), profile.altHost?.let(Route::Tcp),
                profile.irohId?.let(Route::Iroh))
            // Even a single route may block in platform DNS beyond the socket timeout.
            val attempts = routes.map { Setup(it, deadline, dial) }
            val primaryDone = CountDownLatch(1)
            val winner = CompletableFuture<Result<Pair<Setup, T>>>()
            val errors = mutableListOf<Throwable>()
            fun loginError() = errors.firstOrNull { it is HostKeyMismatchException }
                ?: errors.firstOrNull { it is AuthenticationException }
            cancelRace = {
                winner.cancel(false)
                primaryDone.countDown()
                attempts.forEach { it.close() }
            }

            fun start(attempt: Setup) {
                // A losing worker can outlive withKey and its zeroed buffer.
                val copy = key.copyOf()
                thread(name = "n2t-ssh-login", isDaemon = true) {
                    val result = try {
                        runCatching {
                            attempt.checkActive()
                            deadline.nanos()
                            login(checkNotNull(attempt.route), copy, attempt)
                        }
                    } finally {
                        copy.fill(0)
                    }
                    result.onSuccess {
                        if (!winner.complete(Result.success(attempt to it))) it.close()
                    }.onFailure { failure ->
                        attempt.close()
                        synchronized(errors) {
                            errors.add(failure)
                            if (errors.size != attempts.size) return@synchronized
                            winner.complete(Result.failure(loginError() ?: errors.first()))
                        }
                    }
                    primaryDone.countDown()
                }
            }

            try {
                checkActive()
                deadline.nanos()
                start(attempts.first())
                if (attempts.size > 1)
                    primaryDone.await(minOf(deadline.nanos(), TimeUnit.MILLISECONDS.toNanos(250)), TimeUnit.NANOSECONDS)
                for (other in attempts.drop(1)) if (!winner.isDone) start(other)
                val (attempt, connection) = winner.get(deadline.nanos(), TimeUnit.NANOSECONDS).getOrThrow()
                deadline.nanos()
                checkActive()
                attempts.forEach { if (it !== attempt) it.close() }
                return connection
            } catch (failure: Throwable) {
                close()
                if (!winner.isCancelled) winner.getNow(null)?.getOrNull()?.second?.close()
                if (failure is TimeoutException || failure is SocketTimeoutException)
                    throw synchronized(errors) { loginError() } ?: loginFailure(SocketTimeoutException())
                throw failure
            }
        }
    }

    private class Connection(val session: Session, private val setup: Setup) : Closeable {
        override fun close() {
            // Interrupt a blocked network write before JSch tries to send channel close.
            setup.close()
            session.disconnect()
        }
    }

    companion object {
        private const val TIMEOUT_MS = 10_000
        private const val ALIAS = "n2t.ssh"
        private const val IV_BYTES = 12
        private const val MAX_BYTES = 4096

        init {
            JSch.setConfig("keypairgen.eddsa", KeyPairGenEdDSA::class.java.name)
            JSch.setConfig("keypairgen_fromprivate.eddsa", KeyPairGenEdDSA::class.java.name)
            JSch.setConfig("ssh-ed25519", SignatureEd25519::class.java.name)
        }

        private val discard = object : OutputStream() {
            override fun write(b: Int) {}
            override fun write(b: ByteArray, off: Int, len: Int) {}
        }

        internal fun command(managed: Boolean) =
            if (managed) "n2t desktop-stdio --headless" else "n2t bridge"

        fun open(profile: HostProfile, keyDirectory: File, managed: Boolean, setup: Setup,
                 timings: TypingTimings? = null): SshTransport {
            setup.checkActive()
            val (local, bridge) = ParcelFileDescriptor.createSocketPair()
            try {
                // ChannelExec pumps directly on its worker threads with socket backpressure.
                val upload = Upload(bridge, timings)
                val connection = withKey(keyDirectory, ::wrappingKey) { key ->
                    connect(profile, key, managed, upload, Download(bridge, timings), setup)
                }
                return SshTransport(local, upload, connection)
            } catch (failure: Throwable) {
                runCatching { bridge.close() }
                runCatching { local.close() }
                throw failure
            }
        }

        fun verify(profile: HostProfile, keyDirectory: File, setup: Setup) =
            verifyLogin(profile, keyDirectory, setup, null)

        fun verifyLogin(profile: HostProfile, keyDirectory: File, setup: Setup, enrollment: EnrollClient?) {
            setup.checkActive()
            withKey(keyDirectory, ::wrappingKey) { key ->
                if (enrollment != null) {
                    try {
                        enrollment.enroll(publicKey(key), setup.deadline)
                    } catch (_: IOException) {
                        throw LoginException("Could not enroll this device. Check the host and scan a fresh QR code.")
                    }
                }
                verify(profile, key, setup)
            }
        }

        @JvmOverloads
        internal fun verify(profile: HostProfile, key: ByteArray, setup: Setup = Setup()) {
            authenticate(profile, key, setup).close()
        }

        @JvmOverloads
        internal fun connect(profile: HostProfile, key: ByteArray, managed: Boolean,
                             input: InputStream, output: OutputStream, setup: Setup = Setup()): Closeable =
            authenticate(profile, key, setup) { session ->
                (session.openChannel("exec") as ChannelExec).apply {
                    setPty(false)
                    setCommand("PATH=\"\$HOME/.local/bin:\$PATH\" ${command(managed)}")
                    setInputStream(input)
                    setOutputStream(output)
                    setErrStream(discard)
                    setup.checkActive()
                    connect(setup.deadline.millis())
                }
            }

        private fun authenticate(profile: HostProfile, key: ByteArray, setup: Setup,
                                 onAuthenticated: (Session) -> Unit = {}): Closeable {
            val connection = setup.authenticate(profile, key) { route, identity, attempt ->
                val host = (route as? Route.Tcp)?.host ?: profile.host
                login(profile, host, identity, attempt)
            }
            try {
                setup.checkActive()
                onAuthenticated(connection.session)
                return connection
            } catch (failure: Throwable) {
                connection.close()
                throw loginFailure(failure)
            }
        }

        private fun login(profile: HostProfile, host: String, key: ByteArray, setup: Setup): Connection {
            val jsch = JSch()
            val session = jsch.getSession(requireNotNull(profile.sshUser), host, profile.port)
            val connection = Connection(session, setup)
            try {
                session.setSocketFactory(setup)
                session.hostKeyRepository = PinnedHostKeys(requireNotNull(profile.sshHostKey))
                session.setConfig("StrictHostKeyChecking", "yes")
                // Certificate verification can fall back to pinning just the embedded key.
                session.setConfig("server_host_key", session.getConfig("server_host_key")
                    .split(',').filterNot { "-cert-" in it }.joinToString(","))
                session.setConfig("PreferredAuthentications", "publickey")
                try {
                    jsch.addIdentity("n2t", key, null, null)
                    session.connect(setup.deadline.millis())
                } finally {
                    jsch.removeAllIdentity()
                }
                return connection
            } catch (failure: Throwable) {
                connection.close()
                throw loginFailure(failure)
            }
        }

        private fun loginFailure(failure: Throwable): Throwable {
            if (failure is CancellationException || failure !is Exception) return failure
            if (failure is JSchChangedHostKeyException) return HostKeyMismatchException()
            if (failure is JSchException && failure.message?.startsWith("Auth fail") == true)
                return AuthenticationException()
            if (generateSequence<Throwable>(failure) { it.cause }.any {
                    it is SocketException || it is SocketTimeoutException || it is UnknownHostException
                }) return LoginException("Cannot reach the SSH host. Check the address, port and network.")
            return LoginException("Unable to establish SSH connection.")
        }

        fun publicKey(keyDirectory: File): String = publicKey(keyDirectory, ::wrappingKey)

        internal fun publicKey(keyDirectory: File, wrappingKey: (Boolean) -> SecretKey): String =
            withKey(keyDirectory, wrappingKey) { publicKey(it) }

        internal fun publicKey(key: ByteArray): String {
            val pair = KeyPair.load(JSch(), key, null)
            try {
                require(pair.keyType == KeyPair.ED25519)
                return "ssh-ed25519 " + Base64.getEncoder().encodeToString(pair.publicKeyBlob)
            } finally {
                pair.dispose()
            }
        }

        internal fun generateKey(): ByteArray {
            val pair = KeyPair.genKeyPair(JSch(), KeyPair.ED25519)
            try {
                val bytes = ByteArrayOutputStream()
                pair.writeOpenSSHv1PrivateKey(bytes, null)
                return bytes.toByteArray()
            } finally {
                pair.dispose()
            }
        }

        private fun wrappingKey(create: Boolean): SecretKey {
            val store = KeyStore.getInstance("AndroidKeyStore").apply { load(null) }
            store.getKey(ALIAS, null)?.let { return it as SecretKey }
            check(create) { "SSH identity key is unavailable." }
            val spec = KeyGenParameterSpec.Builder(ALIAS,
                KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT)
                .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
                .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
                .setKeySize(256)
                .build()
            return KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, "AndroidKeyStore").run {
                init(spec)
                generateKey()
            }
        }

        private fun <T> withKey(directory: File, wrappingKey: (Boolean) -> SecretKey, use: (ByteArray) -> T): T {
            val key = loadOrCreate(directory, wrappingKey)
            try {
                return use(key)
            } finally {
                key.fill(0)
            }
        }

        @Synchronized private fun loadOrCreate(directory: File, wrappingKey: (Boolean) -> SecretKey): ByteArray {
            val file = directory.toPath().resolve("ssh.enc")
            val cipher = Cipher.getInstance("AES/GCM/NoPadding")
            val input = try {
                Files.newInputStream(file)
            } catch (_: NoSuchFileException) {
                null
            }
            if (input != null) {
                val bytes = DataInputStream(input).use { stream ->
                    val size = Files.size(file)
                    require(size in (IV_BYTES + 16L)..MAX_BYTES.toLong())
                    ByteArray(size.toInt()).also {
                        stream.readFully(it)
                        require(stream.read() == -1)
                    }
                }
                cipher.init(Cipher.DECRYPT_MODE, wrappingKey(false), GCMParameterSpec(128, bytes, 0, IV_BYTES))
                return cipher.doFinal(bytes, IV_BYTES, bytes.size - IV_BYTES)
            }

            cipher.init(Cipher.ENCRYPT_MODE, wrappingKey(true))
            val iv = cipher.iv
            check(iv.size == IV_BYTES)
            val key = generateKey()
            try {
                val bytes = iv + cipher.doFinal(key)
                check(bytes.size <= MAX_BYTES)
                val temporary = file.resolveSibling("ssh.tmp")
                Files.write(temporary, bytes)
                Files.move(temporary, file, StandardCopyOption.ATOMIC_MOVE)
                return key
            } catch (failure: Throwable) {
                key.fill(0)
                throw failure
            }
        }
    }
}
