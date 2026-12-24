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

object WidgetDataManager {

    const val PREFS_NAME = "room_logger_apk"
    const val ACTION_REFRESH_WIDGETS = "com.roomlogger.app.ACTION_REFRESH_WIDGETS"

    private const val KEY_FB_HOST = "widget_fb_host"
    private const val KEY_FB_AUTH = "widget_fb_auth"
    private const val KEY_SNAP_JSON = "widget_snapshot_json"
    private const val KEY_SPARK_JSON = "widget_spark_json"
    private const val KEY_UPDATED_MS = "widget_updated_ms"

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
    )

    fun saveFromWeb(context: Context, fbHost: String, fbAuth: String, snapshotJson: String) {
        val prefs = context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        val ed = prefs.edit()
        val cleanHost = fbHost.trim().removePrefix("https://").removePrefix("http://").trimEnd('/')
        if (cleanHost.isNotEmpty()) ed.putString(KEY_FB_HOST, cleanHost)
        if (fbAuth.isNotEmpty()) ed.putString(KEY_FB_AUTH, fbAuth.trim())
        if (snapshotJson.isNotBlank()) {
            try {
                val incoming = JSONObject(snapshotJson)
                // Preserve sparkline if incoming has one, else keep existing
                val spark = incoming.optJSONArray("spark")
                if (spark != null && spark.length() >= 2) {
                    ed.putString(KEY_SPARK_JSON, spark.toString())
                }
                ed.putString(KEY_SNAP_JSON, incoming.toString())
                ed.putLong(KEY_UPDATED_MS, System.currentTimeMillis())
            } catch (_: Exception) {
            }
        }
        ed.apply()
        renderAllWidgets(context, refreshing = false)
    }

    fun loadSnapshot(context: Context): Snapshot {
        val prefs = context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        val host = prefs.getString(KEY_FB_HOST, "") ?: ""
        val raw = prefs.getString(KEY_SNAP_JSON, "") ?: ""
        val updatedMs = prefs.getLong(KEY_UPDATED_MS, 0L)
        if (raw.isBlank()) {
            return Snapshot(configured = host.isNotBlank(), updatedMs = updatedMs)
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
                configured = true,
            )
        } catch (_: Exception) {
            Snapshot(configured = host.isNotBlank(), updatedMs = updatedMs)
        }
    }

    fun fetchFromFirebaseSync(context: Context): Boolean {
        val prefs = context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        val host = (prefs.getString(KEY_FB_HOST, "") ?: "").trim()
        val auth = (prefs.getString(KEY_FB_AUTH, "") ?: "").trim()
        if (host.isEmpty()) return false

        fun buildUrl(path: String): String {
            val base = "https://$host/$path"
            return if (auth.isNotEmpty()) "$base?auth=${Uri.encode(auth)}" else base
        }

        fun getJson(path: String): JSONObject? {
            var conn: HttpURLConnection? = null
            return try {
                conn = (URL(buildUrl(path)).openConnection() as HttpURLConnection).apply {
                    requestMethod = "GET"
                    connectTimeout = 7000
                    readTimeout = 7000
                    useCaches = false
                }
                if (conn.responseCode in 200..299) {
                    val body = conn.inputStream.bufferedReader().use { it.readText() }
                    if (body.isNotBlank() && body != "null") JSONObject(body) else null
                } else null
            } catch (_: Exception) {
                null
            } finally {
                conn?.disconnect()
            }
        }

        val status = getJson("status.json") ?: return false
        val analyticsLive = getJson("analytics/live.json")
        val analyticsMold = getJson("analytics/mold.json")
        val hourly48h = getJson("hourly48h.json")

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
        ed.putString(KEY_SNAP_JSON, snap.toString())
        ed.putLong(KEY_UPDATED_MS, System.currentTimeMillis())

        // Extract last 24 points from hourly48h.hours (array or object)
        val hoursArr = hourly48h?.optJSONArray("hours")
        if (hoursArr != null && hoursArr.length() >= 2) {
            val sparkArr = JSONArray()
            val start = max(0, hoursArr.length() - 24)
            for (i in start until hoursArr.length()) {
                val item = hoursArr.optJSONObject(i) ?: continue
                val t = item.optDouble("t", Double.NaN)
                val h = item.optDouble("rh", item.optDouble("h", Double.NaN))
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
            mgr.updateAppWidget(id, buildFullViews(context, snap, refreshing))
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

    private fun buildCompactViews(context: Context, snap: Snapshot, refreshing: Boolean): RemoteViews {
        val rv = RemoteViews(context.packageName, R.layout.widget_compact_climate)
        val (state, ageSec) = computeOnlineState(snap)

        rv.setImageViewResource(R.id.w_status_dot, dotDrawable(state))
        rv.setTextViewText(
            R.id.w_status_label,
            when {
                refreshing -> "SYNCING..."
                state == OnlineState.ONLINE -> "LIVE"
                state == OnlineState.STALE -> "STALE"
                snap.configured -> "OFFLINE"
                else -> "ROOM"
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
            snap.moldLevel.isNotEmpty() -> snap.moldLevel
            snap.battPct != null || snap.wallOn -> battText.substringBefore(" ·")
            else -> "Open"
        }
        rv.setTextViewText(R.id.w_badge, badgeText)
        rv.setTextColor(
            R.id.w_badge,
            when (snap.moldLevel.lowercase()) {
                "safe" -> Color.parseColor("#34D399")
                "moderate", "watch" -> Color.parseColor("#FBBF24")
                "high", "danger" -> Color.parseColor("#F87171")
                else -> battColor
            }
        )
        rv.setTextViewText(R.id.w_age, if (refreshing) "Updating..." else formatAge(ageSec))

        rv.setOnClickPendingIntent(R.id.widget_root, openAppPendingIntent(context))
        rv.setOnClickPendingIntent(R.id.w_btn_refresh, refreshPendingIntent(context))
        return rv
    }

    private fun buildFullViews(context: Context, snap: Snapshot, refreshing: Boolean): RemoteViews {
        val rv = RemoteViews(context.packageName, R.layout.widget_full_status)
        val (state, ageSec) = computeOnlineState(snap)

        rv.setImageViewResource(R.id.w_status_dot, dotDrawable(state))
        rv.setTextViewText(
            R.id.w_title,
            when {
                refreshing -> "SYNCING..."
                state == OnlineState.ONLINE -> "ROOM LOGGER · LIVE"
                state == OnlineState.STALE -> "ROOM LOGGER · STALE"
                snap.configured -> "ROOM LOGGER · OFFLINE"
                else -> "ROOM LOGGER"
            }
        )

        val (battText, battColor) = formatBattery(snap)
        rv.setTextViewText(R.id.w_batt_chip, battText)
        rv.setTextColor(R.id.w_batt_chip, battColor)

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
        rv.setTextColor(
            R.id.w_mold,
            when (mold.lowercase()) {
                "safe" -> Color.parseColor("#34D399")
                "moderate", "watch" -> Color.parseColor("#FBBF24")
                "high", "danger" -> Color.parseColor("#F87171")
                else -> Color.parseColor("#94A3B8")
            }
        )

        val leftMeta = when {
            !snap.configured -> "Tap to open app & sync Firebase"
            snap.ssid.isNotBlank() -> "${snap.ssid} · ${snap.powerMode}"
            else -> "ESP32 ${state.name.lowercase()}"
        }
        rv.setTextViewText(R.id.w_meta_left, leftMeta)

        val rightMeta = if (refreshing) {
            "Updating..."
        } else if (ageSec >= 0L) {
            val timeStr = if (snap.updatedMs > 0L) {
                SimpleDateFormat("HH:mm", Locale.getDefault()).format(Date(snap.updatedMs))
            } else ""
            if (timeStr.isNotEmpty()) "${formatAge(ageSec)} · $timeStr" else formatAge(ageSec)
        } else {
            "--:--"
        }
        rv.setTextViewText(R.id.w_meta_right, rightMeta)

        // Render 24h anti-aliased sparkline bitmap
        val sparkBmp = renderSparklineBitmap(context)
        rv.setImageViewBitmap(R.id.w_sparkline, sparkBmp)

        rv.setOnClickPendingIntent(R.id.widget_root, openAppPendingIntent(context))
        rv.setOnClickPendingIntent(R.id.w_btn_refresh, refreshPendingIntent(context))
        return rv
    }

    private fun buildSlimViews(context: Context, snap: Snapshot, refreshing: Boolean): RemoteViews {
        val rv = RemoteViews(context.packageName, R.layout.widget_slim_bar)
        val (state, ageSec) = computeOnlineState(snap)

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
        rv.setTextViewText(R.id.w_batt_chip, battText.substringBefore(" ·"))
        rv.setTextColor(R.id.w_batt_chip, battColor)

        rv.setTextViewText(R.id.w_age, if (refreshing) "..." else formatAge(ageSec))

        rv.setOnClickPendingIntent(R.id.widget_root, openAppPendingIntent(context))
        rv.setOnClickPendingIntent(R.id.w_btn_refresh, refreshPendingIntent(context))
        return rv
    }

    private fun renderSparklineBitmap(context: Context): Bitmap {
        val w = 320
        val h = 128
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

        // Subtle baseline grid lines
        val gridPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.argb(24, 255, 255, 255)
            strokeWidth = 1.5f
            style = Paint.Style.STROKE
        }
        canvas.drawLine(8f, h * 0.35f, w - 8f, h * 0.35f, gridPaint)
        canvas.drawLine(8f, h * 0.70f, w - 8f, h * 0.70f, gridPaint)

        if (temps.size < 2 && hums.size < 2) {
            // Draw iconic subtle placeholder waves matching the app logo
            val demoT = listOf(0.45f, 0.30f, 0.55f, 0.25f, 0.50f, 0.32f, 0.40f)
            val demoH = listOf(0.75f, 0.65f, 0.80f, 0.62f, 0.76f, 0.68f, 0.72f)
            drawNormalizedSeries(canvas, w, h, demoH, Color.parseColor("#6638BDF8"), fill = false, dot = false)
            drawNormalizedSeries(canvas, w, h, demoT, Color.parseColor("#88FF7A45"), fill = false, dot = true)
            return bmp
        }

        if (hums.size >= 2) {
            val normH = normalize(hums, topPad = 0.52f, botPad = 0.88f)
            drawNormalizedSeries(canvas, w, h, normH, Color.parseColor("#CC38BDF8"), fill = false, dot = false)
        }
        if (temps.size >= 2) {
            val normT = normalize(temps, topPad = 0.16f, botPad = 0.56f)
            drawNormalizedSeries(canvas, w, h, normT, Color.parseColor("#FF7A45"), fill = true, dot = true)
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
        normY: List<Float>,
        strokeColor: Int,
        fill: Boolean,
        dot: Boolean
    ) {
        val padL = 12f
        val padR = 20f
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
                lineTo(ptsX[n - 1], h - 6f)
                lineTo(ptsX[0], h - 6f)
                close()
            }
            val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                style = Paint.Style.FILL
                shader = LinearGradient(
                    0f, h * 0.12f, 0f, h.toFloat(),
                    Color.argb(72, 255, 122, 69),
                    Color.argb(0, 255, 122, 69),
                    Shader.TileMode.CLAMP
                )
            }
            canvas.drawPath(fillPath, fillPaint)
        }

        val linePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = strokeColor
            strokeWidth = 5.5f
            style = Paint.Style.STROKE
            strokeCap = Paint.Cap.ROUND
            strokeJoin = Paint.Join.ROUND
        }
        canvas.drawPath(linePath, linePaint)

        if (dot) {
            val ex = ptsX[n - 1]
            val ey = ptsY[n - 1]
            val glowPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = Color.argb(75, 255, 122, 69)
                style = Paint.Style.FILL
            }
            canvas.drawCircle(ex, ey, 11f, glowPaint)
            val dotPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = Color.parseColor("#F1F5F9")
                style = Paint.Style.FILL
            }
            canvas.drawCircle(ex, ey, 5.5f, dotPaint)
        }
    }
}
