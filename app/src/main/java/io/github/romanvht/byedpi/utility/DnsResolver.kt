package io.github.romanvht.byedpi.utility

import android.content.Context
import android.util.Log
import java.io.ByteArrayOutputStream
import java.io.IOException
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import kotlin.random.Random

/**
 * Resolves hostnames via a plain DNS server over UDP, the same way the DNS pump
 * forwards queries to the local DNSCrypt resolver. Mirrors byedpi's resolve():
 * A records only unless IPv6 is enabled (then A and AAAA are queried).
 *
 * Strict by design: any failure (server unreachable, timeout, no records)
 * raises [IOException] instead of silently falling back to the system DNS.
 */
class DnsResolver(
    private val host: String,
    private val port: Int,
    private val ipv6: Boolean,
    private val timeoutMillis: Long,
) {

    fun lookup(hostname: String): List<InetAddress> {
        val types = if (ipv6) listOf(TYPE_A, TYPE_AAAA) else listOf(TYPE_A)
        val addresses = mutableListOf<InetAddress>()
        val errors = mutableListOf<String>()
        for (type in types) {
            try {
                addresses += query(hostname, type)
            } catch (e: IOException) {
                errors += e.message ?: e.javaClass.simpleName
            }
        }
        if (addresses.isEmpty()) {
            throw IOException(
                "DNS resolver $host:$port failed to resolve $hostname (${errors.joinToString("; ")})"
            )
        }
        return addresses
    }

    /**
     * Single A-record query for the liveness probe. Unlike [lookup], a valid response
     * with no matching records is returned as an empty list instead of throwing: an
     * [IOException] here means the resolver did not answer at all (timeout/unreachable)
     * or sent a malformed packet.
     */
    fun queryOnce(hostname: String): List<InetAddress> = query(hostname, TYPE_A)

    @Throws(IOException::class)
    private fun query(hostname: String, type: Int): List<InetAddress> {
        val query = buildQuery(hostname, type)
        val socket = DatagramSocket()
        try {
            socket.soTimeout = timeoutMillis.toInt()
            socket.send(DatagramPacket(query, query.size, InetAddress.getByName(host), port))
            val buffer = ByteArray(1500)
            val packet = DatagramPacket(buffer, buffer.size)
            socket.receive(packet)
            return parseAnswers(packet.data, packet.offset, packet.length, type)
        } finally {
            socket.close()
        }
    }

    private fun buildQuery(hostname: String, type: Int): ByteArray {
        val labels = hostname.split('.').filter { it.isNotEmpty() }
        val out = ByteArrayOutputStream()
        val id = Random.nextInt(0x10000)
        out.write(id shr 8)
        out.write(id and 0xFF)
        out.write(0x01) // flags: recursion desired
        out.write(0x00)
        out.write(0x00); out.write(0x01) // QDCOUNT
        out.write(0x00); out.write(0x00) // ANCOUNT
        out.write(0x00); out.write(0x00) // NSCOUNT
        out.write(0x00); out.write(0x00) // ARCOUNT
        for (label in labels) {
            out.write(label.length)
            out.write(label.toByteArray(Charsets.US_ASCII))
        }
        out.write(0x00)
        out.write(type shr 8)
        out.write(type and 0xFF)
        out.write(0x00); out.write(0x01) // QCLASS: IN
        return out.toByteArray()
    }

    private fun parseAnswers(data: ByteArray, offset: Int, length: Int, type: Int): List<InetAddress> {
        if (length < 12) throw IOException("Invalid DNS response")
        if (data[offset + 2].toInt() and 0x02 != 0) throw IOException("DNS response truncated")
        val questionCount = readU16(data, offset + 4)
        val answerCount = readU16(data, offset + 6)
        var pos = offset + 12
        repeat(questionCount) {
            pos = skipName(data, pos)
            pos += 4 // QTYPE + QCLASS
        }
        val addresses = mutableListOf<InetAddress>()
        repeat(answerCount) {
            pos = skipName(data, pos)
            val recordType = readU16(data, pos)
            pos += 2
            pos += 6 // CLASS + TTL
            val rdLength = readU16(data, pos)
            pos += 2
            if (recordType == type && pos + rdLength <= offset + length) {
                val rData = data.copyOfRange(pos, pos + rdLength)
                when {
                    type == TYPE_A && rdLength == 4 -> addresses += InetAddress.getByAddress(rData)
                    type == TYPE_AAAA && rdLength == 16 -> addresses += InetAddress.getByAddress(rData)
                }
            }
            pos += rdLength
        }
        return addresses
    }

    private fun skipName(data: ByteArray, start: Int): Int {
        var pos = start
        while (pos < data.size) {
            val len = data[pos].toInt() and 0xFF
            when {
                len == 0 -> return pos + 1
                len and 0xC0 == 0xC0 -> return pos + 2 // compression pointer
                else -> pos += 1 + len
            }
        }
        throw IOException("Invalid DNS name")
    }

    private fun readU16(data: ByteArray, pos: Int): Int =
        ((data[pos].toInt() and 0xFF) shl 8) or (data[pos + 1].toInt() and 0xFF)

    private companion object {
        const val TYPE_A = 1
        const val TYPE_AAAA = 28
    }
}

/**
 * Liveness probe for the DNSCrypt resolver: a few A queries for a neutral domain.
 * The resolver counts as alive if it answers at least once (even with no records for the
 * probe domain) — upstream rotation can make a single domain flaky without the resolver
 * being dead. Only a resolver that never answers is reported dead. Meaningless (always
 * true) when DNSCrypt is disabled. Blocking: call from a background dispatcher.
 */
fun isDnsCryptResolverAlive(context: Context): Boolean {
    val prefs = context.getPreferences()
    if (!prefs.getBoolean("dns_crypt_enabled", false)) return true
    val address = prefs.getStringNotNull("dns_crypt_address", "127.0.0.1")
    if (address.isBlank()) return true
    val port = prefs.getIntStringNotNull("dns_crypt_port", 5354)
    val resolver = DnsResolver(
        address, port, ipv6 = false, timeoutMillis = RESOLVER_PROBE_TIMEOUT_MILLIS
    )
    // Резолвер может капризничать при ротации апстримов: считаем его живым, если ответил
    // хотя бы раз (даже без записей для пробного домена). Мёртвым — только если все
    // попытки остались без ответа.
    repeat(RESOLVER_PROBE_ATTEMPTS) { attempt ->
        try {
            val addresses = resolver.queryOnce(RESOLVER_PROBE_HOST)
            val ips = if (addresses.isEmpty()) "" else " -> ${addresses.joinToString { it.hostAddress }}"
            Log.i(TAG, "Probe OK (attempt ${attempt + 1}/$RESOLVER_PROBE_ATTEMPTS): $address:$port responded, records=${addresses.size}$ips")
            return true
        } catch (e: IOException) {
            Log.w(TAG, "Probe attempt ${attempt + 1}/$RESOLVER_PROBE_ATTEMPTS failed: $address:$port host=${RESOLVER_PROBE_HOST}: ${e.message}")
        }
    }
    Log.w(TAG, "Probe FAILED: $address:$port no response after $RESOLVER_PROBE_ATTEMPTS attempts")
    return false
}

private const val TAG = "DnsResolver"
private const val RESOLVER_PROBE_HOST = "cloudflare.com"
private const val RESOLVER_PROBE_TIMEOUT_MILLIS = 2000L
private const val RESOLVER_PROBE_ATTEMPTS = 3
