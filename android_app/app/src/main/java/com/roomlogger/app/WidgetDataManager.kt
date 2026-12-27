/* VERSION RULE: Bump the app version by +1 (e.g. 4.0.1 -> 4.0.2 across app-version.json, ui.js, index.html, sw.js, build.gradle.kts) on EVERY edit, even a single line or word change. */
package com.roomlogger.app

import android.app.PendingIntent
import android.appwidget.AppWidgetManager
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.LinearGradient
import android.graphics.Paint
import android.graphics.Path
import android.graphics.Shader
import android.net.Uri
import android.widget.RemoteViews
import org.json.JSONArray
import org.json.JSONObject
import java.net.HttpURLConnection
import java.net.URL
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt
import kotlin.math.sqrt

object WidgetDataManager {

    const val PREFS_NAME = "room_logger_apk"
    const val ACTION_REFRESH_WIDGETS = "com.roomlogger.app.ACTION_REFRESH_WIDGETS"

    private const val KEY_FB_HOST = "widget_fb_host"
    private const val KEY_FB_AUTH = "widget_fb_auth"
    private const val KEY_SNAP_JSON = "widget_snapshot_json"
    private const val KEY_SPARK_JSON = "widget_spark_json"
    private const val KEY_UPDATED_MS = "widget_updated_ms"
    private const val KEY_SYNC_STATE = "widget_sync_state"
    private const val KEY_SYNC_ERROR = "widget_sync_error"

    const val SYNC_OK = "OK"
    const val SYNC_NO_HOST = "NO_HOST"
    const val SYNC_AUTH_REQUIRED = "AUTH_REQUIRED"
    const val SYNC_AUTH_INVALID = "AUTH_INVALID"
    const val SYNC_HTTP_ERR = "HTTP_ERR"
    const val SYNC_NET_ERR = "NET_ERR"

    data class Snapshot(
        val temp: Double? = null,
        val hum: Double? = null,
        val feelsLike: Double? = null,
        val moldLevel: String = "",
        val battPct: Double? = null,
        val battV: Double? = null,
        val wallOn: Boolean = false,
        val lastSeenEpoch: Long = 0L,
        val ssid: String = "",
        val powerMode: String = "normal",
        val updatedMs: Long = 0L,
        val configured: Boolean = false,
        val hasAuth: Boolean = false,
        val syncState: String = SYNC_OK,
        val syncError: String = ""
    )

    private fun cleanHost(fbHost: String): String =
        fbHost.trim().removePrefix("https://").removePrefix("http://").trimEnd('/')

    /**
     * Called when user updates Firebase host or RTDB key in app settings, even before
     * a live snapshot is fetched. Immediately updates stored credentials and refreshes widgets.
     */
    fun saveConfigOnly(context: Context, fbHost: String?, fbAuth: String?) {
        val prefs = context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        val ed = prefs.edit()
        if (fbHost != null) {
            val h = cleanHost(fbHost)
            if (h.isNotEmpty()) ed.putString(KEY_FB_HOST, h) else ed.remove(KEY_FB_HOST)
        }
        if (fbAuth != null) {
            val a = fbAuth.trim()
            if (a.isNotEmpty()) ed.putString(KEY_FB_AUTH, a) else ed.remove(KEY_FB_AUTH)
        }
        val effectiveHost = if (fbHost != null) cleanHost(fbHost) else (prefs.getString(KEY_FB_HOST, "") ?: "")
        if (effectiveHost.isEmpty()) {
            ed.putString(KEY_SYNC_STATE, SYNC_NO_HOST)
            ed.putString(KEY_SYNC_ERROR, "Set Firebase host in app")
        } else {
            // Clear prior auth/config error when credentials are updated
            val curState = prefs.getString(KEY_SYNC_STATE, SYNC_OK) ?: SYNC_OK
            if (curState == SYNC_NO_HOST || curState == SYNC_AUTH_REQUIRED || curState == SYNC_AUTH_INVALID) {
                ed.putString(KEY_SYNC_STATE, SYNC_OK)
                ed.putString(KEY_SYNC_ERROR, "")
            }
        }
        ed.apply()
        renderAllWidgets(context, refreshing = false)
    }

