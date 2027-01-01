package org.n2t.android

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Test
import java.security.GeneralSecurityException
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey

class HostProfilesTest {
    private fun newKey(): SecretKey = KeyGenerator.getInstance("AES").apply { init(256) }.generateKey()
    private val key = newKey()
    private val profile = HostProfile("Desk \"工作\"", "desk.local", 7420, "a1".repeat(32), "B2".repeat(32))
    private val ssh = HostProfile("Desk SSH", "desk.local", 22, "", "", "alice", "SHA256:" + "A".repeat(43))

    @Test fun previousTcpAndSshJsonStillLoad() {
        val json = """{"version":1,"hosts":[{"name":"Desk","host":"desk.local","port":7420,
            "pin":"${profile.pin}","psk":"${profile.psk}"},
            {"name":"Desk SSH","host":"desk.local","port":22,"pin":"","psk":"",
            "sshUser":"alice","sshHostKey":"${ssh.sshHostKey}"}]}"""
        val cipher = Cipher.getInstance("AES/GCM/NoPadding")
        cipher.init(Cipher.ENCRYPT_MODE, key)
        val bytes = cipher.iv + cipher.doFinal(json.toByteArray())
        assertEquals(listOf(profile.copy(name = "Desk"), ssh), HostProfiles.decrypt(bytes, key))
    }

    @Test fun replacementMatchesAddressTransportAndSshAccount() {
        assertTrue(profile.sameEndpoint(profile.copy(name = "New", host = "DESK.local", pin = profile.psk)))
        assertFalse(profile.sameEndpoint(profile.copy(port = 22)))
        assertFalse(profile.copy(host = "fe80::1%eth0").sameEndpoint(profile.copy(host = "fe80::1%ETH0")))
        assertFalse(profile.sameEndpoint(ssh.copy(port = profile.port)))
        assertFalse(ssh.sameEndpoint(ssh.copy(sshUser = "bob")))
        assertTrue(ssh.sameEndpoint(ssh.copy(sshHostKey = "SHA256:" + "B".repeat(43))))
    }

    @Test fun overlappingSshProfilesMergeOnlyForTheSamePortAccountAndSavedPin() {
        val tail = ssh.copy(name = "Tail", host = "TAIL.example")
        val dual = ssh.copy(altHost = "tail.example")
        val otherUser = tail.copy(sshUser = "bob")
        val otherPort = tail.copy(port = 2222)
        assertTrue(dual.sameEndpoint(tail))
        assertTrue(tail.sameEndpoint(dual))
        assertTrue(dual.sameEndpoint(dual.copy(host = "new")))
        assertTrue(tail.keepsSavedRoutes(dual))
        assertTrue(ssh.keepsSavedRoutes(dual))
        assertFalse(dual.copy(altHost = "new").keepsSavedRoutes(dual))
        assertFalse(dual.sameEndpoint(otherUser))
        assertFalse(dual.sameEndpoint(otherPort))
        val profiles = listOf(tail, otherUser, ssh, otherPort)
        assertEquals(listOf(otherUser, dual, otherPort), profiles.replacing(ssh, dual))
        assertEquals(listOf(ssh), listOf(dual).replacing(dual, ssh))
        val conflict = tail.copy(sshHostKey = "SHA256:" + "B".repeat(43))
        assertFalse(conflict.keepsSavedRoutes(dual))
        assertEquals(listOf(dual, conflict), listOf(ssh, conflict).replacing(ssh, dual))
    }

    @Test fun scansMergeP2pAndTcpRoutesIndependentlyOnlyWithMatchingIdentity() {
        val saved = ssh.copy(altHost = "tail", irohId = "y".repeat(52))
        val updated = saved.copy(irohId = "b".repeat(51) + "o")
        assertEquals(saved, ssh.mergeScan(saved))
        assertEquals(saved, ssh.copy(host = "tail").mergeScan(saved))
        assertEquals(saved.copy(altHost = "new"), ssh.copy(altHost = "new").mergeScan(saved))
        assertEquals(updated, updated.copy(altHost = null).mergeScan(saved))
        assertEquals(saved, saved.copy(altHost = null).mergeScan(saved.copy(irohId = null)))
        val moved = saved.copy(host = "new", altHost = null)
        assertTrue(moved.sameEndpoint(saved))
        assertEquals(moved, moved.mergeScan(saved))
        for (other in listOf(ssh.copy(sshUser = "bob"), ssh.copy(port = 2222), ssh.copy(host = "elsewhere"),
                ssh.copy(sshHostKey = "SHA256:" + "B".repeat(43)))) {
            assertEquals(other, other.mergeScan(saved))
        }
        assertEquals(listOf(ssh), listOf(saved).replacing(saved, ssh))
    }

