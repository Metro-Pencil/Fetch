/* VERSION RULE: Bump the app version by +1 (e.g. 4.0.1 -> 4.0.2 across app-version.json, ui.js, index.html, sw.js, build.gradle.kts) on EVERY edit, even a single line or word change. */
package com.roomlogger.app

import android.Manifest
import android.annotation.SuppressLint
import android.app.Activity
import android.app.DownloadManager
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.ContentValues
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.PackageManager
import android.graphics.Color
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.provider.MediaStore
import android.util.Base64
import android.webkit.CookieManager
import android.webkit.HttpAuthHandler
import android.webkit.JavascriptInterface
import android.webkit.URLUtil
import android.webkit.ValueCallback
import android.webkit.WebChromeClient
import android.webkit.WebResourceRequest
import android.webkit.WebSettings
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.Toast
import androidx.activity.OnBackPressedCallback
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import androidx.core.app.NotificationCompat
import androidx.core.content.ContextCompat
import androidx.core.view.WindowInsetsControllerCompat
import org.json.JSONObject
import java.io.File
import java.io.FileOutputStream
import java.net.HttpURLConnection
import java.net.URL
import java.util.Locale
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicInteger

class MainActivity : AppCompatActivity() {

    companion object {
        const val WEB_KV_PREFS = "room_logger_web_kv"
        private const val DOWNLOAD_CHANNEL_ID = "room_logger_downloads"
        private val notifIdSeq = AtomicInteger(5000)
    }

    private lateinit var webView: WebView
    private var assetServer: LocalAssetServer? = null
    private var filePathCallback: ValueCallback<Array<Uri>>? = null
    private var homeUrl: String = ""
    private val authAttempts = ConcurrentHashMap<String, Int>()
    private val trackedDownloads = ConcurrentHashMap<Long, String>()
    private val lanExecutor = Executors.newCachedThreadPool()
    private val bgExecutor = Executors.newSingleThreadExecutor()
    private var downloadReceiverRegistered = false

    private val prefs by lazy {
        getSharedPreferences("room_logger_apk", Context.MODE_PRIVATE)
    }

    private val webKvPrefs by lazy {
        getSharedPreferences(WEB_KV_PREFS, Context.MODE_PRIVATE)
    }

    private val notifPermissionLauncher = registerForActivityResult(
        ActivityResultContracts.RequestPermission()
    ) { _ -> }

    private val fileChooserLauncher = registerForActivityResult(
        ActivityResultContracts.StartActivityForResult()
    ) { result ->
        val callback = filePathCallback ?: return@registerForActivityResult
        filePathCallback = null
        val uris: Array<Uri>? = if (result.resultCode == Activity.RESULT_OK) {
            val data = result.data
            when {
                data?.clipData != null -> {
                    val clip = data.clipData!!
                    Array(clip.itemCount) { i -> clip.getItemAt(i).uri }
                }
                data?.data != null -> arrayOf(data.data!!)
                else -> null
            }
        } else {
            null
        }
        callback.onReceiveValue(uris)
    }