    fun saveFromWeb(context: Context, fbHost: String, fbAuth: String, snapshotJson: String) {
        val prefs = context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        val ed = prefs.edit()
        val host = cleanHost(fbHost)
        if (host.isNotEmpty()) ed.putString(KEY_FB_HOST, host)
        if (fbAuth.trim().isNotEmpty()) ed.putString(KEY_FB_AUTH, fbAuth.trim())
        if (snapshotJson.isNotBlank()) {
            try {
                val incoming = JSONObject(snapshotJson)
                val spark = incoming.optJSONArray("spark")
                if (spark != null && spark.length() >= 2) {
                    ed.putString(KEY_SPARK_JSON, spark.toString())
                }
                ed.putString(KEY_SNAP_JSON, incoming.toString())
                ed.putLong(KEY_UPDATED_MS, System.currentTimeMillis())
                ed.putString(KEY_SYNC_STATE, SYNC_OK)
                ed.putString(KEY_SYNC_ERROR, "")
            } catch (_: Exception) {
            }
        }
        ed.apply()
        renderAllWidgets(context, refreshing = false)
    }

    fun loadSnapshot(context: Context): Snapshot {
        val prefs = context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        // Also fall back to web KV prefs if widget prefs don't have host/auth yet
        val webKv = context.getSharedPreferences(MainActivity.WEB_KV_PREFS, Context.MODE_PRIVATE)
        val host = (prefs.getString(KEY_FB_HOST, "") ?: "").ifBlank {
            cleanHost(webKv.getString("roomlogger_fb-host", "") ?: "")
        }
        val auth = (prefs.getString(KEY_FB_AUTH, "") ?: "").ifBlank {
            (webKv.getString("rl_fb_auth_secret", "") ?: "").trim()
        }
        val raw = prefs.getString(KEY_SNAP_JSON, "") ?: ""
        val updatedMs = prefs.getLong(KEY_UPDATED_MS, 0L)
        val syncState = prefs.getString(KEY_SYNC_STATE, if (host.isBlank()) SYNC_NO_HOST else SYNC_OK) ?: SYNC_OK
        val syncError = prefs.getString(KEY_SYNC_ERROR, "") ?: ""

        if (raw.isBlank()) {
            return Snapshot(
                configured = host.isNotBlank(),
                hasAuth = auth.isNotBlank(),
                updatedMs = updatedMs,
                syncState = if (host.isBlank()) SYNC_NO_HOST else syncState,
                syncError = if (host.isBlank()) "Set Firebase host & RTDB key in app" else syncError
            )
        }
        return try {
            val j = JSONObject(raw)
            Snapshot(
                temp = if (j.has("temp") && !j.isNull("temp")) j.optDouble("temp") else null,
                hum = if (j.has("hum") && !j.isNull("hum")) j.optDouble("hum") else null,
                feelsLike = if (j.has("feelsLike") && !j.isNull("feelsLike")) j.optDouble("feelsLike") else null,
                moldLevel = j.optString("moldLevel", ""),
                battPct = if (j.has("battPct") && !j.isNull("battPct")) j.optDouble("battPct") else null,
                battV = if (j.has("battV") && !j.isNull("battV")) j.optDouble("battV") else null,
                wallOn = j.optBoolean("wallOn", false),
                lastSeenEpoch = j.optLong("lastSeen", 0L),
                ssid = j.optString("ssid", ""),
                powerMode = j.optString("powerMode", "normal"),
                updatedMs = updatedMs,
                configured = host.isNotBlank(),
                hasAuth = auth.isNotBlank(),
                syncState = if (host.isBlank()) SYNC_NO_HOST else syncState,
                syncError = if (host.isBlank()) "Set Firebase host & RTDB key in app" else syncError
            )
        } catch (_: Exception) {
            Snapshot(
                configured = host.isNotBlank(),
                hasAuth = auth.isNotBlank(),
                updatedMs = updatedMs,
                syncState = if (host.isBlank()) SYNC_NO_HOST else syncState,
                syncError = syncError
            )
        }
    }

    private data class FetchResult(val code: Int, val json: JSONObject?, val netError: Boolean = false)