    @Test fun p2pReviewAndTrustDescribeTheVerifiedRouteWithoutExposingIds() {
        val saved = ssh.copy(irohId = "y".repeat(52))
        val changed = ssh.copy(irohId = "b".repeat(51) + "o")
        val newKey = ssh.copy(sshHostKey = "SHA256:" + "B".repeat(43))
        assertEquals("Not configured", ssh.p2pStatus(null, fromScan = true))
        assertEquals(if (BuildConfig.IROH_ENABLED) "Available" else "Unavailable on this device",
            saved.p2pStatus(null, fromScan = true))
        assertEquals("Available", saved.p2pStatus(null, fromScan = true, available = true))
        assertEquals("Available · matches saved route", saved.p2pStatus(saved, fromScan = true, available = true))
        assertEquals("Unavailable on this device · replaces saved route",
            changed.p2pStatus(saved, fromScan = true, available = false))
        assertEquals("Available · keeping saved route", ssh.p2pStatus(saved, fromScan = true, available = true))
        assertEquals("Saved route will be removed", newKey.p2pStatus(saved, fromScan = true, available = true))
        assertEquals("Saved route will be removed", ssh.p2pStatus(saved, fromScan = false, available = true))

        val scan = changed.copy(altHost = "tail")
        val secondary = saved.copy(host = "tail")
        val route = scan.savedP2pRoute(listOf(ssh, saved.copy(sshUser = "bob"), secondary))
        assertEquals(secondary, route)
        val trust = scan.addresses(route, fromScan = true)
        assertTrue(trust.contains("Host · desk.local\nAlternate host · tail\nPort · 22\nP2P · "))
        assertTrue(trust.contains("replaces saved route"))
        assertFalse(trust.contains(requireNotNull(saved.irohId)))
        assertFalse(trust.contains(requireNotNull(changed.irohId)))
        assertFalse(profile.addresses().contains("P2P"))
    }

    @Test fun encryptedJsonRoundTrip() {
        val id = "b".repeat(51) + "o"
        val profiles = listOf(profile, ssh.copy(altHost = "100.64.1.2", irohId = id),
            profile.copy(name = "Laptop", host = "::1", port = 65535))
        val bytes = HostProfiles.encrypt(profiles, key)
        assertEquals(profiles, HostProfiles.decrypt(bytes, key))
        assertEquals(emptyList<HostProfile>(), HostProfiles.decrypt(HostProfiles.encrypt(emptyList(), key), key))
        assertFalse(bytes.contentEquals(HostProfiles.encrypt(profiles, key)))
        assertFalse(bytes.decodeToString().contains(id))
        assertFalse(profiles[1].toString().contains(id))
        for (value in listOf(profile.name, profile.host, profile.pin, profile.psk)) {
            assertFalse(bytes.decodeToString().contains(value))
            assertFalse(profile.toString().contains(value))
        }
    }

    @Test fun unreadableStorageFailsClosed() {
        val bytes = HostProfiles.encrypt(listOf(profile), key)
        assertThrows(GeneralSecurityException::class.java) { HostProfiles.decrypt(bytes, newKey()) }
        assertThrows(IllegalArgumentException::class.java) { HostProfiles.decrypt(ByteArray(0), key) }
        for (i in listOf(0, bytes.size / 2, bytes.lastIndex)) {
            val modified = bytes.clone()
            modified[i] = (modified[i].toInt() xor 1).toByte()
            assertThrows(GeneralSecurityException::class.java) { HostProfiles.decrypt(modified, key) }
        }
    }

    @Test fun invalidSettingsAreRejected() {
        assertThrows(IllegalArgumentException::class.java) { profile.copy(name = " ") }
        assertThrows(IllegalArgumentException::class.java) { profile.copy(host = "desk\u0000") }
        assertThrows(IllegalArgumentException::class.java) { profile.copy(port = 65536) }
        assertThrows(IllegalArgumentException::class.java) { profile.copy(pin = "0") }
        assertThrows(IllegalArgumentException::class.java) { profile.copy(psk = "z".repeat(64)) }
        assertThrows(IllegalArgumentException::class.java) { profile.copy(sshHostKey = ssh.sshHostKey) }
        assertThrows(IllegalArgumentException::class.java) { ssh.copy(sshHostKey = null) }
        assertThrows(IllegalArgumentException::class.java) { ssh.copy(sshUser = "-bad") }
        assertThrows(IllegalArgumentException::class.java) { ssh.copy(sshHostKey = "unknown") }
        assertThrows(IllegalArgumentException::class.java) { ssh.copy(psk = profile.psk) }
        assertThrows(IllegalArgumentException::class.java) { profile.copy(altHost = "other") }
        assertThrows(IllegalArgumentException::class.java) { ssh.copy(altHost = "DESK.local") }
        assertThrows(IllegalArgumentException::class.java) { ssh.copy(altHost = "bad/host") }
        assertThrows(IllegalArgumentException::class.java) { profile.copy(irohId = "y".repeat(52)) }
        assertThrows(IllegalArgumentException::class.java) { ssh.copy(irohId = "b".repeat(52)) }
    }
}
