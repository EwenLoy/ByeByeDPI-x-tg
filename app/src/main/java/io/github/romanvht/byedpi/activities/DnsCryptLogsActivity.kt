package io.github.romanvht.byedpi.activities

import android.content.Intent
import android.os.Bundle
import android.util.Log
import android.widget.Button
import android.widget.TextView
import android.widget.Toast
import androidx.core.content.FileProvider
import io.github.romanvht.byedpi.R
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/**
 * Экран логов DNSCrypt-резолвера.
 * Источник — файл cache/logs/dnscrypt-native.log, который пишет нативный
 * DNS pump (тег DnsPump) при включённом журнале. Обновление — раз в 700 мс.
 */
class DnsCryptLogsActivity : BaseActivity() {

    private lateinit var logsTextView: TextView
    private var cachedFileLength = -1L
    private var cachedFileText = ""

    companion object {
        /** Больше в TextView не показываем: файл отдаём целиком только при «Поделиться». */
        private const val MAX_DISPLAY_LINES = 400

        /**
         * Текст в EXTRA_TEXT ограничиваем: большие строки не проходят через
         * Binder и «Поделиться» падает молча. Полный лог всё равно уходит файлом.
         */
        private const val MAX_INLINE_CHARS = 80_000
    }

    private fun logFile(): File = File(cacheDir, "logs/dnscrypt-native.log")

    /**
     * «Поделиться»: пишем лог в файл и отдаём его через FileProvider.
     * Файл не режется лимитом Binder, а после запуска выбора показываем,
     * куда легли логи — раньше кнопка «молчала».
     */
    private fun shareLogs() {
        try {
            val text = shareText()
            val dir = File(cacheDir, "logs").apply { mkdirs() }
            val stamp = SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(Date())
            val file = File(dir, "bbd_dnscrypt_$stamp.log")
            file.writeText(text)

            val uri = FileProvider.getUriForFile(this, "$packageName.fileprovider", file)
            val send = Intent(Intent.ACTION_SEND).apply {
                type = "text/plain"
                putExtra(Intent.EXTRA_SUBJECT, getString(R.string.dns_crypt_logs_title))
                putExtra(Intent.EXTRA_STREAM, uri)
                // Запасной вариант для клиентов, которые игнорируют вложение
                putExtra(Intent.EXTRA_TEXT, text.take(MAX_INLINE_CHARS))
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
            }
            startActivity(Intent.createChooser(send, getString(R.string.tg_ws_logs_share)))
            Toast.makeText(
                this,
                getString(R.string.dns_crypt_logs_shared, file.absolutePath),
                Toast.LENGTH_LONG
            ).show()
        } catch (e: Exception) {
            Log.e("DnsCryptLogs", "share failed", e)
            Toast.makeText(this, R.string.dns_crypt_logs_share_failed, Toast.LENGTH_LONG).show()
        }
    }

    private val updateRunnable = object : Runnable {
        override fun run() {
            renderLogs()
            logsTextView.postDelayed(this, 700)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_tg_ws_logs)

        logsTextView = findViewById(R.id.logsTextView)

        findViewById<Button>(R.id.btnClearLogs).setOnClickListener {
            logFile().writeText("")
            cachedFileLength = -1L
            cachedFileText = ""
            renderLogs()
        }

        findViewById<Button>(R.id.btnShareLogs).setOnClickListener {
            shareLogs()
        }

        supportActionBar?.setDisplayHomeAsUpEnabled(true)
    }

    override fun onResume() {
        super.onResume()
        logsTextView.removeCallbacks(updateRunnable)
        logsTextView.post(updateRunnable)
    }

    override fun onPause() {
        super.onPause()
        logsTextView.removeCallbacks(updateRunnable)
    }

    private fun formatLogs(): String {
        val file = logFile()
        val length = file.length()
        if (length <= 0)
            return ""
        // Перечитываем файл только когда он вырос: экран обновляется чаще, чем пишется лог
        if (length != cachedFileLength) {
            cachedFileLength = length
            cachedFileText = file.readText()
        }
        if (cachedFileText.isNotBlank()) {
            val lines = cachedFileText.trimEnd().lines()
            return if (lines.size > MAX_DISPLAY_LINES) {
                lines.takeLast(MAX_DISPLAY_LINES).joinToString("\n")
            } else {
                lines.joinToString("\n")
            }
        }
        return ""
    }

    private fun shareText(): String {
        val text = cachedFileText.ifBlank { runCatching { logFile().readText() }.getOrDefault("") }
        return if (text.isBlank()) getString(R.string.dns_crypt_logs_empty) else text
    }

    private fun renderLogs() {
        val text = formatLogs()
        logsTextView.text = if (text.isBlank()) {
            getString(R.string.dns_crypt_logs_empty)
        } else {
            text
        }
    }
}