    fun fetchFromFirebaseSync(context: Context): Boolean {
        val prefs = context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        val webKv = context.getSharedPreferences(MainActivity.WEB_KV_PREFS, Context.MODE_PRIVATE)
        val host = (prefs.getString(KEY_FB_HOST, "") ?: "").trim().ifEmpty {
            cleanHost(webKv.getString("roomlogger_fb-host", "") ?: "")
        }
        val auth = (prefs.getString(KEY_FB_AUTH, "") ?: "").trim().ifEmpty {
            (webKv.getString("rl_fb_auth_secret", "") ?: "").trim()
        }

        if (host.isEmpty()) {
            prefs.edit()
                .putString(KEY_SYNC_STATE, SYNC_NO_HOST)
                .putString(KEY_SYNC_ERROR, "Set Firebase host & RTDB key in app")
                .apply()
            return false
        }

        fun buildUrl(path: String): String {
            val base = "https://$host/$path"
            return if (auth.isNotEmpty()) "$base?auth=${Uri.encode(auth)}" else base
        }

        fun getJsonWithCode(path: String): FetchResult {
            var conn: HttpURLConnection? = null
            return try {
                conn = (URL(buildUrl(path)).openConnection() as HttpURLConnection).apply {
                    requestMethod = "GET"
                    connectTimeout = 7000
                    readTimeout = 7000
                    useCaches = false
                }
                val code = conn.responseCode
                if (code in 200..299) {
                    val body = conn.inputStream.bufferedReader().use { it.readText() }
                    val obj = if (body.isNotBlank() && body != "null") JSONObject(body) else null
                    FetchResult(code, obj, false)
                } else {
                    FetchResult(code, null, false)
                }
            } catch (_: Exception) {
                FetchResult(0, null, true)
            } finally {
                conn?.disconnect()
            }
        }

        val statusRes = getJsonWithCode("status.json")
        if (statusRes.netError) {
            prefs.edit()
                .putString(KEY_SYNC_STATE, SYNC_NET_ERR)
                .putString(KEY_SYNC_ERROR, "Sync failed · Check network")
                .apply()
            return false
        }
        if (statusRes.code == 401 || statusRes.code == 403) {
            val state = if (auth.isEmpty()) SYNC_AUTH_REQUIRED else SYNC_AUTH_INVALID
            val msg = if (auth.isEmpty()) "RTDB key missing · Open app" else "RTDB key rejected (HTTP ${statusRes.code})"
            prefs.edit()
                .putString(KEY_SYNC_STATE, state)
                .putString(KEY_SYNC_ERROR, msg)
                .apply()
            return false
        }
        if (statusRes.code !in 200..299 || statusRes.json == null) {
            prefs.edit()
                .putString(KEY_SYNC_STATE, SYNC_HTTP_ERR)
                .putString(KEY_SYNC_ERROR, if (statusRes.code > 0) "Firebase HTTP ${statusRes.code}" else "No status in Firebase")
                .apply()
            return false
        }

        val status = statusRes.json
        val analyticsLive = getJsonWithCode("analytics/live.json").json
        val analyticsMold = getJsonWithCode("analytics/mold.json").json
        val hourly48h = getJsonWithCode("hourly48h.json").json

        val health = status.optJSONObject("health")
        val dht = health?.optJSONObject("dht")
        val batt = status.optJSONObject("battery")

        val temp = when {
            dht != null && dht.has("temp") && !dht.isNull("temp") -> dht.optDouble("temp")
            analyticsLive != null && analyticsLive.has("temp") -> analyticsLive.optDouble("temp")
            else -> Double.NaN
        }
        val hum = when {
            dht != null && dht.has("hum") && !dht.isNull("hum") -> dht.optDouble("hum")
            analyticsLive != null && analyticsLive.has("hum") -> analyticsLive.optDouble("hum")
            else -> Double.NaN
        }
        val feels = if (analyticsLive != null && analyticsLive.has("heatIndex")) {
            analyticsLive.optDouble("heatIndex")
        } else temp

        val snap = JSONObject().apply {
            if (!temp.isNaN()) put("temp", temp)
            if (!hum.isNaN()) put("hum", hum)
            if (!feels.isNaN()) put("feelsLike", feels)
            put("moldLevel", analyticsMold?.optString("level", "") ?: "")
            if (batt != null) {
                if (batt.has("pct") && !batt.isNull("pct")) put("battPct", batt.optDouble("pct"))
                if (batt.has("v") && !batt.isNull("v")) put("battV", batt.optDouble("v"))
                put("wallOn", batt.optBoolean("wallOn", false))
            }
            put("lastSeen", status.optLong("lastSeen", 0L))
            put("ssid", status.optString("ssid", ""))
            put("powerMode", status.optString("powerMode", "normal"))
        }

        val ed = prefs.edit()
        ed.putString(KEY_FB_HOST, host)
        if (auth.isNotEmpty()) ed.putString(KEY_FB_AUTH, auth)
        ed.putString(KEY_SNAP_JSON, snap.toString())
        ed.putLong(KEY_UPDATED_MS, System.currentTimeMillis())
        ed.putString(KEY_SYNC_STATE, SYNC_OK)
        ed.putString(KEY_SYNC_ERROR, "")

        // Extract last 24 points from hourly48h.hours (supports both JSONArray and keyed JSONObject)
        val hourItems = mutableListOf<JSONObject>()
        val hoursArr = hourly48h?.optJSONArray("hours")
        if (hoursArr != null) {
            for (i in 0 until hoursArr.length()) {
                hoursArr.optJSONObject(i)?.let { hourItems.add(it) }
            }
        } else {
            val hoursObj = hourly48h?.optJSONObject("hours")
            if (hoursObj != null) {
                val keys = hoursObj.keys().asSequence().toList().sorted()
                for (k in keys) {
                    hoursObj.optJSONObject(k)?.let { hourItems.add(it) }
                }
            }
        }
        if (hourItems.size >= 2) {
            val sparkArr = JSONArray()
            val start = max(0, hourItems.size - 24)
            for (i in start until hourItems.size) {
                val item = hourItems[i]
                val t = when {
                    item.has("t") && !item.isNull("t") -> item.optDouble("t", Double.NaN)
                    item.has("temp") && !item.isNull("temp") -> item.optDouble("temp", Double.NaN)
                    item.has("tAvg") && !item.isNull("tAvg") -> item.optDouble("tAvg", Double.NaN)
                    else -> Double.NaN
                }
                val h = when {
                    item.has("rh") && !item.isNull("rh") -> item.optDouble("rh", Double.NaN)
                    item.has("h") && !item.isNull("h") -> item.optDouble("h", Double.NaN)
                    item.has("hAvg") && !item.isNull("hAvg") -> item.optDouble("hAvg", Double.NaN)
                    else -> Double.NaN
                }
                if (!t.isNaN() || !h.isNaN()) {
                    sparkArr.put(JSONObject().apply {
                        if (!t.isNaN()) put("t", t)
                        if (!h.isNaN()) put("h", h)
                    })
                }
            }
            if (sparkArr.length() >= 2) {
                ed.putString(KEY_SPARK_JSON, sparkArr.toString())
            }
        }
        ed.apply()
        return true
    }

