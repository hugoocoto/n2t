package org.n2t.android

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertThrows
import org.junit.Test

class PairUriTest {
    private val pin = "A1".repeat(32)
    private val psk = "b2".repeat(32)
    private val tcp = "n2t://pair?v=1&transport=tcp&host=desk.local&port=7420&pin=$pin&psk=$psk"
    private val digest = "a".repeat(41)
    private val token = "bC09".repeat(16)
    private val ssh = "n2t://pair?v=1&transport=ssh&host=fe80%3A%3A1%25eth0&port=22" +
        "&user=dev%2Bops%40lab%26%3D%23%252B&hostkey=SHA256%3A$digest%2B%2F"

    private fun reject(input: String) {
        val error = assertThrows(IllegalArgumentException::class.java) { PairUri.parse(input) }
        assertNull(error.cause)
        for (secret in listOf("n2t://", pin, psk, digest, token, "dev")) {
            assertFalse(error.toString().contains(secret))
        }
    }

    @Test fun tcpRoundTripKeepsCaseAndRedactsCredentials() {
        val pair = PairUri.parse(tcp)
        assertEquals(PairUri.Tcp("desk.local", 7420, pin, psk), pair)
        assertFalse(pair.toString().contains(pin))
        assertFalse(pair.toString().contains(psk))
    }

    @Test fun sshDecodesEscapesOnceAfterSplittingFields() {
        assertEquals(PairUri.Ssh("fe80::1%eth0", 22, "dev+ops@lab&=#%2B", "SHA256:$digest+/"),
            PairUri.parse(ssh))
    }

    @Test fun enrollmentIsOptionalAndRedacted() {
        val original = PairUri.parse(ssh) as PairUri.Ssh
        assertNull(original.enrollment)
        for (port in listOf(1, 65535)) {
            val pair = PairUri.parse("$ssh&enroll_token=$token&enroll_port=$port")
            val enrollment = PairUri.Enrollment(port, token)
            assertEquals(original.copy(enrollment = enrollment), pair)
            assertFalse(pair.toString().contains(token))
            assertFalse(enrollment.toString().contains(token))
        }
    }

    @Test fun versionTwoSshAcceptsOptionalAlternateWithOrWithoutEnrollment() {
        val v2 = ssh.replace("v=1", "v=2")
        for (fields in listOf("", "&enroll_port=1234&enroll_token=$token")) {
            val original = PairUri.parse(ssh + fields) as PairUri.Ssh
            assertEquals(original, PairUri.parse(v2 + fields))
            val pair = PairUri.parse("$v2&alt=fd00%3A%3A1$fields")
            assertEquals(original.copy(altHost = "fd00::1"), pair)
            assertFalse(pair.toString().contains("fd00"))
            reject("$ssh&alt=desk$fields")
            reject("$v2&alt=desk&%61lt=other$fields")
            reject("$v2&alt=desk&extra=1$fields")
        }
        for (alt in listOf("", "fe80%3A%3A1%25eth0", "999.1.1.1", "a..b", "bad%2Fhost")) {
            reject("$v2&alt=$alt")
        }
        reject(v2.replace("fe80%3A%3A1%25eth0", "desk") + "&alt=DESK")
        reject("$v2&alt=desk&enroll_port=22")
        reject("$v2&alt=desk&enroll_token=$token")
        reject(tcp.replace("v=1", "v=2") + "&alt=other")
    }

    @Test fun versionThreeRequiresCanonicalIrohAndAllowsAlternateAndEnrollmentIndependently() {
        val v3 = ssh.replace("v=1", "v=3")
        val id = "ybndrfg8ejkmcpqxot1uwisza345h769" + "b".repeat(19) + "o"
        for (alt in listOf("", "&alt=desk")) {
            for (fields in listOf("", "&enroll_port=1234&enroll_token=$token")) {
                val base = PairUri.parse(ssh.replace("v=1", "v=2") + alt + fields) as PairUri.Ssh
                val pair = PairUri.parse("$v3&iroh=$id$alt$fields")
                assertEquals(base.copy(irohId = id), pair)
                assertFalse(pair.toString().contains(id))
                reject("$v3$alt$fields")
            }
        }
        assertEquals("y".repeat(52), (PairUri.parse("$v3&iroh=${"y".repeat(52)}") as PairUri.Ssh).irohId)
        for (bad in listOf("", id.drop(1), id + "y", id.uppercase(), id.dropLast(1) + "b",
                "0" + id.drop(1), "l" + id.drop(1), "2" + id.drop(1), "v" + id.drop(1))) {
            reject("$v3&iroh=$bad")
        }
        reject("$ssh&iroh=$id")
        reject(ssh.replace("v=1", "v=2") + "&iroh=$id")
        reject(tcp.replace("v=1", "v=3") + "&iroh=$id")
        reject("$v3&iroh=$id&%69roh=$id")
        reject("$v3&iroh=$id&alt=bad%2Fhost")
        reject("$v3&iroh=$id&enroll_token=$token")
        reject("$v3&iroh=$id&alt=desk&enroll_port=1&enroll_token=$token&unexpected=1")
    }

