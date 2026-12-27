/* VERSION RULE: Bump the app version by +1 (e.g. 4.0.1 -> 4.0.2 across app-version.json, ui.js, index.html, sw.js, build.gradle.kts) on EVERY edit, even a single line or word change. */
package com.roomlogger.app

import android.content.res.AssetManager
import java.io.BufferedReader
import java.io.File
import java.io.InputStreamReader
import java.io.OutputStream
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.ServerSocket
import java.net.Socket
import java.net.URLDecoder
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Lightweight local HTTP server serving OTA-updated web files (filesDir/ota_web/)
 * with automatic fallback to bundled assets/www/ over http://127.0.0.1:48321.
 *
 * Uses SO_REUSEADDR + retry binding so the port stays constant across rapid app
 * restarts, preserving WebView localStorage origin stability.
 */
class LocalAssetServer(
    private val assets: AssetManager,
    private val otaDir: File? = null,
    preferredPort: Int = 48321
) {
    private val running = AtomicBoolean(false)
    private val executor = Executors.newCachedThreadPool()
    private var serverSocket: ServerSocket? = null

    val port: Int
        get() = serverSocket?.localPort ?: 0

    init {
        val loopback = InetAddress.getByName("127.0.0.1")
        var bound: ServerSocket? = null
        for (attempt in 0 until 6) {
            try {
                val ss = ServerSocket()
                ss.reuseAddress = true
                ss.bind(InetSocketAddress(loopback, preferredPort), 32)
                bound = ss
                break
            } catch (_: Exception) {
                try {
                    Thread.sleep(40L)
                } catch (_: InterruptedException) {
                    break
                }
            }
        }
        serverSocket = bound ?: ServerSocket().apply {
            reuseAddress = true
            bind(InetSocketAddress(loopback, 0), 32)
        }
    }

    fun start() {
        if (!running.compareAndSet(false, true)) return
        executor.execute {
            val ss = serverSocket ?: return@execute
            while (running.get() && !ss.isClosed) {
                try {
                    val client = ss.accept()
                    executor.execute { handleClient(client) }
                } catch (_: Exception) {
                    if (!running.get()) break
                }
            }
        }
    }

    fun stop() {
        running.set(false)
        try {
            serverSocket?.close()
        } catch (_: Exception) {
        }
        executor.shutdownNow()
    }

    private fun readOtaBytes(cleanRel: String): ByteArray? {
        val dir = otaDir ?: return null
        if (!dir.isDirectory) return null
        return try {
            val baseCanonical = dir.canonicalPath
            val target = File(dir, cleanRel)
            val targetCanonical = target.canonicalPath
            if (!targetCanonical.startsWith(baseCanonical + File.separator)) return null
            if (target.isFile && target.canRead() && target.length() > 0L) {
                target.readBytes()
            } else {
                null
            }
        } catch (_: Exception) {
            null
        }
    }

    private fun handleClient(socket: Socket) {
        socket.use { s ->
            s.soTimeout = 10_000
            val reader = BufferedReader(InputStreamReader(s.getInputStream()))
            val requestLine = reader.readLine() ?: return
            // Drain headers
            while (true) {
                val line = reader.readLine() ?: break
                if (line.isEmpty()) break
            }

            val parts = requestLine.split(" ")
            val rawTarget = if (parts.size >= 2) parts[1] else "/"
            val pathOnly = rawTarget.substringBefore("?").substringBefore("#")
            val decoded = try {
                URLDecoder.decode(pathOnly, "UTF-8")
            } catch (_: Exception) {
                pathOnly
            }

            val cleanRel = decoded.trimStart('/').ifEmpty { "index.html" }
            if (cleanRel.contains("..") || cleanRel.contains("\\")) {
                writeStatus(s.getOutputStream(), "403 Forbidden", "Forbidden")
                return
            }

            // Prefer OTA-updated web file from internal storage, fallback to bundled APK asset
            val bytes = readOtaBytes(cleanRel) ?: try {
                assets.open("www/$cleanRel").use { it.readBytes() }
            } catch (_: Exception) {
                null
            }

            if (bytes == null) {
                writeStatus(s.getOutputStream(), "404 Not Found", "Not Found: $cleanRel")
                return
            }

            val mime = guessMime(cleanRel)
            val out = s.getOutputStream()
            val header = buildString {
                append("HTTP/1.1 200 OK\r\n")
                append("Content-Type: ").append(mime).append("\r\n")
                append("Content-Length: ").append(bytes.size).append("\r\n")
                append("Access-Control-Allow-Origin: *\r\n")
                append("Cache-Control: no-cache, no-store, must-revalidate\r\n")
                append("Connection: close\r\n\r\n")
            }
            out.write(header.toByteArray(Charsets.UTF_8))
            out.write(bytes)
            out.flush()
        }
    }

    private fun writeStatus(out: OutputStream, status: String, body: String) {
        val data = body.toByteArray(Charsets.UTF_8)
        val header = "HTTP/1.1 $status\r\nContent-Type: text/plain\r\nContent-Length: ${data.size}\r\nConnection: close\r\n\r\n"
        out.write(header.toByteArray(Charsets.UTF_8))
        out.write(data)
        out.flush()
    }

    private fun guessMime(path: String): String {
        val ext = path.substringAfterLast('.', "").lowercase()
        return when (ext) {
            "html", "htm" -> "text/html; charset=utf-8"
            "js", "mjs" -> "application/javascript; charset=utf-8"
            "css" -> "text/css; charset=utf-8"
            "json" -> "application/json; charset=utf-8"
            "webmanifest" -> "application/manifest+json; charset=utf-8"
            "png" -> "image/png"
            "jpg", "jpeg" -> "image/jpeg"
            "webp" -> "image/webp"
            "svg" -> "image/svg+xml"
            "ico" -> "image/x-icon"
            "txt", "md" -> "text/plain; charset=utf-8"
            else -> "application/octet-stream"
        }
    }
}