    fun renderAllWidgets(context: Context, refreshing: Boolean = false) {
        val mgr = AppWidgetManager.getInstance(context)
        val snap = loadSnapshot(context)

        val compactIds = mgr.getAppWidgetIds(ComponentName(context, CompactClimateWidgetProvider::class.java))
        for (id in compactIds) {
            mgr.updateAppWidget(id, buildCompactViews(context, snap, refreshing))
        }

        val fullIds = mgr.getAppWidgetIds(ComponentName(context, FullStatusWidgetProvider::class.java))
        for (id in fullIds) {
            val opts = mgr.getAppWidgetOptions(id)
            val minW = opts.getInt(AppWidgetManager.OPTION_APPWIDGET_MIN_WIDTH, 280)
            val minH = opts.getInt(AppWidgetManager.OPTION_APPWIDGET_MIN_HEIGHT, 130)
            mgr.updateAppWidget(id, buildFullViews(context, snap, refreshing, minW, minH))
        }

        val slimIds = mgr.getAppWidgetIds(ComponentName(context, SlimBarWidgetProvider::class.java))
        for (id in slimIds) {
            mgr.updateAppWidget(id, buildSlimViews(context, snap, refreshing))
        }
    }

    private fun openAppPendingIntent(context: Context): PendingIntent {
        val intent = Intent(context, MainActivity::class.java).apply {
            flags = Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_CLEAR_TOP
        }
        return PendingIntent.getActivity(
            context,
            101,
            intent,
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE
        )
    }

    private fun refreshPendingIntent(context: Context): PendingIntent {
        val intent = Intent(context, FullStatusWidgetProvider::class.java).apply {
            action = ACTION_REFRESH_WIDGETS
        }
        return PendingIntent.getBroadcast(
            context,
            202,
            intent,
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE
        )
    }

    private enum class OnlineState { ONLINE, STALE, OFFLINE }

    private fun computeOnlineState(snap: Snapshot): Pair<OnlineState, Long> {
        if (snap.syncState == SYNC_NO_HOST || snap.syncState == SYNC_AUTH_REQUIRED || snap.syncState == SYNC_AUTH_INVALID) {
            return OnlineState.OFFLINE to -1L
        }
        if (snap.lastSeenEpoch <= 0L) return OnlineState.OFFLINE to -1L
        val ageSec = max(0L, (System.currentTimeMillis() / 1000L) - snap.lastSeenEpoch)
        val threshold = when (snap.powerMode.lowercase()) {
            "high" -> 2100L
            "medium" -> 1200L
            "low" -> 600L
            else -> 300L
        }
        val state = when {
            ageSec <= threshold -> OnlineState.ONLINE
            ageSec <= threshold * 3 -> OnlineState.STALE
            else -> OnlineState.OFFLINE
        }
        return state to ageSec
    }