    @Test fun requiresBothEnrollmentFieldsAndOnlyOnSsh() {
        val fields = "&enroll_port=1234&enroll_token=$token"
        reject(tcp + fields)
        reject(ssh.replace("v=1", "v=3") + fields)
        reject("$ssh&enroll_port=1234")
        reject("$ssh&enroll_token=$token")
        reject("$ssh&enroll_token=$token&other=1234")
        reject("$ssh&enroll_port=1&%65nroll_port=2")
        reject("$ssh$fields&enroll_token=$token")
        for (port in listOf("", "0", "65536", "000001", "-1", "%2B1", "1.0", "22%20")) {
            reject("$ssh&enroll_port=$port&enroll_token=$token")
        }
        for (bad in listOf("", token.dropLast(1), token + "a", "g".repeat(64), token + "%0A")) {
            reject("$ssh&enroll_port=1&enroll_token=$bad")
        }
    }

    @Test fun acceptsHostNamesAndNumericAddresses() {
        for (host in listOf("build_1.lab.", "192.0.2.1", "::", "::1", "2001:db8:0:1:2:3:4:5",
                "::ffff:192.0.2.1", "fe80::a%zone_1.2-3")) {
            val encoded = host.replace("%", "%25").replace(":", "%3A")
            val input = tcp.replace("desk.local", encoded).replace("7420", "65535")
            assertEquals(PairUri.Tcp(host, 65535, pin, psk), PairUri.parse(input))
        }
    }

    @Test fun rejectsInvalidHostsAndPorts() {
        for (host in listOf("", "-bad", "bad-.lan", "a..b", "a".repeat(64), "a.".repeat(128),
                "256.0.0.1", "127.00.0.1", "host%20name", "host%2Fpath", "host%40lan",
                ":", ":::", "1::2::3", "1:2:3:4:5:6:7", "1:2:3:4:5:6:7::8", "12345::",
                "::g", "::ffff:192.0.2.256", "1.2.3.4::", "fe80::1%25", "::1%25bad%2Fzone")) {
            reject(tcp.replace("desk.local", host.replace(":", "%3A")))
        }
        for (port in listOf("", "0", "65536", "000001", "-1", "%2B1", "1.0", "22%20")) {
            reject(tcp.replace("7420", port))
        }
    }

    @Test fun requiresExactEnvelopeAndTransportFields() {
        reject(tcp.replace("n2t://pair?", "n2t://pair/?"))
        reject(tcp.replace("n2t:", "https:"))
        reject("$tcp#fragment")
        reject("$tcp&")
        reject("$tcp&host=other")
        reject("$ssh&psk=$psk")
        reject(tcp.replace("psk=", "%70in="))
        reject(tcp.replace("v=1", "v=2"))
        reject(tcp.replace("v=1&", ""))
        reject(tcp.replace("tcp", "ssh"))
        reject(ssh.replace("ssh", "udp"))
        reject(ssh.replace("hostkey=", "unknown="))
        reject(tcp.replace("host=", "host"))
    }

    @Test fun rejectsInvalidCredentialsAndEncoding() {
        reject(tcp.replace(pin, pin.dropLast(1)))
        reject(tcp.replace(psk, "z".repeat(64)))
        reject(ssh.replace("SHA256", "SHA1"))
        reject(ssh.replace(digest, digest.dropLast(1)))
        reject("$ssh%3D")
        for (user in listOf("", "-option", "x".repeat(256), "a%00", "a%20", "%7F", "%", "%2",
                "%GG", "%C0%AF", "%ED%A0%80", "%E2%82", "%C3%A9", "é", "x".repeat(10000))) {
            reject(ssh.substringBefore("user=") + "user=$user&hostkey=" + ssh.substringAfter("hostkey="))
        }
    }
}
