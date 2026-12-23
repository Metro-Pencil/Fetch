package com.roomlogger.app

import android.content.res.AssetManager
import java.io.BufferedReader
import java.io.InputStreamReader
import java.io.OutputStream
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import java.net.URLDecoder
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Lightweight local HTTP server serving bundled assets/www/ over http://127.0.0.1:<port>.
 * Running on plain HTTP loopback eliminates HTTPS Mixed Content and Private Network Access
 * blocks when the dashboard communicates with local LAN ESP32 / ESP32-C3 devices, while
 * keeping localStorage, fetch(), SSE, and Firebase HTTPS requests working normally.
 */
class LocalAssetServer(
    private val assets: AssetManager,
    preferredPort: Int = 48321
) {
    private val running = AtomicBoolean(false)
    private val executor = Executors.newCachedThreadPool()
    private var serverSocket: ServerSocket? = null

    val port: Int
        get() = serverSocket?.localPort ?: 0

    init {
        val loopback = InetAddress.getByName("127.0.0.1")
        serverSocket = try {
            ServerSocket(preferredPort, 32, loopback)
        } catch (_: Exception) {
            ServerSocket(0, 32, loopback)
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
            if (cleanRel.contains("..")) {
                writeStatus(s.getOutputStream(), "403 Forbidden", "Forbidden")
                return
            }

            val assetPath = "www/$cleanRel"
            val bytes = try {
                assets.open(assetPath).use { it.readBytes() }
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