    private fun isConfigOrAuthIssue(snap: Snapshot): Boolean =
        !snap.configured ||
            snap.syncState == SYNC_NO_HOST ||
            snap.syncState == SYNC_AUTH_REQUIRED ||
            snap.syncState == SYNC_AUTH_INVALID

    private fun dotDrawable(state: OnlineState): Int = when (state) {
        OnlineState.ONLINE -> R.drawable.widget_dot_online
        OnlineState.STALE -> R.drawable.widget_dot_stale
        OnlineState.OFFLINE -> R.drawable.widget_dot_offline
    }

    private fun formatAge(ageSec: Long): String {
        if (ageSec < 0L) return "Tap to sync"
        return when {
            ageSec < 60 -> "now"
            ageSec < 3600 -> "${ageSec / 60}m ago"
            ageSec < 86400 -> "${ageSec / 3600}h ago"
            else -> "${ageSec / 86400}d ago"
        }
    }

    private fun formatBattery(snap: Snapshot): Pair<String, Int> {
        if (snap.wallOn) {
            return "⚡ Wall" to Color.parseColor("#34D399")
        }
        val pct = snap.battPct
        val v = snap.battV
        if (pct == null && v == null) {
            return "--%" to Color.parseColor("#94A3B8")
        }
        val pctInt = (pct ?: 0.0).toInt().coerceIn(0, 100)
        val label = if (v != null && v > 0.5) {
            String.format(Locale.US, "%d%% · %.2fV", pctInt, v)
        } else {
            "$pctInt%"
        }
        val color = when {
            pctInt <= 15 -> Color.parseColor("#F87171")
            pctInt <= 35 -> Color.parseColor("#FBBF24")
            else -> Color.parseColor("#34D399")
        }
        return label to color
    }

    private fun moldColor(level: String, fallback: Int): Int = when (level.lowercase()) {
        "safe" -> Color.parseColor("#34D399")
        "low", "moderate", "watch", "elevated" -> Color.parseColor("#FBBF24")
        "high", "danger" -> Color.parseColor("#F87171")
        else -> fallback
    }

    private fun buildCompactViews(context: Context, snap: Snapshot, refreshing: Boolean): RemoteViews {
        val rv = RemoteViews(context.packageName, R.layout.widget_compact_climate)
        val (state, ageSec) = computeOnlineState(snap)
        val cfgIssue = isConfigOrAuthIssue(snap)

        rv.setImageViewResource(R.id.w_status_dot, dotDrawable(state))
        rv.setTextViewText(
            R.id.w_status_label,
            when {
                refreshing -> "SYNCING..."
                snap.syncState == SYNC_AUTH_REQUIRED -> "NO RTDB KEY"
                snap.syncState == SYNC_AUTH_INVALID -> "BAD RTDB KEY"
                !snap.configured || snap.syncState == SYNC_NO_HOST -> "SETUP NEEDED"
                state == OnlineState.ONLINE -> "LIVE"
                state == OnlineState.STALE -> "STALE"
                else -> "OFFLINE"
            }
        )

        rv.setTextViewText(
            R.id.w_temp,
            snap.temp?.let { String.format(Locale.US, "%.1f°", it) } ?: "--.-°"
        )
        rv.setTextViewText(
            R.id.w_hum,
            snap.hum?.let { String.format(Locale.US, "%.0f%%", it) } ?: "--%"
        )

        val (battText, battColor) = formatBattery(snap)
        val badgeText = when {
            snap.syncState == SYNC_AUTH_REQUIRED || snap.syncState == SYNC_AUTH_INVALID -> "Set Key"
            !snap.configured || snap.syncState == SYNC_NO_HOST -> "Setup"
            snap.moldLevel.isNotEmpty() -> snap.moldLevel
            snap.battPct != null || snap.wallOn -> battText.substringBefore(" ·")
            else -> "Open"
        }
        rv.setTextViewText(R.id.w_badge, badgeText)
        rv.setTextColor(
            R.id.w_badge,
            if (cfgIssue) Color.parseColor("#FBBF24") else moldColor(snap.moldLevel, battColor)
        )
        rv.setTextViewText(
            R.id.w_age,
            when {
                refreshing -> "Updating..."
                cfgIssue -> "Open app"
                snap.syncState == SYNC_NET_ERR -> "Net err"
                else -> formatAge(ageSec)
            }
        )

        rv.setOnClickPendingIntent(R.id.widget_root, openAppPendingIntent(context))
        rv.setOnClickPendingIntent(R.id.w_btn_refresh, refreshPendingIntent(context))
        return rv
    }

