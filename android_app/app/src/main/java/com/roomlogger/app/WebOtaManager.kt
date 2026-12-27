/* VERSION RULE: Bump the app version by +1 (e.g. 4.0.1 -> 4.0.2 across app-version.json, ui.js, index.html, sw.js, build.gradle.kts) on EVERY edit, even a single line or word change. */
package com.roomlogger.app

import android.content.Context
import org.json.JSONObject
import java.io.File
import java.net.HttpURLConnection
import java.net.URL

/**
 * Over-The-Air (OTA) web dashboard updater for the Android APK.
 *
 * Checks app-version.json on GitHub (raw.githubusercontent.com/<repo>/<branch>)
 * and downloads updated HTML/CSS/JS files into filesDir/ota_web/ so pushing web
 * changes to GitHub updates the APK automatically without downloading or reinstalling
 * a new APK.
 */
object WebOtaManager {

    private const val OTA_DIR_NAME = "ota_web"
    private const val STAGING_DIR_NAME = "ota_web_staging"
    private const val BACKUP_DIR_NAME = "ota_web_backup"
    private const val DEFAULT_REPO = "metro-pencil/Fetch"
    private const val DEFAULT_BRANCH = "main"

    private val CORE_REQUIRED_FILES = listOf(
        "index.html",
        "app-version.json",
        "ui.js",
        "data.js",
        "cloud.js",
        "charts.js"
    )

    private val WEB_FILES = listOf(
        "index.html",
        "base.css",
        "themes.css",
        "ui.js",
        "data.js",
        "cloud.js",
        "charts.js",
        "analytics.js",
        "recovery.js",
        "deploy.js",
        "chaos.js",
        "master.js",
        "sw.js",
        "manifest.json",
        "app-version.json"
    )

    data class OtaResult(
        val status: String,         // "updated", "up_to_date", "error"
        val activeVersion: String,
        val remoteVersion: String,
        val updated: Boolean,
        val message: String
    ) {
        fun toJson(): String = JSONObject().apply {
            put("status", status)
            put("activeVersion", activeVersion)
            put("remoteVersion", remoteVersion)
            put("updated", updated)
            put("message", message)
        }.toString()
    }

    fun getOtaDir(context: Context): File = File(context.filesDir, OTA_DIR_NAME)

    fun getBundledVersion(context: Context): String {
        return try {
            val txt = context.assets.open("www/app-version.json").bufferedReader().use { it.readText() }
            JSONObject(txt).optString("version", "4.0.0").removePrefix("v").trim()
        } catch (_: Exception) {
            "4.0.0"
        }
    }

    fun getOtaVersion(context: Context): String {
        val f = File(getOtaDir(context), "app-version.json")
        if (!f.isFile) return ""
        return try {
            JSONObject(f.readText(Charsets.UTF_8)).optString("version", "").removePrefix("v").trim()
        } catch (_: Exception) {
            ""
        }
    }

    fun getActiveVersion(context: Context): String {
        val otaVer = getOtaVersion(context)
        val bundledVer = getBundledVersion(context)
        return if (otaVer.isNotEmpty() && compareSemver(otaVer, bundledVer) >= 0) otaVer else bundledVer
    }

    /**
     * If the user installed a newer APK whose bundled version exceeds an older
     * OTA folder, wipe the stale OTA folder so the new APK's assets are served.
     */
    fun reconcileWithBundledApk(context: Context) {
        val otaDir = getOtaDir(context)
        if (!otaDir.exists()) return
        val otaVer = getOtaVersion(context)
        val bundledVer = getBundledVersion(context)
        if (otaVer.isEmpty() || compareSemver(bundledVer, otaVer) > 0) {
            otaDir.deleteRecursively()
        }
    }

    fun getConfiguredRepoBranch(context: Context): Pair<String, String> {
        val kv = context.getSharedPreferences(MainActivity.WEB_KV_PREFS, Context.MODE_PRIVATE)
        val repo = (kv.getString("rl_gh_repo_v1", "") ?: "").trim()
            .ifEmpty { DEFAULT_REPO }
        val branch = (kv.getString("rl_gh_branch_v1", "") ?: "").trim()
            .ifEmpty { DEFAULT_BRANCH }
        return repo to branch
    }

    fun getInfoJson(context: Context): String {
        val (repo, branch) = getConfiguredRepoBranch(context)
        val bundled = getBundledVersion(context)
        val ota = getOtaVersion(context)
        val active = getActiveVersion(context)
        return JSONObject().apply {
            put("repo", repo)
            put("branch", branch)
            put("bundledVersion", bundled)
            put("otaVersion", ota)
            put("activeVersion", active)
            put("usingOta", ota.isNotEmpty() && compareSemver(ota, bundled) >= 0)
        }.toString()
    }

