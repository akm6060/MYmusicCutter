package com.arvind.audiostudio

import android.Manifest
import android.app.Activity
import android.content.Intent
import android.content.pm.ApplicationInfo
import android.content.pm.PackageManager
import android.graphics.Color
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.SystemClock
import android.provider.OpenableColumns
import android.view.ViewGroup
import android.view.WindowInsets
import android.webkit.WebResourceRequest
import android.webkit.WebResourceResponse
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.FrameLayout
import android.widget.Toast
import androidx.media3.common.util.UnstableApi
import org.json.JSONArray
import org.json.JSONObject

@UnstableApi
class MainActivity : Activity() {
    private lateinit var webView: WebView
    private lateinit var player: Player
    private val pickCode = 4110
    private val mediaPermCode = 4112
    private val readPermCode = 4109
    private var pageReady = false
    private var pending: String? = null
    private var pendingIntent: Intent? = null
    private var lastBackAt = 0L

    /** The screen needs Android System WebView 84 or newer; old Android 6/7 phones get an offer to update it. */
    private fun checkWebViewVersion() {
        val major = try {
            Regex("Chrome/(\\d+)").find(android.webkit.WebSettings.getDefaultUserAgent(this))?.groupValues?.get(1)?.toInt() ?: 999
        } catch (_: Exception) { 999 }
        if (major >= 84) return
        try {
            android.app.AlertDialog.Builder(this)
                .setTitle("Update needed")
                .setMessage("Audio Studio needs a newer \"Android System WebView\" (this phone has version $major, 84 or newer is needed). It is a free update from the Play Store.")
                .setPositiveButton("Update") { _, _ ->
                    val id = "com.google.android.webview"
                    try { startActivity(Intent(Intent.ACTION_VIEW, Uri.parse("market://details?id=$id"))) }
                    catch (_: Exception) { try { startActivity(Intent(Intent.ACTION_VIEW, Uri.parse("https://play.google.com/store/apps/details?id=$id"))) } catch (_: Exception) {} }
                }
                .setNegativeButton("Later", null)
                .show()
        } catch (_: Exception) {}
    }

    /** Colour theme: status bar, navigation bar and window behind the page take the theme's ground colour. */
    fun applyBars(c: Int, light: Boolean) {
        try {
            window.statusBarColor = c
            window.navigationBarColor = c
            webView.setBackgroundColor(c)
            window.decorView.setBackgroundColor(c)
            if (Build.VERSION.SDK_INT >= 30) {
                val f = android.view.WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS or android.view.WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS
                window.insetsController?.setSystemBarsAppearance(if (light) f else 0, f)
            } else {
                var v = 0
                if (light) { v = v or android.view.View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR; if (Build.VERSION.SDK_INT >= 26) v = v or android.view.View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR }
                @Suppress("DEPRECATION")
                window.decorView.systemUiVisibility = v
            }
        } catch (_: Exception) {}
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.statusBarColor = Color.rgb(11, 10, 24)
        window.navigationBarColor = Color.rgb(11, 10, 24)
        window.decorView.postDelayed({ checkWebViewVersion() }, 1200)

        webView = WebView(this)
        webView.layoutParams = FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT)
        webView.setBackgroundColor(Color.rgb(11, 10, 24))
        webView.settings.javaScriptEnabled = true
        webView.settings.domStorageEnabled = true
        webView.settings.allowFileAccess = false
        webView.isLongClickable = false
        webView.setOnLongClickListener { true }
        webView.isHapticFeedbackEnabled = false
        WebView.setWebContentsDebuggingEnabled((applicationInfo.flags and ApplicationInfo.FLAG_DEBUGGABLE) != 0)

        player = Player(this, webView)
        PlaybackService.control = object : PlaybackService.Control {
            override fun toggle() { runOnUiThread { player.toggle() } }
            override fun close() { runOnUiThread { player.pauseNow(); js("window.__asPaused&&window.__asPaused()") } }
            override fun exit() {
                runOnUiThread {
                    player.pauseNow()
                    js("window.__asPaused&&window.__asPaused()")
                    window.decorView.postDelayed({
                        PlaybackService.releaseSession()
                        try { finishAndRemoveTask() } catch (_: Exception) { finish() }
                    }, 400)
                }
            }
            override fun skip(dir: Int) { runOnUiThread { js("window.__asSkip&&window.__asSkip($dir)") } }
        }
        webView.addJavascriptInterface(player, "AS")
        webView.addJavascriptInterface(FileBrowser(this, webView), "MYmusicFiles")