    private fun buildFullViews(
        context: Context,
        snap: Snapshot,
        refreshing: Boolean,
        widgetWidthDp: Int,
        widgetHeightDp: Int
    ): RemoteViews {
        val rv = RemoteViews(context.packageName, R.layout.widget_full_status)
        val (state, ageSec) = computeOnlineState(snap)
        val cfgIssue = isConfigOrAuthIssue(snap)

        rv.setImageViewResource(R.id.w_status_dot, dotDrawable(state))
        rv.setTextViewText(
            R.id.w_title,
            when {
                refreshing -> "SYNCING..."
                snap.syncState == SYNC_AUTH_REQUIRED -> "ROOM LOGGER · NO RTDB KEY"
                snap.syncState == SYNC_AUTH_INVALID -> "ROOM LOGGER · AUTH ERROR"
                !snap.configured || snap.syncState == SYNC_NO_HOST -> "ROOM LOGGER · SETUP"
                state == OnlineState.ONLINE -> "ROOM LOGGER · LIVE"
                state == OnlineState.STALE -> "ROOM LOGGER · STALE"
                else -> "ROOM LOGGER · OFFLINE"
            }
        )

        val (battText, battColor) = formatBattery(snap)
        if (cfgIssue) {
            rv.setTextViewText(
                R.id.w_batt_chip,
                if (snap.syncState == SYNC_AUTH_REQUIRED || snap.syncState == SYNC_AUTH_INVALID) "Key Needed" else "Setup"
            )
            rv.setTextColor(R.id.w_batt_chip, Color.parseColor("#FBBF24"))
        } else {
            rv.setTextViewText(R.id.w_batt_chip, battText)
            rv.setTextColor(R.id.w_batt_chip, battColor)
        }

        rv.setTextViewText(
            R.id.w_temp,
            snap.temp?.let { String.format(Locale.US, "%.1f°", it) } ?: "--.-°"
        )
        rv.setTextViewText(
            R.id.w_feels,
            snap.feelsLike?.let { String.format(Locale.US, "Feels %.1f°C", it) } ?: "Feels --.-°C"
        )
        rv.setTextViewText(
            R.id.w_hum,
            snap.hum?.let { String.format(Locale.US, "%.0f%%", it) } ?: "--%"
        )

        val mold = snap.moldLevel.ifBlank { "--" }
        rv.setTextViewText(R.id.w_mold, "Mold: $mold")
        rv.setTextColor(R.id.w_mold, moldColor(mold, Color.parseColor("#94A3B8")))

        val leftMeta = when {
            snap.syncState == SYNC_AUTH_REQUIRED -> "RTDB key missing — open app to save key"
            snap.syncState == SYNC_AUTH_INVALID -> snap.syncError.ifBlank { "RTDB key rejected — update in app" }
            !snap.configured || snap.syncState == SYNC_NO_HOST -> "Set Firebase host & RTDB key in app"
            snap.syncState == SYNC_NET_ERR || snap.syncState == SYNC_HTTP_ERR -> snap.syncError.ifBlank { "Sync failed — tap refresh" }
            snap.ssid.isNotBlank() -> "${snap.ssid} · ${snap.powerMode}"
            else -> "ESP32 ${state.name.lowercase()}"
        }
        rv.setTextViewText(R.id.w_meta_left, leftMeta)
        rv.setTextColor(
            R.id.w_meta_left,
            if (cfgIssue || snap.syncState == SYNC_HTTP_ERR) Color.parseColor("#FBBF24") else Color.parseColor("#64748B")
        )

        val rightMeta = if (refreshing) {
            "Updating..."
        } else if (cfgIssue) {
            "Open app"
        } else if (ageSec >= 0L) {
            val timeStr = if (snap.updatedMs > 0L) {
                SimpleDateFormat("h:mm a", Locale.getDefault()).format(Date(snap.updatedMs))
            } else ""
            if (timeStr.isNotEmpty()) "${formatAge(ageSec)} · $timeStr" else formatAge(ageSec)
        } else {
            "--:--"
        }
        rv.setTextViewText(R.id.w_meta_right, rightMeta)

        // Render high-DPI anti-aliased sparkline bitmap matching exact widget size
        val sparkBmp = renderSparklineBitmap(context, widgetWidthDp, widgetHeightDp)
        rv.setImageViewBitmap(R.id.w_sparkline, sparkBmp)

        rv.setOnClickPendingIntent(R.id.widget_root, openAppPendingIntent(context))
        rv.setOnClickPendingIntent(R.id.w_btn_refresh, refreshPendingIntent(context))
        return rv
    }