    fun compareSemver(a: String, b: String): Int {
        val pa = a.removePrefix("v").trim().split(".").map { it.toIntOrNull() ?: 0 }
        val pb = b.removePrefix("v").trim().split(".").map { it.toIntOrNull() ?: 0 }
        for (i in 0 until 3) {
            val va = pa.getOrElse(i) { 0 }
            val vb = pb.getOrElse(i) { 0 }
            if (va != vb) return va.compareTo(vb)
        }
        return 0
    }

    private fun downloadBytes(urlStr: String, timeoutMs: Int = 10_000): ByteArray? {
        var conn: HttpURLConnection? = null
        return try {
            conn = (URL(urlStr).openConnection() as HttpURLConnection).apply {
                requestMethod = "GET"
                connectTimeout = timeoutMs
                readTimeout = timeoutMs
                useCaches = false
                setRequestProperty("Cache-Control", "no-cache")
            }
            if (conn.responseCode in 200..299) {
                conn.inputStream.use { it.readBytes() }
            } else {
                null
            }
        } catch (_: Exception) {
            null
        } finally {
            conn?.disconnect()
        }
    }

    @Synchronized
    fun checkAndUpdateSync(context: Context, force: Boolean = false): OtaResult {
        reconcileWithBundledApk(context)
        val activeVer = getActiveVersion(context)
        val (repo, branch) = getConfiguredRepoBranch(context)
        val baseUrl = "https://raw.githubusercontent.com/$repo/$branch"
        val ts = System.currentTimeMillis()

        val verBytes = downloadBytes("$baseUrl/app-version.json?_=$ts", 8000)
            ?: return OtaResult(
                status = "error",
                activeVersion = activeVer,
                remoteVersion = "",
                updated = false,
                message = "Could not reach GitHub ($repo@$branch)"
            )

        val remoteVer = try {
            JSONObject(String(verBytes, Charsets.UTF_8)).optString("version", "").removePrefix("v").trim()
        } catch (_: Exception) {
            ""
        }
        if (remoteVer.isEmpty()) {
            return OtaResult(
                status = "error",
                activeVersion = activeVer,
                remoteVersion = "",
                updated = false,
                message = "Invalid app-version.json on GitHub"
            )
        }

        if (!force && compareSemver(remoteVer, activeVer) <= 0) {
            return OtaResult(
                status = "up_to_date",
                activeVersion = activeVer,
                remoteVersion = remoteVer,
                updated = false,
                message = "Up to date (v$activeVer)"
            )
        }

        val staging = File(context.filesDir, STAGING_DIR_NAME)
        val otaDir = getOtaDir(context)
        val backupDir = File(context.filesDir, BACKUP_DIR_NAME)
        staging.deleteRecursively()
        staging.mkdirs()

        var downloadedCount = 0
        for (name in WEB_FILES) {
            val bytes = if (name == "app-version.json") {
                verBytes
            } else {
                downloadBytes("$baseUrl/$name?_=$ts", 12_000)
            }
            if (bytes != null && bytes.isNotEmpty()) {
                File(staging, name).writeBytes(bytes)
                downloadedCount++
            } else if (name in CORE_REQUIRED_FILES) {
                staging.deleteRecursively()
                return OtaResult(
                    status = "error",
                    activeVersion = activeVer,
                    remoteVersion = remoteVer,
                    updated = false,
                    message = "Failed to download required file: $name"
                )
            }
        }

        // Atomic swap staging -> ota_web
        backupDir.deleteRecursively()
        if (otaDir.exists() && !otaDir.renameTo(backupDir)) {
            otaDir.deleteRecursively()
        }
        val swapped = staging.renameTo(otaDir)
        if (!swapped) {
            // Restore backup if swap failed
            if (backupDir.exists()) backupDir.renameTo(otaDir)
            staging.deleteRecursively()
            return OtaResult(
                status = "error",
                activeVersion = activeVer,
                remoteVersion = remoteVer,
                updated = false,
                message = "Could not apply OTA update folder"
            )
        }
        backupDir.deleteRecursively()

        return OtaResult(
            status = "updated",
            activeVersion = remoteVer,
            remoteVersion = remoteVer,
            updated = true,
            message = "Updated to v$remoteVer ($downloadedCount files from GitHub)"
        )
    }
}
