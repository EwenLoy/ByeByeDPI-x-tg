package io.github.romanvht.byedpi.utility

import android.os.Build
import android.util.Log
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.sync.Semaphore
import kotlinx.coroutines.sync.withPermit
import kotlinx.coroutines.withContext
import java.io.ByteArrayOutputStream
import java.io.IOException
import java.io.InputStream
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.Proxy
import java.net.Socket
import java.net.URI
import java.security.cert.Certificate
import java.security.cert.X509Certificate
import javax.net.ssl.SSLContext
import javax.net.ssl.SSLParameters
import javax.net.ssl.SSLPeerUnverifiedException
import javax.net.ssl.SSLSocket
import kotlin.coroutines.coroutineContext

/**
 * Checks site accessibility through the local byedpi SOCKS proxy.
 *
 * The hostname is resolved by this class itself (via the DNSCrypt resolver or
 * the configured DNS server) and only the resolved IP is sent to the proxy,
 * so the engine never performs its own (possibly blocked) system DNS lookup.
 * TLS keeps SNI and certificate validation bound to the original hostname,
 * mirroring curl --resolve + --proxy socks5 from the GoodCheck script.
 */
class SiteCheckUtils(
    private val proxyIp: String,
    private val proxyPort: Int,
    private val dnsResolverHost: String? = null,
    private val dnsResolverPort: Int = 5354,
    private val ipv6: Boolean = false,
    private val dnsIp: String? = null,
) {

    suspend fun checkSitesAsync(
        sites: List<String>,
        requestsCount: Int,
        requestTimeout: Long,
        concurrentRequests: Int = 20,
        fullLog: Boolean,
        onSiteChecked: (suspend (String, Int, Int) -> Unit)? = null
    ): List<Pair<String, Int>> {
        val semaphore = Semaphore(concurrentRequests)
        return withContext(Dispatchers.IO) {
            sites.map { site ->
                async {
                    semaphore.withPermit {
                        val successCount = checkSiteAccess(site, requestsCount, requestTimeout)
                        coroutineContext.ensureActive()
                        if (fullLog) {
                            onSiteChecked?.invoke(site, successCount, requestsCount)
                        }
                        site to successCount
                    }
                }
            }.awaitAll()
        }
    }

    private suspend fun checkSiteAccess(
        site: String,
        requestsCount: Int,
        requestTimeout: Long,
    ): Int = withContext(Dispatchers.IO) {
        var responseCount = 0

        val formattedUrl = if (site.startsWith("http://") || site.startsWith("https://")) site
        else "https://$site"

        val uri = try {
            URI(formattedUrl)
        } catch (_: Exception) {
            Log.e("SiteChecker", "Invalid URL: $formattedUrl")
            return@withContext 0
        }
        val host = uri.host
        if (host == null) {
            Log.e("SiteChecker", "Invalid URL: $formattedUrl")
            return@withContext 0
        }
        val useTls = formattedUrl.startsWith("https")
        val port = when {
            uri.port != -1 -> uri.port
            useTls -> 443
            else -> 80
        }
        var path = uri.rawPath ?: "/"
        if (uri.rawQuery != null) {
            path += "?" + uri.rawQuery
        }

        repeat(requestsCount) { attempt ->
            coroutineContext.ensureActive()
            Log.i("SiteChecker", "Attempt ${attempt + 1}/$requestsCount for $site")

            try {
                if (checkOnce(host, port, path, useTls, requestTimeout)) {
                    responseCount++
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Log.e("SiteChecker", "Error accessing $site: ${e.message}")
            }
        }

        responseCount
    }

    /**
     * Performs a single GET (following redirects) and applies the truncation
     * check to the final response: success when the body was not cut short.
     */
    private fun checkOnce(
        host: String,
        port: Int,
        path: String,
        useTls: Boolean,
        timeout: Long,
    ): Boolean {
        var currentHost = host
        var currentPort = port
        var currentPath = path
        var currentTls = useTls
        var hop = 0
        while (hop <= MAX_REDIRECTS) {
            val addresses = resolve(currentHost, timeout)
            val socket = connectToProxy(addresses, currentPort, timeout)
            try {
                val sslSocket = if (currentTls) wrapTls(socket, currentHost, currentPort, timeout) else null
                val input = (sslSocket ?: socket).getInputStream()
                val output = (sslSocket ?: socket).getOutputStream()

                val hostHeader = if (currentPort == 443 || currentPort == 80) currentHost
                else "$currentHost:$currentPort"
                val request = "GET $currentPath HTTP/1.1\r\n" +
                        "Host: $hostHeader\r\n" +
                        "Connection: close\r\n\r\n"
                output.write(request.toByteArray(Charsets.ISO_8859_1))
                output.flush()

                val statusLine = readLine(input) ?: throw IOException("Empty response")
                val status = statusLine.substringAfter(' ').substringBefore(' ').toIntOrNull()
                    ?: throw IOException("Bad status line: $statusLine")
                val headers = readHeaders(input)

                if (status in 300..399 && hop < MAX_REDIRECTS) {
                    val target = headers["location"]
                        ?.let { parseRedirect(it, currentHost, currentPort, currentTls) }
                    if (target != null) {
                        currentHost = target.host
                        currentPort = target.port
                        currentPath = target.path
                        currentTls = target.tls
                        hop++
                        continue
                    }
                }

                val declaredLength = headers["content-length"]?.toLongOrNull() ?: -1L
                var actualLength = 0L
                try {
                    val buffer = ByteArray(8192)
                    val limit = if (declaredLength > 0) declaredLength else 1024L * 1024
                    while (actualLength < limit) {
                        val remaining = limit - actualLength
                        val toRead = if (remaining > buffer.size) buffer.size else remaining.toInt()
                        val bytesRead = input.read(buffer, 0, toRead)
                        if (bytesRead == -1) break
                        actualLength += bytesRead
                    }
                } catch (_: IOException) {
                    // Stream reading failed
                }

                return if (declaredLength <= 0L || actualLength >= declaredLength) {
                    Log.i("SiteChecker", "Response for $currentHost: $status, Declared: $declaredLength, Actual: $actualLength")
                    true
                } else {
                    Log.w("SiteChecker", "Block detected for $currentHost, Declared: $declaredLength, Actual: $actualLength")
                    false
                }
            } finally {
                socket.close()
            }
        }
        throw IOException("Too many redirects for $host")
    }

    /**
     * Resolves the hostname with the configured resolver (DNSCrypt or dns_ip),
     * falling back to the system DNS only when none is configured.
     * Strict: resolver failures propagate as IOException, no silent fallback.
     */
    private fun resolve(host: String, timeout: Long): List<InetAddress> {
        if (isIpAddress(host)) {
            return listOf(InetAddress.getByName(host))
        }
        val resolver = when {
            dnsResolverHost != null -> DnsResolver(dnsResolverHost, dnsResolverPort, ipv6, timeout * 1000)
            !dnsIp.isNullOrBlank() -> DnsResolver(dnsIp, 53, ipv6, timeout * 1000)
            else -> null
        }
        return resolver?.lookup(host) ?: InetAddress.getAllByName(host).toList()
    }

    private fun isIpAddress(host: String): Boolean =
        host.matches(Regex("""\d{1,3}(\.\d{1,3}){3}""")) || host.contains(':')

    /**
     * Connects through the SOCKS proxy with a pre-resolved address, so the
     * proxy receives ATYP=IP instead of the hostname (Android's SocksSocketImpl
     * sends IP address types for resolved InetSocketAddresses).
     */
    private fun connectToProxy(addresses: List<InetAddress>, port: Int, timeout: Long): Socket {
        val proxy = Proxy(Proxy.Type.SOCKS, InetSocketAddress(proxyIp, proxyPort))
        val timeoutMillis = (timeout * 1000).toInt()
        var lastError: IOException? = null
        for (address in addresses) {
            val socket = Socket(proxy)
            try {
                socket.connect(InetSocketAddress(address, port), timeoutMillis)
                socket.soTimeout = timeoutMillis
                return socket
            } catch (e: IOException) {
                socket.close()
                lastError = e
            }
        }
        throw lastError ?: IOException("No resolved addresses to connect through the proxy")
    }

    /** Wraps the connected socket into TLS with SNI and certificate checks for [host]. */
    private fun wrapTls(socket: Socket, host: String, port: Int, timeout: Long): SSLSocket {
        val sslSocket = SSLContext.getDefault().socketFactory
            .createSocket(socket, host, port, true) as SSLSocket
        sslSocket.soTimeout = (timeout * 1000).toInt()
        if (Build.VERSION.SDK_INT >= 24) {
            val parameters = sslSocket.sslParameters
            parameters.endpointIdentificationAlgorithm = "HTTPS"
            sslSocket.sslParameters = parameters
        }
        sslSocket.startHandshake()
        if (Build.VERSION.SDK_INT < 24) {
            // Endpoint identification is unavailable before API 24; check the CN manually
            verifyHostname(sslSocket.session.peerCertificates, host)
        }
        return sslSocket
    }

    private fun verifyHostname(certs: Array<out Certificate>, hostname: String) {
        val expected = hostname.lowercase()
        for (cert in certs) {
            if (cert is X509Certificate && matchesCn(cert, expected)) {
                return
            }
        }
        throw SSLPeerUnverifiedException("Certificate does not match $hostname")
    }

    private fun matchesCn(cert: X509Certificate, hostname: String): Boolean {
        val cn = cert.subjectX500Principal.name.split(',')
            .firstOrNull { it.trim().startsWith("CN=") }
            ?.trim()
            ?.removePrefix("CN=")
            ?.trim('"')
        return cn != null && cn.lowercase().trimEnd('.') == hostname
    }

    private fun parseRedirect(
        location: String,
        currentHost: String,
        currentPort: Int,
        currentTls: Boolean,
    ): RedirectTarget? {
        return try {
            val uri = URI(location)
            if (uri.host != null) {
                val port = when {
                    uri.port != -1 -> uri.port
                    uri.scheme == "https" -> 443
                    else -> 80
                }
                RedirectTarget(uri.host, port, redirectPath(uri), port == 443)
            } else if (uri.path != null) {
                RedirectTarget(currentHost, currentPort, redirectPath(uri), currentTls)
            } else {
                null
            }
        } catch (_: Exception) {
            null
        }
    }

    private fun redirectPath(uri: URI): String {
        var path = uri.rawPath ?: "/"
        if (uri.rawQuery != null) {
            path += "?" + uri.rawQuery
        }
        return path
    }

    private fun readLine(input: InputStream): String? {
        val out = ByteArrayOutputStream()
        var b = input.read()
        if (b == -1) {
            return null
        }
        while (b != '\n'.code) {
            if (b != '\r'.code) {
                out.write(b)
            }
            b = input.read()
        }
        return out.toString("ISO-8859-1")
    }

    private fun readHeaders(input: InputStream): Map<String, String> {
        val headers = mutableMapOf<String, String>()
        while (true) {
            val line = readLine(input) ?: break
            if (line.isEmpty()) {
                break
            }
            val index = line.indexOf(':')
            if (index > 0) {
                headers[line.substring(0, index).lowercase()] = line.substring(index + 1).trim()
            }
        }
        return headers
    }

    private data class RedirectTarget(val host: String, val port: Int, val path: String, val tls: Boolean)

    private companion object {
        const val MAX_REDIRECTS = 5
    }
}
