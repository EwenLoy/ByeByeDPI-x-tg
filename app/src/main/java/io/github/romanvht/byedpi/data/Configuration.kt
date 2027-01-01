package io.github.romanvht.byedpi.data

data class Configuration(
    val args: List<String>,
    val host: String,
    val port: Int,
    val dns: String = "",
    val ipv6: Boolean = false,
    val appListType: String = "disable",
    val apps: List<String> = emptyList(),
    val dnsCryptEnabled: Boolean = false,
    val dnsCryptAddress: String = "127.0.0.1",
    val dnsCryptPort: Int = 5354,
    val dnsCryptLogging: Boolean = false,
)