    private fun buildSlimViews(context: Context, snap: Snapshot, refreshing: Boolean): RemoteViews {
        val rv = RemoteViews(context.packageName, R.layout.widget_slim_bar)
        val (state, ageSec) = computeOnlineState(snap)
        val cfgIssue = isConfigOrAuthIssue(snap)

        rv.setImageViewResource(R.id.w_status_dot, dotDrawable(state))
        rv.setTextViewText(
            R.id.w_temp,
            snap.temp?.let { String.format(Locale.US, "%.1f°C", it) } ?: "--.-°C"
        )
        rv.setTextViewText(
            R.id.w_hum,
            snap.hum?.let { String.format(Locale.US, "%.0f%%", it) } ?: "--%"
        )

        val (battText, battColor) = formatBattery(snap)
        if (cfgIssue) {
            rv.setTextViewText(
                R.id.w_batt_chip,
                if (snap.syncState == SYNC_AUTH_REQUIRED || snap.syncState == SYNC_AUTH_INVALID) "No Key" else "Setup"
            )
            rv.setTextColor(R.id.w_batt_chip, Color.parseColor("#FBBF24"))
        } else {
            rv.setTextViewText(R.id.w_batt_chip, battText.substringBefore(" ·"))
            rv.setTextColor(R.id.w_batt_chip, battColor)
        }

        rv.setTextViewText(
            R.id.w_age,
            when {
                refreshing -> "..."
                snap.syncState == SYNC_AUTH_REQUIRED || snap.syncState == SYNC_AUTH_INVALID -> "Set RTDB key"
                !snap.configured || snap.syncState == SYNC_NO_HOST -> "Open app"
                else -> formatAge(ageSec)
            }
        )

        rv.setOnClickPendingIntent(R.id.widget_root, openAppPendingIntent(context))
        rv.setOnClickPendingIntent(R.id.w_btn_refresh, refreshPendingIntent(context))
        return rv
    }

    private fun renderSparklineBitmap(context: Context, widgetWidthDp: Int, widgetHeightDp: Int): Bitmap {
        val density = context.resources.displayMetrics.density.coerceIn(2.0f, 4.0f)
        // Estimate sparkline container dp inside widget_full_status.xml
        val sparkWdp = max(110f, widgetWidthDp - 188f)
        val sparkHdp = max(56f, widgetHeightDp - 64f)

        // Render at full native density (minimum 3x) for razor-sharp lines, while keeping
        // total pixels <= 220,000 (~880 KB ARGB_8888) so RemoteViews IPC never overflows.
        val scale = max(3.0f, density)
        var w = (sparkWdp * scale).roundToInt().coerceIn(480, 900)
        var h = (sparkHdp * scale).roundToInt().coerceIn(200, 420)
        val maxPixels = 220_000.0
        if (w.toDouble() * h.toDouble() > maxPixels) {
            val shrink = sqrt(maxPixels / (w.toDouble() * h.toDouble()))
            w = max(360, (w * shrink).roundToInt())
            h = max(160, (h * shrink).roundToInt())
        }
        val strokeScale = h / 220f

        val bmp = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888)
        val canvas = Canvas(bmp)

        val prefs = context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        val raw = prefs.getString(KEY_SPARK_JSON, "") ?: ""
        val temps = mutableListOf<Float>()
        val hums = mutableListOf<Float>()

        if (raw.isNotBlank()) {
            try {
                val arr = JSONArray(raw)
                for (i in 0 until arr.length()) {
                    val obj = arr.optJSONObject(i) ?: continue
                    val t = obj.optDouble("t", Double.NaN)
                    val rh = obj.optDouble("h", obj.optDouble("rh", Double.NaN))
                    if (!t.isNaN()) temps.add(t.toFloat())
                    if (!rh.isNaN()) hums.add(rh.toFloat())
                }
            } catch (_: Exception) {
            }
        }