        val root = FrameLayout(this)
        root.setBackgroundColor(Color.rgb(11, 10, 24))
        root.addView(webView)
        if (Build.VERSION.SDK_INT >= 30) {
            root.setOnApplyWindowInsetsListener { v, insets ->
                val b = insets.getInsets(WindowInsets.Type.systemBars() or WindowInsets.Type.displayCutout())
                v.setPadding(b.left, b.top, b.right, b.bottom)
                insets
            }
        }
        webView.webViewClient = object : WebViewClient() {
            override fun shouldInterceptRequest(view: WebView?, request: WebResourceRequest?): WebResourceResponse? {
                val url = request?.url ?: return null
                if (url.host != "appassets.androidplatform.net") return null
                val path = url.path ?: ""
                if (!path.startsWith("/assets/")) return null
                val name = path.removePrefix("/assets/")
                return try {
                    val mime = when (name.substringAfterLast('.', "").lowercase()) {
                        "html" -> "text/html"; "js" -> "application/javascript"; "css" -> "text/css"; "svg" -> "image/svg+xml"
                        else -> "application/octet-stream"
                    }
                    WebResourceResponse(mime, "utf-8", assets.open(name))
                } catch (_: Exception) { null }
            }
            override fun onPageFinished(view: WebView?, url: String?) {
                super.onPageFinished(view, url)
                pageReady = true
                pending?.let { deliver(it) }; pending = null
            }
            override fun shouldOverrideUrlLoading(view: WebView?, request: WebResourceRequest?): Boolean =
                !(request?.url?.toString() ?: "").startsWith("https://appassets.androidplatform.net/")
        }
        setContentView(root)
        webView.loadUrl("https://appassets.androidplatform.net/assets/index.html")
        handleIncoming(intent)
    }

    private fun js(s: String) { if (pageReady) try { webView.evaluateJavascript(s, null) } catch (_: Exception) {} }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        handleIncoming(intent)
    }

    /** "Open with" (VIEW) or "Share" (SEND / SEND_MULTIPLE): the songs go into the playlist and the first one plays. */
    private fun handleIncoming(intent: Intent?) {
        if (intent == null || intent.action == Intent.ACTION_MAIN) return
        val uris = ArrayList<Uri>()
        when (intent.action) {
            Intent.ACTION_VIEW -> intent.data?.let { uris.add(it) }
            Intent.ACTION_SEND -> streamExtra(intent)?.let { uris.add(it) }
            Intent.ACTION_SEND_MULTIPLE -> streamListExtra(intent)?.let { uris.addAll(it) }
        }
        if (uris.isEmpty()) intent.clipData?.let { c -> for (i in 0 until c.itemCount) c.getItemAt(i).uri?.let { uris.add(it) } }
        if (uris.isNotEmpty()) deliverUris(uris.distinct(), intent, true)
    }

    private fun nameOf(u: Uri): String {
        if (u.scheme == "file") return u.lastPathSegment ?: "Song"
        try {
            contentResolver.query(u, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
                if (c.moveToFirst()) { val s = c.getString(0); if (!s.isNullOrBlank()) return s }
            }
        } catch (_: Exception) {}
        return Uri.decode(u.lastPathSegment ?: "Song").substringAfterLast('/')
    }

    private fun deliverUris(list: List<Uri>, intent: Intent?, play: Boolean) {
        if (list.any { it.scheme == "file" } && !hasMediaPermission()) {
            pendingIntent = intent ?: Intent(Intent.ACTION_SEND_MULTIPLE).putParcelableArrayListExtra(Intent.EXTRA_STREAM, ArrayList(list))
            requestPermissions(mediaPermissions(), readPermCode)
            return
        }
        Thread {
            val arr = JSONArray()
            for (u in list) {
                val p = if (u.scheme == "file") u.path ?: u.toString() else u.toString()
                arr.put(JSONObject().put("path", p).put("name", nameOf(u)))
            }
            val json = JSONObject().put("files", arr).put("play", play).toString()
            runOnUiThread { if (pageReady) deliver(json) else pending = json }
        }.start()
    }

    private fun deliver(json: String) { webView.evaluateJavascript("window.__asAdd&&window.__asAdd($json)", null) }

    /** "+ Files": Android's own picker (also reaches Drive, SD card and USB drives). */
    fun pickAudio() {
        try {
            val i = Intent(Intent.ACTION_OPEN_DOCUMENT)
                .addCategory(Intent.CATEGORY_OPENABLE)
                .setType("audio/*")
                .putExtra(Intent.EXTRA_MIME_TYPES, arrayOf("audio/*", "application/ogg", "application/x-flac", "video/webm", "audio/webm", "audio/opus", "application/octet-stream"))
                .putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true)
            @Suppress("DEPRECATION")
            startActivityForResult(i, pickCode)
        } catch (_: Exception) {
            Toast.makeText(this, "No file picker found", Toast.LENGTH_LONG).show()
        }
    }

    @Deprecated("Deprecated in Android")
    @Suppress("DEPRECATION")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode != pickCode || resultCode != RESULT_OK || data == null) return
        val clip = data.clipData
        val picked = if (clip != null && clip.itemCount > 0) (0 until clip.itemCount).mapNotNull { clip.getItemAt(it).uri } else listOfNotNull(data.data)
        // kept readable after a restart, so the playlist still plays tomorrow
        for (u in picked) try { contentResolver.takePersistableUriPermission(u, Intent.FLAG_GRANT_READ_URI_PERMISSION) } catch (_: Exception) {}
        if (picked.isNotEmpty()) deliverUris(picked.distinct(), null, false)
    }

    private fun mediaPermissions(): Array<String> =
        if (Build.VERSION.SDK_INT >= 33) arrayOf("android.permission.READ_MEDIA_AUDIO", "android.permission.READ_MEDIA_VIDEO")
        else arrayOf(Manifest.permission.READ_EXTERNAL_STORAGE)

    // songs need the sound permission; the video one only adds WebM files (Android files them as video)
    fun hasMediaPermission(): Boolean = checkSelfPermission(mediaPermissions()[0]) == PackageManager.PERMISSION_GRANTED

    fun requestMediaPermission() {
        val missing = mediaPermissions().filter { checkSelfPermission(it) != PackageManager.PERMISSION_GRANTED }
        if (missing.isEmpty()) { tellPermission(true); return }
        requestPermissions(missing.toTypedArray(), mediaPermCode)
    }

    private fun tellPermission(granted: Boolean) { js("window.__fmPermission&&window.__fmPermission($granted)") }

    fun askNotificationsOnce() {
        if (Build.VERSION.SDK_INT < 33) return
        val prefs = getSharedPreferences("as", MODE_PRIVATE)
        if (prefs.getBoolean("notifAsked", false)) return
        if (checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) == PackageManager.PERMISSION_GRANTED) return
        prefs.edit().putBoolean("notifAsked", true).apply()
        runOnUiThread { try { requestPermissions(arrayOf(Manifest.permission.POST_NOTIFICATIONS), 7301) } catch (_: Exception) {} }
    }

    override fun onRequestPermissionsResult(requestCode: Int, permissions: Array<out String>, grantResults: IntArray) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        val ok = grantResults.isNotEmpty() && grantResults.all { it == PackageManager.PERMISSION_GRANTED }
        if (requestCode == mediaPermCode) { tellPermission(hasMediaPermission()); return }
        if (requestCode == readPermCode) {
            val w = pendingIntent; pendingIntent = null
            if (w != null && ok) handleIncoming(w)
            else if (w != null) Toast.makeText(this, "Storage permission is needed to open this file", Toast.LENGTH_LONG).show()
        }
    }

    @Suppress("DEPRECATION")
    private fun streamExtra(intent: Intent): Uri? =
        if (Build.VERSION.SDK_INT >= 33) intent.getParcelableExtra(Intent.EXTRA_STREAM, Uri::class.java)
        else intent.getParcelableExtra<Uri>(Intent.EXTRA_STREAM)

    @Suppress("DEPRECATION")
    private fun streamListExtra(intent: Intent): List<Uri>? =
        if (Build.VERSION.SDK_INT >= 33) intent.getParcelableArrayListExtra(Intent.EXTRA_STREAM, Uri::class.java)
        else intent.getParcelableArrayListExtra<Uri>(Intent.EXTRA_STREAM)

    // Back closes an open panel first; on the main screen, twice within 2 s stops and closes
    @Suppress("DEPRECATION")
    @Deprecated("Deprecated in Android")
    override fun onBackPressed() {
        webView.evaluateJavascript("(window.__asBack&&window.__asBack())?'1':'0'") { r ->
            if (r == "\"1\"") return@evaluateJavascript
            val now = SystemClock.elapsedRealtime()
            if (now - lastBackAt < 2000) { player.pauseNow(); js("window.__asPaused&&window.__asPaused()"); finish() }
            else { lastBackAt = now; Toast.makeText(this, "Go back again to exit", Toast.LENGTH_SHORT).show() }
        }
    }

    override fun onDestroy() {
        PlaybackService.control = null
        PlaybackService.stop(this)
        if (::player.isInitialized) player.release()
        if (::webView.isInitialized) {
            (webView.parent as? ViewGroup)?.removeView(webView)
            webView.stopLoading(); webView.destroy()
        }
        super.onDestroy()
    }
}