    private val downloadCompleteReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            if (intent?.action != DownloadManager.ACTION_DOWNLOAD_COMPLETE) return
            val id = intent.getLongExtra(DownloadManager.EXTRA_DOWNLOAD_ID, -1L)
            if (id == -1L) return
            val trackedName = trackedDownloads.remove(id) ?: return
            try {
                val dm = getSystemService(Context.DOWNLOAD_SERVICE) as DownloadManager
                val cursor = dm.query(DownloadManager.Query().setFilterById(id))
                cursor?.use { c ->
                    if (c.moveToFirst()) {
                        val statusIdx = c.getColumnIndex(DownloadManager.COLUMN_STATUS)
                        val titleIdx = c.getColumnIndex(DownloadManager.COLUMN_TITLE)
                        val bytesIdx = c.getColumnIndex(DownloadManager.COLUMN_TOTAL_SIZE_BYTES)
                        val status = if (statusIdx >= 0) c.getInt(statusIdx) else DownloadManager.STATUS_FAILED
                        val title = if (titleIdx >= 0) c.getString(titleIdx) ?: trackedName else trackedName
                        val totalBytes = if (bytesIdx >= 0) c.getLong(bytesIdx) else -1L
                        val uri = try { dm.getUriForDownloadedFile(id) } catch (_: Exception) { null }
                        if (status == DownloadManager.STATUS_SUCCESSFUL) {
                            val sizeStr = if (totalBytes > 0) " (${formatBytes(totalBytes)})" else ""
                            showDownloadNotification(
                                title = "Download complete",
                                body = "Saved $title$sizeStr to Downloads",
                                fileUri = uri,
                                mimeType = dm.getMimeTypeForDownloadedFile(id)
                            )
                            Toast.makeText(this@MainActivity, "Downloaded $title$sizeStr", Toast.LENGTH_LONG).show()
                        } else {
                            showDownloadNotification(
                                title = "Download failed",
                                body = "Could not download $title",
                                fileUri = null,
                                mimeType = null
                            )
                            Toast.makeText(this@MainActivity, "Download failed: $title", Toast.LENGTH_LONG).show()
                        }
                    }
                }
            } catch (_: Exception) {
            }
        }
    }

    @SuppressLint("SetJavaScriptEnabled")
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        ensureDownloadNotificationChannel()
        requestNotificationPermissionIfNeeded()

        // Reconcile any previously downloaded OTA web files against bundled APK version
        WebOtaManager.reconcileWithBundledApk(this)

        assetServer = LocalAssetServer(assets, WebOtaManager.getOtaDir(this)).also { it.start() }
        homeUrl = "http://127.0.0.1:${assetServer!!.port}/index.html"

        webView = WebView(this)
        applyNativeThemeColors(prefs.getString("theme", "kinetic") ?: "kinetic")
        setContentView(webView)

        CookieManager.getInstance().setAcceptCookie(true)
        CookieManager.getInstance().setAcceptThirdPartyCookies(webView, true)

        with(webView.settings) {
            javaScriptEnabled = true
            domStorageEnabled = true
            databaseEnabled = true
            allowFileAccess = true
            allowContentAccess = true
            mixedContentMode = WebSettings.MIXED_CONTENT_ALWAYS_ALLOW
            mediaPlaybackRequiresUserGesture = false
            useWideViewPort = true
            loadWithOverviewMode = true
            builtInZoomControls = false
            displayZoomControls = false
            cacheMode = WebSettings.LOAD_DEFAULT
        }

        webView.addJavascriptInterface(AndroidBridge(this), "AndroidBridge")

        try {
            ContextCompat.registerReceiver(
                this,
                downloadCompleteReceiver,
                IntentFilter(DownloadManager.ACTION_DOWNLOAD_COMPLETE),
                ContextCompat.RECEIVER_EXPORTED
            )
            downloadReceiverRegistered = true
        } catch (_: Exception) {
        }

        webView.webViewClient = object : WebViewClient() {
            override fun shouldOverrideUrlLoading(
                view: WebView?,
                request: WebResourceRequest?
            ): Boolean {
                val uri = request?.url ?: return false
                val host = uri.host.orEmpty().lowercase()
                val scheme = uri.scheme.orEmpty().lowercase()

                if (scheme == "http" || scheme == "https") {
                    if (isLocalHost(host)) {
                        return false
                    }
                    try {
                        startActivity(Intent(Intent.ACTION_VIEW, uri))
                    } catch (_: Exception) {
                    }
                    return true
                }
                return false
            }

            override fun onReceivedHttpAuthRequest(
                view: WebView?,
                handler: HttpAuthHandler?,
                host: String?,
                realm: String?
            ) {
                val h = host.orEmpty().lowercase()
                if (handler == null || !isLanEspHost(h)) {
                    handler?.cancel()
                    return
                }
                val (user, pass) = getCredsForHost(h)
                if (user.isEmpty() && pass.isEmpty()) {
                    handler.cancel()
                    runOnUiThread {
                        Toast.makeText(
                            this@MainActivity,
                            "Save your ESP32 login in Dashboard Settings for auto-login",
                            Toast.LENGTH_LONG
                        ).show()
                    }
                    return
                }
                val tries = (authAttempts[h] ?: 0) + 1
                authAttempts[h] = tries
                if (tries <= 2) {
                    handler.proceed(user, pass)
                } else {
                    authAttempts.remove(h)
                    handler.cancel()
                    runOnUiThread {
                        Toast.makeText(
                            this@MainActivity,
                            "ESP32 rejected saved login — check credentials in Settings",
                            Toast.LENGTH_LONG
                        ).show()
                    }
                }
            }

            override fun onPageFinished(view: WebView?, url: String?) {
                super.onPageFinished(view, url)
                val uri = try { Uri.parse(url ?: "") } catch (_: Exception) { null }
                val host = uri?.host.orEmpty().lowercase()
                if (host.isNotEmpty()) {
                    authAttempts.remove(host)
                }

                // Always inject blob + data URL download hook (covers both attached AND detached <a>.click())
                val blobJs = """
                    (function() {
                      if (window.__rlAndroidHooked) return;
                      window.__rlAndroidHooked = true;
                      window.__rlDownloadBlob = function(blobUrl, filename, mime) {
                        var safeName = filename || 'room-logger-export.json';
                        if (blobUrl.indexOf('data:') === 0) {
                          var comma = blobUrl.indexOf(',');
                          if (comma >= 0) {
                            var meta = blobUrl.slice(5, comma);
                            var detectedMime = mime || meta.split(';')[0] || 'application/octet-stream';
                            var payload = blobUrl.slice(comma + 1);
                            var b64 = meta.indexOf(';base64') >= 0 ? payload : btoa(unescape(encodeURIComponent(decodeURIComponent(payload))));
                            AndroidBridge.saveBase64File(safeName, detectedMime, b64);
                          }
                          return;
                        }
                        fetch(blobUrl).then(function(r) { return r.blob(); }).then(function(b) {
                          var reader = new FileReader();
                          reader.onloadend = function() {
                            var res = reader.result || '';
                            var b64 = res.indexOf(',') >= 0 ? res.split(',')[1] : res;
                            AndroidBridge.saveBase64File(safeName, mime || b.type || 'application/octet-stream', b64);
                          };
                          reader.onerror = function() {
                            AndroidBridge.notifyDownloadError(safeName, 'Failed to read file data');
                          };
                          reader.readAsDataURL(b);
                        }).catch(function(e) {
                          console.error('Blob download failed', e);
                          AndroidBridge.notifyDownloadError(safeName, (e && e.message) ? e.message : 'Blob fetch failed');
                        });
                      };
                      var origClick = HTMLAnchorElement.prototype.click;
                      HTMLAnchorElement.prototype.click = function() {
                        try {
                          var href = this.getAttribute('href') || '';
                          var hasDl = this.hasAttribute('download');
                          if (hasDl && (href.indexOf('blob:') === 0 || href.indexOf('data:') === 0)) {
                            window.__rlDownloadBlob(href, this.getAttribute('download') || 'export.json', '');
                            return;
                          }
                        } catch(e) {}
                        return origClick.apply(this, arguments);
                      };
                      document.addEventListener('click', function(ev) {
                        var a = ev.target && ev.target.closest ? ev.target.closest('a[download]') : null;
                        if (!a) return;
                        var href = a.getAttribute('href') || '';
                        if (href.indexOf('blob:') === 0 || href.indexOf('data:') === 0) {
                          ev.preventDefault();
                          window.__rlDownloadBlob(href, a.getAttribute('download') || 'export.json', '');
                        }
                      }, true);
                    })();
                """.trimIndent()
                view?.evaluateJavascript(blobJs, null)

                // Inject custom Room Logger dashboard CSS + floating Back button on LAN ESP32 / C3 pages
                if (isLanEspHost(host)) {
                    val activeTheme = prefs.getString("theme", "kinetic") ?: "kinetic"
                    val cssB64 = Base64.encodeToString(
                        buildEspOverlayCss(activeTheme).toByteArray(Charsets.UTF_8),
                        Base64.NO_WRAP
                    )
                    val overlayJs = """
                        (function() {
                          try {
                            var css = atob('$cssB64');
                            var st = document.getElementById('rl-apk-theme');
                            if (!st) {
                              st = document.createElement('style');
                              st.id = 'rl-apk-theme';
                              (document.head || document.documentElement).appendChild(st);
                            }
                            st.textContent = css;
                            if (!document.getElementById('rl-back-dash')) {
                              var btn = document.createElement('button');
                              btn.id = 'rl-back-dash';
                              btn.type = 'button';
                              btn.textContent = '\u2190 Dashboard';
                              btn.onclick = function() { AndroidBridge.goHome(); };
                              document.body && document.body.appendChild(btn);
                            }
                          } catch(e) { console.error('Overlay inject err', e); }
                        })();
                    """.trimIndent()
                    view?.evaluateJavascript(overlayJs, null)
                }
            }
        }

        webView.webChromeClient = object : WebChromeClient() {
            override fun onShowFileChooser(
                webView: WebView?,
                filePathCallback: ValueCallback<Array<Uri>>?,
                fileChooserParams: FileChooserParams?
            ): Boolean {
                this@MainActivity.filePathCallback?.onReceiveValue(null)
                this@MainActivity.filePathCallback = filePathCallback
                val intent = try {
                    fileChooserParams?.createIntent() ?: Intent(Intent.ACTION_GET_CONTENT).apply {
                        addCategory(Intent.CATEGORY_OPENABLE)
                        type = "*/*"
                    }
                } catch (_: Exception) {
                    Intent(Intent.ACTION_GET_CONTENT).apply {
                        addCategory(Intent.CATEGORY_OPENABLE)
                        type = "*/*"
                    }
                }
                return try {
                    fileChooserLauncher.launch(intent)
                    true
                } catch (_: Exception) {
                    this@MainActivity.filePathCallback = null
                    false
                }
            }
        }

        webView.setDownloadListener { url, userAgent, contentDisposition, mimeType, _ ->
            if (url.startsWith("blob:") || url.startsWith("data:")) {
                val safeName = URLUtil.guessFileName(url, contentDisposition, mimeType)
                    .replace("'", "")
                val safeMime = (mimeType ?: "application/octet-stream").replace("'", "")
                webView.evaluateJavascript(
                    "window.__rlDownloadBlob && window.__rlDownloadBlob(${JSONObject.quote(url)}, ${JSONObject.quote(safeName)}, ${JSONObject.quote(safeMime)});",
                    null
                )
            } else {
                try {
                    val filename = URLUtil.guessFileName(url, contentDisposition, mimeType)
                    val req = DownloadManager.Request(Uri.parse(url)).apply {
                        setMimeType(mimeType)
                        addRequestHeader("User-Agent", userAgent)
                        setTitle(filename)
                        setDescription("Downloading from Room Logger")
                        setNotificationVisibility(DownloadManager.Request.VISIBILITY_VISIBLE_NOTIFY_COMPLETED)
                        setDestinationInExternalPublicDir(Environment.DIRECTORY_DOWNLOADS, filename)
                    }
                    val dm = getSystemService(Context.DOWNLOAD_SERVICE) as DownloadManager
                    val dlId = dm.enqueue(req)
                    trackedDownloads[dlId] = filename
                    Toast.makeText(this, "Downloading $filename…", Toast.LENGTH_SHORT).show()
                } catch (e: Exception) {
                    val msg = e.message ?: "Could not start download"
                    showDownloadNotification("Download failed", msg, null, null)
                    Toast.makeText(this, "Download failed: $msg", Toast.LENGTH_LONG).show()
                }
            }
        }

        onBackPressedDispatcher.addCallback(this, object : OnBackPressedCallback(true) {
            override fun handleOnBackPressed() {
                if (webView.canGoBack()) {
                    webView.goBack()
                } else {
                    isEnabled = false
                    onBackPressedDispatcher.onBackPressed()
                }
            }
        })

        // Always load homeUrl on fresh process launch (avoid restoring a dead random port from savedInstanceState)
        if (savedInstanceState != null) {
            webView.restoreState(savedInstanceState)
            val restoredUrl = webView.url.orEmpty()
            if (restoredUrl.isBlank() || (restoredUrl.startsWith("http://127.0.0.1:") && !restoredUrl.startsWith("http://127.0.0.1:${assetServer!!.port}/"))) {
                webView.loadUrl(homeUrl)
            }
        } else {
            webView.loadUrl(homeUrl)
        }

        // Silent background GitHub Web OTA check on startup
        webView.postDelayed({ runOtaCheck(force = false, silent = true) }, 1800L)
    }

    override fun onSaveInstanceState(outState: Bundle) {
        super.onSaveInstanceState(outState)
        webView.saveState(outState)
    }

    override fun onDestroy() {
        if (downloadReceiverRegistered) {
            try {
                unregisterReceiver(downloadCompleteReceiver)
            } catch (_: Exception) {
            }
            downloadReceiverRegistered = false
        }
        lanExecutor.shutdownNow()
        bgExecutor.shutdownNow()
        webView.destroy()
        assetServer?.stop()
        super.onDestroy()
    }

    private fun ensureDownloadNotificationChannel() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val nm = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
            val ch = NotificationChannel(
                DOWNLOAD_CHANNEL_ID,
                "File Downloads",
                NotificationManager.IMPORTANCE_DEFAULT
            ).apply {
                description = "Notifications when files are downloaded from Room Logger"
            }
            nm.createNotificationChannel(ch)
        }
    }

    private fun requestNotificationPermissionIfNeeded() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            if (ContextCompat.checkSelfPermission(this, Manifest.permission.POST_NOTIFICATIONS)
                != PackageManager.PERMISSION_GRANTED
            ) {
                try {
                    notifPermissionLauncher.launch(Manifest.permission.POST_NOTIFICATIONS)
                } catch (_: Exception) {
                }
            }
        }
    }

    private fun formatBytes(bytes: Long): String = when {
        bytes < 1024L -> "$bytes B"
        bytes < 1024L * 1024L -> String.format(Locale.US, "%.1f KB", bytes / 1024.0)
        else -> String.format(Locale.US, "%.2f MB", bytes / (1024.0 * 1024.0))
    }

    private fun showDownloadNotification(title: String, body: String, fileUri: Uri?, mimeType: String?) {
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU &&
                ContextCompat.checkSelfPermission(this, Manifest.permission.POST_NOTIFICATIONS)
                != PackageManager.PERMISSION_GRANTED
            ) {
                return
            }
            val openIntent = if (fileUri != null) {
                Intent(Intent.ACTION_VIEW).apply {
                    setDataAndType(fileUri, mimeType?.ifBlank { "*/*" } ?: "*/*")
                    addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_ACTIVITY_NEW_TASK)
                }
            } else {
                Intent(DownloadManager.ACTION_VIEW_DOWNLOADS).apply {
                    addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                }
            }
            val pi = PendingIntent.getActivity(
                this,
                notifIdSeq.incrementAndGet(),
                openIntent,
                PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE
            )
            val notif = NotificationCompat.Builder(this, DOWNLOAD_CHANNEL_ID)
                .setSmallIcon(android.R.drawable.stat_sys_download_done)
                .setContentTitle(title)
                .setContentText(body)
                .setStyle(NotificationCompat.BigTextStyle().bigText(body))
                .setPriority(NotificationCompat.PRIORITY_DEFAULT)
                .setAutoCancel(true)
                .setContentIntent(pi)
                .build()
            val nm = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
            nm.notify(notifIdSeq.incrementAndGet(), notif)
        } catch (_: Exception) {
        }
    }

    private fun runOtaCheck(force: Boolean, silent: Boolean) {
        bgExecutor.execute {
            val res = WebOtaManager.checkAndUpdateSync(applicationContext, force = force)
            val resJson = res.toJson()
            runOnUiThread {
                try {
                    webView.evaluateJavascript(
                        "window.__onApkOtaStatus && window.__onApkOtaStatus(${JSONObject.quote(resJson)});",
                        null
                    )
                } catch (_: Exception) {
                }
                if (res.updated) {
                    Toast.makeText(
                        this,
                        "Updated dashboard to v${res.activeVersion} from GitHub",
                        Toast.LENGTH_LONG
                    ).show()
                    try {
                        webView.clearCache(true)
                        if (homeUrl.isNotEmpty()) {
                            webView.loadUrl("$homeUrl?ota=${System.currentTimeMillis()}")
                        }
                    } catch (_: Exception) {
                    }
                } else if (!silent) {
                    Toast.makeText(this, res.message, Toast.LENGTH_SHORT).show()
                }
            }
        }
    }

    private fun applyNativeThemeColors(theme: String) {
        val normalized = theme.lowercase()
        val isLight = normalized == "atelier"
        val bgHex = when (normalized) {
            "atelier" -> "#F3EFE9"
            "kinetic" -> "#07090D"
            else -> "#0B0F14"
        }
        val colorInt = Color.parseColor(bgHex)
        runOnUiThread {
            webView.setBackgroundColor(colorInt)
            @Suppress("DEPRECATION")
            window.statusBarColor = colorInt
            @Suppress("DEPRECATION")
            window.navigationBarColor = colorInt
            val controller = WindowInsetsControllerCompat(window, window.decorView)
            controller.isAppearanceLightStatusBars = isLight
            controller.isAppearanceLightNavigationBars = isLight
        }
    }

    private data class EspThemePalette(
        val bg: String,
        val panel: String,
        val panel2: String,
        val text: String,
        val muted: String,
        val accent: String,
        val btnText: String,
        val border: String
    )

    private fun buildEspOverlayCss(theme: String): String {
        val (bg, panel, panel2, text, muted, accent, btnText, border) = when (theme.lowercase()) {
            "atelier" -> EspThemePalette("#F3EFE9", "#FAF7F2", "#EDE6DC", "#221D18", "#6B6156", "#9E6B43", "#FFFFFF", "rgba(34,29,24,0.12)")
            "kinetic" -> EspThemePalette("#07090D", "#0E1219", "#151B26", "#EBE9E4", "#8B93A1", "#F5A66B", "#0B0F14", "rgba(255,255,255,0.10)")
            else -> EspThemePalette("#0B0F14", "#121821", "#18212E", "#E6EDF3", "#8B98A8", "#FF8A5B", "#0B0F14", "rgba(255,255,255,0.10)")
        }
        return """
            :root {
              --rl-bg: $bg; --rl-panel: $panel; --rl-panel2: $panel2;
              --rl-text: $text; --rl-muted: $muted; --rl-accent: $accent;
              --rl-btn-text: $btnText; --rl-border: $border;
            }
            html, body {
              background: var(--rl-bg) !important;
              color: var(--rl-text) !important;
              font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif !important;
              line-height: 1.5 !important;
              margin: 0 !important;
              padding: 14px 14px 78px 14px !important;
              -webkit-font-smoothing: antialiased !important;
            }
            h1, h2, h3, h4 {
              color: var(--rl-text) !important;
              letter-spacing: -0.02em !important;
            }
            a { color: var(--rl-accent) !important; }
            .card, .box, .panel, fieldset, section, body > form {
              background: var(--rl-panel) !important;
              border: 1px solid var(--rl-border) !important;
              border-radius: 16px !important;
              box-shadow: 0 4px 18px rgba(0,0,0,0.08) !important;
              padding: 14px !important;
              margin-bottom: 12px !important;
            }
            .card form, .box form, .panel form, section form {
              background: transparent !important;
              border: none !important;
              box-shadow: none !important;
              padding: 0 !important;
              margin-bottom: 0 !important;
            }
            input:not([type="checkbox"]):not([type="radio"]):not([type="range"]):not([type="color"]):not([type="file"]):not([type="submit"]):not([type="button"]),
            select, textarea {
              background: var(--rl-panel2) !important;
              color: var(--rl-text) !important;
              border: 1px solid var(--rl-border) !important;
              border-radius: 10px !important;
              padding: 10px 12px !important;
              font-size: 15px !important;
              box-sizing: border-box !important;
            }
            input[type="checkbox"], input[type="radio"], input[type="range"] {
              accent-color: var(--rl-accent) !important;
            }
            button, input[type="submit"], input[type="button"], .btn {
              background: var(--rl-accent) !important;
              color: var(--rl-btn-text) !important;
              border: none !important;
              border-radius: 999px !important;
              padding: 10px 16px !important;
              font-weight: 600 !important;
              font-size: 14px !important;
              cursor: pointer !important;
            }
            button.sec, .btn.sec {
              background: var(--rl-panel2) !important;
              color: var(--rl-text) !important;
              border: 1px solid var(--rl-border) !important;
            }
            button.ok, .btn.ok {
              background: #16A34A !important;
              color: #FFFFFF !important;
            }
            button.err, .btn.err, button.remove-btn, .remove-btn {
              background: #DC2626 !important;
              color: #FFFFFF !important;
            }
            table {
              width: 100% !important;
              border-collapse: collapse !important;
              background: var(--rl-panel) !important;
              border-radius: 12px !important;
              overflow: hidden !important;
            }
            th, td {
              border-color: var(--rl-border) !important;
              color: var(--rl-text) !important;
              padding: 8px 10px !important;
            }
            pre, code {
              background: var(--rl-panel2) !important;
              color: var(--rl-text) !important;
              border-radius: 8px !important;
            }
            #rl-back-dash {
              position: fixed !important;
              right: 16px !important;
              bottom: 18px !important;
              z-index: 2147483647 !important;
              background: var(--rl-accent) !important;
              color: var(--rl-btn-text) !important;
              border: 1px solid rgba(255,255,255,0.22) !important;
              border-radius: 999px !important;
              padding: 11px 18px !important;
              font-size: 14px !important;
              font-weight: 700 !important;
              box-shadow: 0 8px 24px rgba(0,0,0,0.32) !important;
            }
        """.trimIndent()
    }

    private fun isLocalHost(host: String): Boolean {
        if (host == "127.0.0.1" || host == "localhost") return true
        return isLanEspHost(host)
    }

    private fun isLanEspHost(host: String): Boolean {
        if (host.endsWith(".local")) return true
        if (host.startsWith("192.168.") || host.startsWith("10.")) return true
        if (host.startsWith("172.")) {
            val second = host.split(".").getOrNull(1)?.toIntOrNull() ?: return false
            if (second in 16..31) return true
        }
        return false
    }

    private fun normalizeHostKey(host: String): String =
        host.trim().lowercase().replace(Regex("[^a-z0-9._-]"), "_")

    private fun getCredsForHost(host: String): Pair<String, String> {
        val h = normalizeHostKey(host)
        if (h.isNotEmpty()) {
            val hostUser = prefs.getString("espUser_$h", null)
            val hostPass = prefs.getString("espPass_$h", null)
            if (!hostUser.isNullOrEmpty() || !hostPass.isNullOrEmpty()) {
                return Pair(hostUser.orEmpty(), hostPass.orEmpty())
            }
            val savedHub = normalizeHostKey(prefs.getString("espHubHost", "").orEmpty())
            if (savedHub.isNotEmpty() && savedHub != h) {
                return Pair("", "")
            }
        }
        return Pair(
            prefs.getString("espUser", "").orEmpty(),
            prefs.getString("espPass", "").orEmpty()
        )
    }

    private fun executeLanRequest(urlStr: String, method: String, formBody: String): String {
        val t0 = System.currentTimeMillis()
        val out = JSONObject()
        try {
            val u = URL(urlStr)
            val host = u.host.orEmpty().lowercase()
            if (!isLanEspHost(host)) {
                out.put("ok", false)
                out.put("error", "Not a LAN host")
                return out.toString()
            }
            val conn = (u.openConnection() as HttpURLConnection).apply {
                requestMethod = method.uppercase()
                connectTimeout = 2500
                readTimeout = 5000
                instanceFollowRedirects = true
                useCaches = false
                val (user, pass) = getCredsForHost(host)
                if (user.isNotEmpty() || pass.isNotEmpty()) {
                    val creds = "$user:$pass"
                    val b64 = Base64.encodeToString(creds.toByteArray(Charsets.UTF_8), Base64.NO_WRAP)
                    setRequestProperty("Authorization", "Basic $b64")
                }
                if (requestMethod == "POST") {
                    doOutput = true
                    setRequestProperty("Content-Type", "application/x-www-form-urlencoded; charset=utf-8")
                }
            }
            if (conn.requestMethod == "POST") {
                conn.outputStream.use { os ->
                    os.write(formBody.toByteArray(Charsets.UTF_8))
                    os.flush()
                }
            }
            val code = conn.responseCode
            val stream = if (code in 200..399) conn.inputStream else conn.errorStream
            val body = stream?.bufferedReader()?.use { it.readText() } ?: ""
            conn.disconnect()
            out.put("ok", code in 200..299)
            out.put("status", code)
            out.put("ms", System.currentTimeMillis() - t0)
            out.put("body", body.take(2000))
        } catch (e: Exception) {
            out.put("ok", false)
            out.put("status", 0)
            out.put("ms", System.currentTimeMillis() - t0)
            out.put("error", e.message ?: "LAN request failed")
        }
        return out.toString()
    }

    inner class AndroidBridge(private val ctx: Context) {

        @JavascriptInterface
        fun isApk(): Boolean = true

        // ---------- Persistent Native Key-Value Storage (survives restarts, port changes & OTA) ----------
        @JavascriptInterface
        fun getAllNativeKv(): String {
            val obj = JSONObject()
            try {
                for ((k, v) in webKvPrefs.all) {
                    if (v is String) obj.put(k, v)
                }
            } catch (_: Exception) {
            }
            return obj.toString()
        }

        @JavascriptInterface
        fun setNativeKv(key: String, value: String) {
            if (key.isBlank()) return
            webKvPrefs.edit().putString(key, value).apply()
            if (key == "roomlogger_fb-host" || key == "rl_fb_auth_secret") {
                val host = if (key == "roomlogger_fb-host") value else null
                val auth = if (key == "rl_fb_auth_secret") value else null
                WidgetDataManager.saveConfigOnly(ctx.applicationContext, host, auth)
                // Trigger a background widget sync so widgets immediately reflect the new host/key
                bgExecutor.execute {
                    try {
                        WidgetDataManager.fetchFromFirebaseSync(ctx.applicationContext)
                        WidgetDataManager.renderAllWidgets(ctx.applicationContext, refreshing = false)
                    } catch (_: Exception) {
                    }
                }
            }
        }

        @JavascriptInterface
        fun removeNativeKv(key: String) {
            if (key.isBlank()) return
            webKvPrefs.edit().remove(key).apply()
            if (key == "roomlogger_fb-host") {
                WidgetDataManager.saveConfigOnly(ctx.applicationContext, "", null)
            } else if (key == "rl_fb_auth_secret") {
                WidgetDataManager.saveConfigOnly(ctx.applicationContext, null, "")
            }
        }

        // ---------- GitHub Web OTA Self-Updater ----------
        @JavascriptInterface
        fun getOtaInfo(): String = WebOtaManager.getInfoJson(ctx.applicationContext)

        @JavascriptInterface
        fun checkOtaUpdate(force: Boolean) {
            runOtaCheck(force = force, silent = false)
        }

        @JavascriptInterface
        fun getEspPrefs(): String {
            val obj = JSONObject().apply {
                put("user", prefs.getString("espUser", "") ?: "")
                put("hasPass", !prefs.getString("espPass", "").isNullOrEmpty())
                put("lanDirect", prefs.getBoolean("lanDirect", true))
                put("theme", prefs.getString("theme", "kinetic") ?: "kinetic")
                put("hubHost", prefs.getString("espHubHost", "") ?: "")
            }
            return obj.toString()
        }

        @JavascriptInterface
        fun saveEspPrefs(user: String, pass: String, lanDirect: Boolean) {
            val ed = prefs.edit()
            ed.putString("espUser", user.trim())
            if (pass.isNotEmpty()) {
                ed.putString("espPass", pass)
            }
            ed.putBoolean("lanDirect", lanDirect)
            ed.apply()
            authAttempts.clear()
        }

        @JavascriptInterface
        fun setHubHost(host: String) {
            val h = normalizeHostKey(host)
            if (h.isNotEmpty()) {
                prefs.edit().putString("espHubHost", h).apply()
            }
        }

        @JavascriptInterface
        fun saveEspPrefsForHost(host: String, user: String, pass: String) {
            val h = normalizeHostKey(host)
            if (h.isEmpty()) return
            val ed = prefs.edit()
            ed.putString("espUser_$h", user.trim())
            if (pass.isNotEmpty()) {
                ed.putString("espPass_$h", pass)
            }
            ed.apply()
            authAttempts.remove(h)
        }

        @JavascriptInterface
        fun clearEspPass() {
            val ed = prefs.edit()
            ed.remove("espPass")
            prefs.all.keys.filter { it.startsWith("espPass_") }.forEach { ed.remove(it) }
            ed.apply()
            authAttempts.clear()
        }

        @JavascriptInterface
        fun syncWidgetConfig(fbHost: String, fbAuth: String, snapshotJson: String) {
            try {
                WidgetDataManager.saveFromWeb(ctx.applicationContext, fbHost, fbAuth, snapshotJson)
            } catch (_: Exception) {
            }
        }

        @JavascriptInterface
        fun setTheme(theme: String) {
            val t = theme.trim().lowercase().ifEmpty { "kinetic" }
            prefs.edit().putString("theme", t).apply()
            applyNativeThemeColors(t)
        }

        @JavascriptInterface
        fun openEspPage(url: String) {
            val clean = url.trim()
            if (clean.startsWith("http://") || clean.startsWith("https://")) {
                runOnUiThread {
                    webView.loadUrl(clean)
                }
            }
        }

        @JavascriptInterface
        fun goHome() {
            runOnUiThread {
                if (homeUrl.isNotEmpty()) {
                    webView.loadUrl(homeUrl)
                }
            }
        }

        @JavascriptInterface
        fun lanRequest(urlStr: String, method: String, formBody: String): String {
            return executeLanRequest(urlStr, method, formBody)
        }

        @JavascriptInterface
        fun lanRequestAsync(reqId: String, urlStr: String, method: String, formBody: String) {
            lanExecutor.execute {
                val json = executeLanRequest(urlStr, method, formBody)
                val js = "window.__androidLanResolve && window.__androidLanResolve(${JSONObject.quote(reqId)}, ${JSONObject.quote(json)});"
                webView.post {
                    try {
                        webView.evaluateJavascript(js, null)
                    } catch (_: Exception) {
                    }
                }
            }
        }

        @JavascriptInterface
        fun notifyDownloadError(filename: String, reason: String) {
            val safeName = filename.ifBlank { "file" }
            val msg = "Download failed ($safeName): $reason"
            showDownloadNotification("Download failed", msg, null, null)
            runOnUiThread {
                Toast.makeText(ctx, msg, Toast.LENGTH_LONG).show()
                try {
                    webView.evaluateJavascript(
                        "window.__onApkDownloadDone && window.__onApkDownloadDone(false, ${JSONObject.quote(safeName)}, ${JSONObject.quote(msg)});",
                        null
                    )
                } catch (_: Exception) {
                }
            }
        }

        @JavascriptInterface
        fun saveBase64File(filename: String, mimeType: String, base64Data: String) {
            val safeName = filename.replace(Regex("[^a-zA-Z0-9._-]"), "_")
                .ifBlank { "room-logger-export.json" }
            val safeMime = mimeType.ifBlank { "application/octet-stream" }
            try {
                val bytes = Base64.decode(base64Data, Base64.DEFAULT)
                var savedUri: Uri? = null

                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                    val values = ContentValues().apply {
                        put(MediaStore.Downloads.DISPLAY_NAME, safeName)
                        put(MediaStore.Downloads.MIME_TYPE, safeMime)
                        put(MediaStore.Downloads.IS_PENDING, 1)
                    }
                    val resolver = ctx.contentResolver
                    val uri = resolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values)
                        ?: throw IllegalStateException("MediaStore insert failed")
                    resolver.openOutputStream(uri)?.use { it.write(bytes) }
                    values.clear()
                    values.put(MediaStore.Downloads.IS_PENDING, 0)
                    resolver.update(uri, values, null, null)
                    savedUri = uri
                } else {
                    @Suppress("DEPRECATION")
                    val dir = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS)
                    dir.mkdirs()
                    val outFile = File(dir, safeName)
                    FileOutputStream(outFile).use { it.write(bytes) }
                }

                val sizeStr = formatBytes(bytes.size.toLong())
                val msg = "Saved to Downloads/$safeName ($sizeStr)"
                showDownloadNotification("Download complete", msg, savedUri, safeMime)
                runOnUiThread {
                    Toast.makeText(ctx, msg, Toast.LENGTH_LONG).show()
                    try {
                        webView.evaluateJavascript(
                            "window.__onApkDownloadDone && window.__onApkDownloadDone(true, ${JSONObject.quote(safeName)}, ${JSONObject.quote(msg)});",
                            null
                        )
                    } catch (_: Exception) {
                    }
                }
            } catch (e: Exception) {
                val errMsg = "Download failed ($safeName): ${e.message ?: "unknown error"}"
                showDownloadNotification("Download failed", errMsg, null, null)
                runOnUiThread {
                    Toast.makeText(ctx, errMsg, Toast.LENGTH_LONG).show()
                    try {
                        webView.evaluateJavascript(
                            "window.__onApkDownloadDone && window.__onApkDownloadDone(false, ${JSONObject.quote(safeName)}, ${JSONObject.quote(errMsg)});",
                            null
                        )
                    } catch (_: Exception) {
                    }
                }
            }
        }
    }
}