        // Crisp hairline grid lines
        val gridPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.argb(28, 255, 255, 255)
            strokeWidth = max(1.5f, 1.8f * strokeScale)
            style = Paint.Style.STROKE
        }
        val padH = 14f * strokeScale
        canvas.drawLine(padH, h * 0.34f, w - padH, h * 0.34f, gridPaint)
        canvas.drawLine(padH, h * 0.68f, w - padH, h * 0.68f, gridPaint)

        if (temps.size < 2 && hums.size < 2) {
            val demoT = listOf(0.45f, 0.30f, 0.55f, 0.25f, 0.50f, 0.32f, 0.40f)
            val demoH = listOf(0.75f, 0.65f, 0.80f, 0.62f, 0.76f, 0.68f, 0.72f)
            drawNormalizedSeries(canvas, w, h, strokeScale, demoH, Color.parseColor("#6638BDF8"), fill = false, dot = false)
            drawNormalizedSeries(canvas, w, h, strokeScale, demoT, Color.parseColor("#88FF7A45"), fill = false, dot = true)
            return bmp
        }

        if (hums.size >= 2) {
            val normH = normalize(hums, topPad = 0.50f, botPad = 0.88f)
            drawNormalizedSeries(canvas, w, h, strokeScale, normH, Color.parseColor("#D838BDF8"), fill = false, dot = false)
        }
        if (temps.size >= 2) {
            val normT = normalize(temps, topPad = 0.14f, botPad = 0.58f)
            drawNormalizedSeries(canvas, w, h, strokeScale, normT, Color.parseColor("#FF7A45"), fill = true, dot = true)
        }
        return bmp
    }

    private fun normalize(values: List<Float>, topPad: Float, botPad: Float): List<Float> {
        var mn = Float.MAX_VALUE
        var mx = -Float.MAX_VALUE
        for (v in values) {
            mn = min(mn, v)
            mx = max(mx, v)
        }
        val span = max(0.5f, mx - mn)
        return values.map { v ->
            val frac = (v - mn) / span
            botPad - frac * (botPad - topPad)
        }
    }

    private fun drawNormalizedSeries(
        canvas: Canvas,
        w: Int,
        h: Int,
        strokeScale: Float,
        normY: List<Float>,
        strokeColor: Int,
        fill: Boolean,
        dot: Boolean
    ) {
        val padL = 18f * strokeScale
        val padR = 26f * strokeScale
        val usableW = w - padL - padR
        val n = normY.size
        if (n < 2) return

        val ptsX = FloatArray(n) { i -> padL + usableW * (i.toFloat() / (n - 1).toFloat()) }
        val ptsY = FloatArray(n) { i -> normY[i] * h }

        val linePath = Path().apply {
            moveTo(ptsX[0], ptsY[0])
            for (i in 1 until n) {
                val midX = (ptsX[i - 1] + ptsX[i]) * 0.5f
                quadTo(ptsX[i - 1], ptsY[i - 1], midX, (ptsY[i - 1] + ptsY[i]) * 0.5f)
            }
            lineTo(ptsX[n - 1], ptsY[n - 1])
        }

        if (fill) {
            val fillPath = Path(linePath).apply {
                lineTo(ptsX[n - 1], h - 8f * strokeScale)
                lineTo(ptsX[0], h - 8f * strokeScale)
                close()
            }
            val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG or Paint.DITHER_FLAG).apply {
                style = Paint.Style.FILL
                shader = LinearGradient(
                    0f, h * 0.12f, 0f, h.toFloat(),
                    Color.argb(76, 255, 122, 69),
                    Color.argb(0, 255, 122, 69),
                    Shader.TileMode.CLAMP
                )
            }
            canvas.drawPath(fillPath, fillPaint)
        }

        val linePaint = Paint(Paint.ANTI_ALIAS_FLAG or Paint.DITHER_FLAG).apply {
            color = strokeColor
            strokeWidth = max(4.0f, 6.2f * strokeScale)
            style = Paint.Style.STROKE
            strokeCap = Paint.Cap.ROUND
            strokeJoin = Paint.Join.ROUND
        }
        canvas.drawPath(linePath, linePaint)

        if (dot) {
            val ex = ptsX[n - 1]
            val ey = ptsY[n - 1]
            val glowPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = Color.argb(85, 255, 122, 69)
                style = Paint.Style.FILL
            }
            canvas.drawCircle(ex, ey, 14f * strokeScale, glowPaint)
            val dotPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = Color.parseColor("#F8FAFC")
                style = Paint.Style.FILL
            }
            canvas.drawCircle(ex, ey, 7.0f * strokeScale, dotPaint)
        }
    }
}
