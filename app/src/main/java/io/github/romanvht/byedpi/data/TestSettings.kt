package io.github.romanvht.byedpi.data

data class TestSettings(
    val sites: List<String>,
    val commands: List<String>,
    val host: String,
    val port: Int,
    val delaySec: Int,
    val requestsCount: Int,
    val requestTimeout: Long,
    val requestLimit: Int,
    val dnsCryptAddress: String? = null,
    val dnsCryptPort: Int = 5354,
    val ipv6: Boolean = false,
    val dnsIp: String? = null,
)
