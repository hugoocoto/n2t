package org.n2t.android

import java.net.URLDecoder

// IPv6 zone names can be case-sensitive.
internal fun sameHost(a: String, b: String) = a.equals(b, ignoreCase = '%' !in a)

internal sealed interface PairUri {
    data class Tcp(val host: String, val port: Int, val pin: String, val psk: String) : PairUri {
        override fun toString() = "Tcp(redacted)"
    }

    data class Enrollment(val port: Int, val token: String) {
        init {
            require(port in 1..65535 && hex.matches(token))
        }

        override fun toString() = "Enrollment(redacted)"
    }

    data class Ssh(val host: String, val port: Int, val user: String, val hostKey: String,
                   val enrollment: Enrollment? = null, val altHost: String? = null,
                   val irohId: String? = null) : PairUri {
        override fun toString() = "Ssh(redacted)"
    }

    companion object {
        private const val PREFIX = "n2t://pair?"
        private val encoded = Regex("(?:[A-Za-z0-9._~-]|%[0-9A-Fa-f]{2})++")
        private val hex = Regex("[0-9a-fA-F]{64}")
        private val fingerprint = Regex("SHA256:[A-Za-z0-9+/]{43}")
        // The last z-base-32 digit carries one bit and four zero padding bits.
        val irohId = Regex("[ybndrfg8ejkmcpqxot1uwisza345h769]{51}[yo]")
        private val label = Regex("(?!-)[A-Za-z0-9_-]{1,63}(?<!-)")
        private val dottedQuad = Regex("[0-9]+(?:\\.[0-9]+){3}")
        private val hextet = Regex("[0-9A-Fa-f]{1,4}")
        private val zone = Regex("[A-Za-z0-9_.-]+")

        fun parse(input: String): PairUri {
            require(input.length <= 2048 && input.startsWith(PREFIX))
            val fields = input.substring(PREFIX.length).split('&', limit = 11)
            require(fields.size in 6..10)
            val params = fields.associate {
                val separator = it.indexOf('=')
                require(separator > 0)
                decode(it.substring(0, separator)) to decode(it.substring(separator + 1))
            }
            require(params.size == fields.size)
            fun field(name: String) = requireNotNull(params[name])
            fun port(name: String): Int {
                val value = field(name)
                require(value.length in 1..5 && value.all { it in '0'..'9' })
                return value.toInt().also { require(it in 1..65535) }
            }

            val host = field("host")
            require(validHost(host))
            val number = port("port")
            return when (params["transport"]) {
                "tcp" -> {
                    require(field("v") == "1" && params.size == 6)
                    val pin = field("pin")
                    val psk = field("psk")
                    require(hex.matches(pin) && hex.matches(psk))
                    Tcp(host, number, pin, psk)
                }
                "ssh" -> {
                    val version = field("v")
                    require(version == "1" || version == "2" || version == "3")
                    val iroh = params["iroh"]
                    require((iroh != null) == (version == "3"))
                    if (iroh != null) require(irohId.matches(iroh))
                    val alt = params["alt"]
                    if (alt != null) require(version != "1" && validAlternate(host, alt))
                    val user = field("user")
                    val hostKey = field("hostkey")
                    require(user.length <= 255 && !user.startsWith('-') && fingerprint.matches(hostKey))
                    val base = 6 + listOfNotNull(alt, iroh).size
                    require(params.size == base || params.size == base + 2)
                    val enrollment = if (params.size == base) null
                        else Enrollment(port("enroll_port"), field("enroll_token"))
                    Ssh(host, number, user, hostKey, enrollment, alt, iroh)
                }
                else -> throw IllegalArgumentException("Invalid pairing transport")
            }
        }

        private fun decode(value: String): String {
            require(encoded.matches(value))
            // Every field is printable ASCII, so UTF-8 replacement characters are invalid too.
            val decoded = URLDecoder.decode(value, "UTF-8")
            require(decoded.all { it in '!'..'~' })
            return decoded
        }

        fun validAlternate(host: String, alt: String) = validHost(alt) && !sameHost(host, alt)

        private fun validHost(host: String): Boolean {
            if (host.length > 255) return false
            if (':' !in host) {
                if (dottedQuad.matches(host)) return validOctets(host)
                return host.removeSuffix(".").split('.').all { label.matches(it) }
            }

            if ('%' in host && !zone.matches(host.substringAfter('%'))) return false
            val address = host.substringBefore('%')
            val halves = address.split("::")
            if (halves.size > 2) return false
            val groups = halves.filter { it.isNotEmpty() }.flatMap { it.split(':') }
            val tail = address.substringAfterLast(':')
            val hasIpv4 = dottedQuad.matches(tail)
            if (hasIpv4 && !validOctets(tail)) return false
            val hexGroups = if (hasIpv4) groups.dropLast(1) else groups
            if (!hexGroups.all { hextet.matches(it) }) return false
            val size = hexGroups.size + if (hasIpv4) 2 else 0
            return if (halves.size == 2) size < 8 else size == 8
        }

        private fun validOctets(address: String) = address.split('.').all {
            it.length <= 3 && (it.length == 1 || it.first() != '0') && it.toInt() <= 255
        }
    }
}
