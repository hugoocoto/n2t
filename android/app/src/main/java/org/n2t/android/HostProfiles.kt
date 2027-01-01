package org.n2t.android

import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.nio.file.Files
import java.nio.file.NoSuchFileException
import java.nio.file.StandardCopyOption
import java.security.KeyStore
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec

internal data class HostProfile(
    val name: String,
    val host: String,
    val port: Int,
    val pin: String,
    val psk: String,
    val sshUser: String? = null,
    val sshHostKey: String? = null,
    val altHost: String? = null,
    val irohId: String? = null
) {
    init {
        require(validName(name) && validHost(host) && port in 1..65535)
        if (sshUser == null) {
            require(sshHostKey == null && altHost == null && irohId == null && hex.matches(pin) && hex.matches(psk))
        } else {
            require(altHost == null || PairUri.validAlternate(host, altHost))
            require(irohId == null || PairUri.irohId.matches(irohId))
            require(pin.isEmpty() && psk.isEmpty())
            require(validHost(sshUser) && !sshUser.startsWith('-'))
            require(sshHostKey != null && fingerprint.matches(sshHostKey))
        }
    }

    fun sameEndpoint(other: HostProfile) = port == other.port && sshUser == other.sshUser &&
        (hasHost(other.host) || (other.altHost != null && hasHost(other.altHost)) ||
            (irohId != null && irohId == other.irohId))

    private fun hasHost(address: String) = sameHost(host, address) || (altHost != null && sameHost(altHost, address))

    fun canMergeScan(saved: HostProfile) = sshHostKey == saved.sshHostKey && sameEndpoint(saved)

    // A two-address scan can match a named profile and a second profile with the P2P route.
    fun savedP2pRoute(profiles: List<HostProfile>) = profiles.firstOrNull { it.irohId != null && sameEndpoint(it) }

    // A single-address QR can renew access without discarding the other route or changing the workspace key.
    fun keepsSavedRoutes(saved: HostProfile) = altHost == null && saved.altHost != null &&
        saved.hasHost(host) && canMergeScan(saved)

    fun mergeScan(saved: HostProfile): HostProfile {
        if (!canMergeScan(saved)) return this
        val addresses = if (keepsSavedRoutes(saved)) saved else this
        return addresses.copy(irohId = irohId ?: saved.irohId)
    }

    override fun toString() = "HostProfile(redacted)"

    companion object {
        val hex = Regex("[0-9a-fA-F]{64}")
        private val fingerprint = Regex("SHA256:[A-Za-z0-9+/]{43}")
        fun validName(name: String) = name.isNotBlank() && name.none { it.isISOControl() }
        fun validHost(host: String) = host.length in 1..255 && host.all { it.code in 33..126 }
    }
}

internal fun List<HostProfile>.replacing(saved: HostProfile?, profile: HostProfile): List<HostProfile> {
    if (saved == null) return this + profile
    return mapNotNull {
        when {
            it === saved -> profile
            profile.altHost != null && profile.sameEndpoint(it) && it.sshHostKey == saved.sshHostKey -> null
            else -> it
        }
    }
}

internal class HostProfiles(directory: File) {
    private val file = directory.toPath().resolve("hosts.enc")
    private val temporary = file.resolveSibling("hosts.tmp")

    private fun store() = KeyStore.getInstance("AndroidKeyStore").apply { load(null) }

    private fun key(create: Boolean): SecretKey {
        val existing = store().getKey(ALIAS, null)
        if (existing != null) return existing as SecretKey
        check(create)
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

    fun load(): List<HostProfile> {
        val bytes = try {
            Files.readAllBytes(file)
        } catch (_: NoSuchFileException) {
            return emptyList()
        }
        return decrypt(bytes, key(create = false))
    }

    fun save(previous: List<HostProfile>, profiles: List<HostProfile>) {
        // A second activity may have changed the stored pins since this screen opened.
        check(load() == previous)
        val bytes = encrypt(profiles, key(create = previous.isEmpty()))
        Files.write(temporary, bytes)
        Files.move(temporary, file, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING)
    }

    fun reset() {
        store().deleteEntry(ALIAS)
        Files.deleteIfExists(temporary)
        Files.deleteIfExists(file)
    }

    companion object {
        private const val ALIAS = "n2t.hosts"
        private const val IV_BYTES = 12

        fun encrypt(profiles: List<HostProfile>, key: SecretKey): ByteArray {
            val rows = JSONArray()
            for (p in profiles) {
                rows.put(JSONObject().put("name", p.name).put("host", p.host).put("port", p.port)
                    .put("pin", p.pin).put("psk", p.psk)
                    .put("sshUser", p.sshUser).put("sshHostKey", p.sshHostKey).put("altHost", p.altHost)
                    .put("irohId", p.irohId))
            }
            val json = JSONObject().put("version", 1).put("hosts", rows)
            val cipher = Cipher.getInstance("AES/GCM/NoPadding")
            cipher.init(Cipher.ENCRYPT_MODE, key)
            val iv = cipher.iv
            check(iv.size == IV_BYTES)
            return iv + cipher.doFinal(json.toString().toByteArray())
        }

        fun decrypt(bytes: ByteArray, key: SecretKey): List<HostProfile> {
            require(bytes.size >= IV_BYTES + 16)
            val cipher = Cipher.getInstance("AES/GCM/NoPadding")
            cipher.init(Cipher.DECRYPT_MODE, key, GCMParameterSpec(128, bytes, 0, IV_BYTES))
            val json = JSONObject(cipher.doFinal(bytes, IV_BYTES, bytes.size - IV_BYTES).decodeToString())
            require(json.get("version") == 1)
            val rows = json.getJSONArray("hosts")
            return List(rows.length()) { i ->
                val row = rows.getJSONObject(i)
                HostProfile(row.get("name") as String, row.get("host") as String,
                    row.get("port") as Int, row.get("pin") as String, row.get("psk") as String,
                    row.opt("sshUser") as String?, row.opt("sshHostKey") as String?, row.opt("altHost") as String?,
                    row.opt("irohId") as String?)
            }
        }
    }
}
