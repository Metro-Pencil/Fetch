package com.roomlogger.app

import android.annotation.SuppressLint
import android.app.Activity
import android.app.DownloadManager
import android.content.ContentValues
import android.content.Context
import android.content.Intent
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
import androidx.core.view.WindowInsetsControllerCompat
import org.json.JSONObject
import java.io.File
import java.io.FileOutputStream
import java.net.HttpURLConnection
import java.net.URL
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.Executors

class MainActivity : AppCompatActivity() {

    private lateinit var webView: WebView
    private var assetServer: LocalAssetServer? = null
    private var filePathCallback: ValueCallback<Array<Uri>>? = null
    private var homeUrl: String = ""
    private val authAttempts = ConcurrentHashMap<String, Int>()
    private val lanExecutor = Executors.newCachedThreadPool()

    private val prefs by lazy {
        getSharedPreferences("room_logger_apk", Context.MODE_PRIVATE)
    }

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

    @SuppressLint("SetJavaScriptEnabled")
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        assetServer = LocalAssetServer(assets).also { it.start() }
        homeUrl = "http://127.0.0.1:${assetServer!!.port}/index.html"

        webView = WebView(this)
        applyNativeThemeColors(prefs.getString("theme", "atelier") ?: "atelier")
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

                // Always inject blob download hook
                val blobJs = """
                    (function() {
                      if (window.__rlAndroidHooked) return;
                      window.__rlAndroidHooked = true;
                      window.__rlDownloadBlob = function(blobUrl, filename, mime) {
                        fetch(blobUrl).then(function(r) { return r.blob(); }).then(function(b) {
                          var reader = new FileReader();
                          reader.onloadend = function() {
                            var res = reader.result || '';
                            var b64 = res.indexOf(',') >= 0 ? res.split(',')[1] : res;
                            AndroidBridge.saveBase64File(filename || 'room-logger-export.json', mime || b.type || 'application/octet-stream', b64);
                          };
                          reader.readAsDataURL(b);
                        }).catch(function(e) { console.error('Blob download failed', e); });
                      };
                      document.addEventListener('click', function(ev) {
                        var a = ev.target && ev.target.closest ? ev.target.closest('a[download]') : null;
                        if (!a) return;
                        var href = a.getAttribute('href') || '';
                        if (href.indexOf('blob:') === 0) {
                          ev.preventDefault();
                          window.__rlDownloadBlob(href, a.getAttribute('download') || 'export.json', '');
                        }
                      }, true);
                    })();
                """.trimIndent()
                view?.evaluateJavascript(blobJs, null)

                // Inject custom Room Logger dashboard CSS + floating Back button on LAN ESP32 / C3 pages
                if (isLanEspHost(host)) {
                    val activeTheme = prefs.getString("theme", "atelier") ?: "atelier"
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
            if (url.startsWith("blob:")) {
                val safeName = URLUtil.guessFileName(url, contentDisposition, mimeType)
                    .replace("'", "")
                val safeMime = (mimeType ?: "application/octet-stream").replace("'", "")
                webView.evaluateJavascript(
                    "window.__rlDownloadBlob && window.__rlDownloadBlob('$url','$safeName','$safeMime');",
                    null
                )
            } else {
                try {
                    val filename = URLUtil.guessFileName(url, contentDisposition, mimeType)
                    val req = DownloadManager.Request(Uri.parse(url)).apply {
                        setMimeType(mimeType)
                        addRequestHeader("User-Agent", userAgent)
                        setTitle(filename)
                        setNotificationVisibility(DownloadManager.Request.VISIBILITY_VISIBLE_NOTIFY_COMPLETED)
                        setDestinationInExternalPublicDir(Environment.DIRECTORY_DOWNLOADS, filename)
                    }
                    val dm = getSystemService(Context.DOWNLOAD_SERVICE) as DownloadManager
                    dm.enqueue(req)
                    Toast.makeText(this, "Downloading $filename", Toast.LENGTH_SHORT).show()
                } catch (_: Exception) {
                    Toast.makeText(this, "Could not start download", Toast.LENGTH_SHORT).show()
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

        if (savedInstanceState != null) {
            webView.restoreState(savedInstanceState)
        } else {
            webView.loadUrl(homeUrl)
        }
    }

    override fun onSaveInstanceState(outState: Bundle) {
        super.onSaveInstanceState(outState)
        webView.saveState(outState)
    }

    override fun onDestroy() {
        lanExecutor.shutdownNow()
        webView.destroy()
        assetServer?.stop()
        super.onDestroy()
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
                // Do not send Hub credentials blindly to a different LAN host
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

        @JavascriptInterface
        fun getEspPrefs(): String {
            val obj = JSONObject().apply {
                put("user", prefs.getString("espUser", "") ?: "")
                put("hasPass", !prefs.getString("espPass", "").isNullOrEmpty())
                put("lanDirect", prefs.getBoolean("lanDirect", true))
                put("theme", prefs.getString("theme", "atelier") ?: "atelier")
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
            val t = theme.trim().lowercase().ifEmpty { "atelier" }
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
        fun saveBase64File(filename: String, mimeType: String, base64Data: String) {
            try {
                val safeName = filename.replace(Regex("[^a-zA-Z0-9._-]"), "_")
                    .ifBlank { "room-logger-export.json" }
                val bytes = Base64.decode(base64Data, Base64.DEFAULT)

                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                    val values = ContentValues().apply {
                        put(MediaStore.Downloads.DISPLAY_NAME, safeName)
                        put(MediaStore.Downloads.MIME_TYPE, mimeType.ifBlank { "application/octet-stream" })
                        put(MediaStore.Downloads.IS_PENDING, 1)
                    }
                    val resolver = ctx.contentResolver
                    val uri = resolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values)
                        ?: throw IllegalStateException("MediaStore insert failed")
                    resolver.openOutputStream(uri)?.use { it.write(bytes) }
                    values.clear()
                    values.put(MediaStore.Downloads.IS_PENDING, 0)
                    resolver.update(uri, values, null, null)
                } else {
                    @Suppress("DEPRECATION")
                    val dir = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS)
                    dir.mkdirs()
                    FileOutputStream(File(dir, safeName)).use { it.write(bytes) }
                }

                runOnUiThread {
                    Toast.makeText(ctx, "Saved to Downloads/$safeName", Toast.LENGTH_LONG).show()
                }
            } catch (e: Exception) {
                runOnUiThread {
                    Toast.makeText(ctx, "Save failed: ${e.message}", Toast.LENGTH_LONG).show()
                }
            }
        }
    }
}
