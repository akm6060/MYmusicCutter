package com.arvind.audiostudio

import android.content.Context
import android.media.AudioManager
import android.media.MediaCodec
import android.media.MediaExtractor
import android.media.MediaFormat
import android.net.Uri
import android.os.Handler
import android.os.Looper
import android.webkit.JavascriptInterface
import android.webkit.WebView
import androidx.media3.common.AudioAttributes
import androidx.media3.common.C
import androidx.media3.common.MediaItem
import androidx.media3.common.PlaybackException
import androidx.media3.common.Player as MPlayer
import androidx.media3.common.audio.AudioProcessor
import androidx.media3.common.util.UnstableApi
import androidx.media3.datasource.DefaultDataSource
import androidx.media3.exoplayer.ExoPlayer
import androidx.media3.exoplayer.Renderer
import androidx.media3.exoplayer.RenderersFactory
import androidx.media3.exoplayer.audio.DefaultAudioSink
import androidx.media3.exoplayer.audio.MediaCodecAudioRenderer
import androidx.media3.exoplayer.mediacodec.MediaCodecSelector
import androidx.media3.exoplayer.source.ProgressiveMediaSource
import androidx.media3.extractor.DefaultExtractorsFactory
import com.mymusic.cutter.FxAudioProcessor
import com.mymusic.cutter.FxNative
import org.json.JSONObject
import kotlin.math.log10
import kotlin.math.max

/**
 * Audio Studio's player (window.AS): sound only. Every decoded block goes through the C++ sound
 * engine (equalizer, studio effects, surround, limiter) inside the player's own audio path.
 */
@UnstableApi
class Player(private val activity: MainActivity, private val webView: WebView) {
    private val main = Handler(Looper.getMainLooper())
    private val fx = FxAudioProcessor()
    val player: ExoPlayer
    private var released = false
    private var title = "Audio Studio"

    private fun send(type: String, data: JSONObject = JSONObject()) {
        if (released) return
        val js = "window.__as&&window.__as(${JSONObject.quote(type)},$data)"
        main.post { if (!released) webView.evaluateJavascript(js, null) }
    }

    private fun dur(): Double { val d = player.duration; return if (d == C.TIME_UNSET || d < 0) 0.0 else d / 1000.0 }

    private val ticker = object : Runnable {
        override fun run() {
            if (released) return
            val pos = max(0L, player.currentPosition)
            // A-B repeat is kept here, close to the sound, so the jump back is exact
            if (loopB > loopA && pos >= loopB && player.isPlaying) player.seekTo(loopA)
            send("pos", JSONObject().put("t", pos / 1000.0).put("d", dur()))
            if (player.isPlaying) main.postDelayed(this, if (loopB > loopA) 40L else 250L)
        }
    }

    private val listener = object : MPlayer.Listener {
        override fun onIsPlayingChanged(isPlaying: Boolean) {
            send("state", JSONObject().put("playing", isPlaying))
            PlaybackService.update(activity, title, isPlaying)
            main.removeCallbacks(ticker); main.post(ticker)
        }
        override fun onPlaybackStateChanged(state: Int) {
            when (state) {
                MPlayer.STATE_READY -> send("ready", JSONObject().put("d", dur()))
                MPlayer.STATE_ENDED -> send("ended")
                else -> {}
            }
        }
        override fun onPlayerError(error: PlaybackException) {
            val msg = when (error.errorCode) {
                PlaybackException.ERROR_CODE_IO_FILE_NOT_FOUND, PlaybackException.ERROR_CODE_IO_NO_PERMISSION ->
                    "The file could not be opened (moved, deleted or no permission)"
                PlaybackException.ERROR_CODE_PARSING_CONTAINER_MALFORMED, PlaybackException.ERROR_CODE_PARSING_CONTAINER_UNSUPPORTED,
                PlaybackException.ERROR_CODE_DECODING_FORMAT_UNSUPPORTED -> "This file type cannot be played"
                else -> "Cannot play this file (" + error.errorCodeName + ")"
            }
            send("error", JSONObject().put("message", msg))
        }
    }

    init {
        // sound renderer only (no picture parts): keeps the app small
        val renderers = RenderersFactory { handler, _, audioListener, _, _ ->
            arrayOf<Renderer>(MediaCodecAudioRenderer(activity, MediaCodecSelector.DEFAULT, true, handler, audioListener,
                DefaultAudioSink.Builder(activity).setAudioProcessors(arrayOf<AudioProcessor>(fx)).build()))
        }
        // raw .aac (ADTS) and some MP3s have no index: estimate their length so they can be sought
        val extractors = DefaultExtractorsFactory()
            .setConstantBitrateSeekingEnabled(true)
            .setConstantBitrateSeekingAlwaysEnabled(true)
        player = ExoPlayer.Builder(activity, renderers, ProgressiveMediaSource.Factory(DefaultDataSource.Factory(activity), extractors)).build()
        player.setAudioAttributes(AudioAttributes.Builder().setUsage(C.USAGE_MEDIA).setContentType(C.AUDIO_CONTENT_TYPE_MUSIC).build(), true)
        player.setHandleAudioBecomingNoisy(true)
        player.setWakeMode(C.WAKE_MODE_LOCAL)
        player.addListener(listener)
    }

    private fun uriOf(s: String): Uri? = try {
        val u = Uri.parse(s); if (u.scheme == null) Uri.fromFile(java.io.File(s)) else u
    } catch (_: Exception) { null }

    // ------------------------------------------------------------------ playback

    @JavascriptInterface
    fun setBars(bg: String, light: Boolean) {
        val c = try { android.graphics.Color.parseColor(bg) } catch (_: Exception) { return }
        main.post { activity.applyBars(c, light) }
    }

    @JavascriptInterface
    fun load(uri: String, name: String, startMs: Double, autoplay: Boolean) {
        val u = uriOf(uri)
        main.post {
            if (u == null) { send("error", JSONObject().put("message", "The file could not be found")); return@post }
            title = name.ifBlank { "Audio Studio" }
            loopA = 0L; loopB = 0L
            player.setWakeMode(if (u.scheme == "http" || u.scheme == "https") C.WAKE_MODE_NETWORK else C.WAKE_MODE_LOCAL)
            player.setMediaItem(MediaItem.fromUri(u), max(0.0, startMs).toLong())
            player.playWhenReady = autoplay
            player.prepare()
            PlaybackService.update(activity, title, autoplay)
            if (autoplay) activity.askNotificationsOnce()
        }
    }

    @JavascriptInterface
    fun play() { main.post {
        if (player.playbackState == MPlayer.STATE_ENDED) player.seekTo(0)
        if (player.playbackState == MPlayer.STATE_IDLE) player.prepare()
        player.playWhenReady = true } }

    @JavascriptInterface
    fun pause() { main.post { player.playWhenReady = false } }

    fun toggle() { main.post { if (player.playWhenReady) player.playWhenReady = false else play() } }
    fun pauseNow() { player.playWhenReady = false }

    @JavascriptInterface
    fun seek(ms: Double) { main.post { player.seekTo(max(0.0, ms).toLong()); main.post(ticker) } }

    @Volatile private var loopA = 0L
    @Volatile private var loopB = 0L

    /** A-B repeat in milliseconds; b <= a switches it off. */
    @JavascriptInterface
    fun setLoop(a: Double, b: Double) { main.post { loopA = max(0.0, a).toLong(); loopB = max(0.0, b).toLong(); main.removeCallbacks(ticker); main.post(ticker) } }

    @JavascriptInterface
    fun stop() { main.post { player.stop(); player.clearMediaItems(); PlaybackService.update(activity, title, false) } }

    @JavascriptInterface
    fun isPlaying(): Boolean = try { java.util.concurrent.FutureTask { player.isPlaying }.also { main.post(it) }.get(1, java.util.concurrent.TimeUnit.SECONDS) } catch (_: Exception) { false }

    // ------------------------------------------------------------------ sound (same settings as Ak Media Center)

    @JavascriptInterface
    fun setSound(json: String) {
        val o = try { JSONObject(json) } catch (_: Exception) { return }
        val p = FloatArray(76)
        val bands = o.optJSONArray("bands")
        for (i in 0 until 8) p[i] = (bands?.optDouble(i, 0.0) ?: 0.0).toFloat()
        val keys = arrayOf("bass", "clarity", "virtual", "hiss", "click", "hum", "rumble", "tube")
        for (i in keys.indices) p[8 + i] = o.optDouble(keys[i], 0.0).toFloat()
        p[16] = o.optDouble("warmth", 50.0).toFloat()
        p[17] = o.optDouble("dialog", 0.0).toFloat()
        p[18] = o.optDouble("width", 100.0).toFloat()
        p[19] = o.optDouble("bassx", 0.0).toFloat()
        p[20] = o.optDouble("level", 0.0).toFloat()
        p[21] = if (o.optBoolean("limiter", true)) 1f else 0f
        p[22] = if (o.optBoolean("neutral", true)) 1f else 0f
        p[23] = o.optDouble("tapenr", 0.0).toFloat()
        p[24] = o.optDouble("bdec", 0.0).toFloat()
        p[25] = o.optDouble("bbe", 0.0).toFloat()
        p[26] = 0f
        p[27] = o.optDouble("hfr", 0.0).toFloat()
        p[28] = o.optDouble("mach3", 0.0).toFloat()
        p[29] = o.optDouble("vmGain", 0.0).toFloat().coerceIn(-15f, 12f)
        p[30] = o.optDouble("xfeed", 0.0).toFloat()
        p[31] = o.optDouble("exciter", 0.0).toFloat()
        p[32] = o.optDouble("preamp", 0.0).toFloat().coerceIn(-20f, 20f)
        val mode = o.optInt("eqMode", 20)
        p[33] = (if (mode == 10 || mode == 20) mode else 8).toFloat()
        p[34] = o.optDouble("bassHz", 100.0).toFloat()
        p[56] = o.optDouble("bassLoHz", 30.0).toFloat().coerceIn(0f, 300f)
        p[55] = if (o.optBoolean("headroom", false)) 1f else 0f
        val xb = if (mode == 10) o.optJSONArray("b10") else if (mode == 20) o.optJSONArray("b20") else null
        if (xb != null) for (i in 0 until minOf(20, xb.length())) p[35 + i] = xb.optDouble(i, 0.0).toFloat().coerceIn(-20f, 20f)
        p[15] = 0f; p[16] = 50f
        p[57] = o.optDouble("loudB", 0.0).toFloat().coerceIn(0f, 12f)
        p[58] = o.optDouble("loudT", 0.0).toFloat().coerceIn(0f, 6f)
        p[59] = if (o.optBoolean("spk", false)) 1f else 0f
        p[60] = if (o.optBoolean("deess", false)) 1f else 0f
        p[61] = if (o.optBoolean("m2s", false)) 1f else 0f
        p[62] = if (o.optBoolean("tpeak", false)) 1f else 0f
        p[63] = o.optDouble("cvirt", 0.0).toFloat().coerceIn(0f, 100f)   // classic virtualizer
        p[64] = o.optDouble("cbass", 0.0).toFloat().coerceIn(0f, 100f)   // classic bass boost
        p[65] = o.optDouble("viva", 0.0).toFloat().coerceIn(0f, 100f)   // ViVA 3D
        p[66] = if (o.optBoolean("mega", false)) 1f else 0f   // Mega bass
        p[67] = o.optDouble("wowfix", 0.0).toFloat().coerceIn(0f, 100f)   // wow & flutter fix
        p[68] = o.optDouble("deswirl", 0.0).toFloat().coerceIn(0f, 100f)   // de-swirl
        p[69] = o.optDouble("trubass", 0.0).toFloat().coerceIn(0f, 100f)   // True bass
        // bass shape: centre Hz (35-160), overtones % (sent +1, 0 = default), width 1 narrow / 2 medium / 3 wide
        p[70] = o.optDouble("tbF", 80.0).toFloat().coerceIn(35f, 160f)
        p[71] = o.optDouble("tbH", 100.0).toFloat().coerceIn(0f, 100f) + 1f
        p[72] = o.optDouble("tbW", 2.0).toFloat().coerceIn(1f, 3f)
        p[73] = o.optDouble("m3F", 60.0).toFloat().coerceIn(35f, 160f)
        p[74] = o.optDouble("m3H", 0.0).toFloat().coerceIn(0f, 100f) + 1f
        p[75] = o.optDouble("m3W", 2.0).toFloat().coerceIn(1f, 3f)
        FxNative.setParams(p)
    }

    @JavascriptInterface
    fun analyse(on: Boolean) { FxNative.analyse(on) }

    /** Auto enhancer: measures the whole file in the background; answers window.__asAna(key, result|null). */
    /** Auto enhancer: measures one part of the file (the next 20 s); answers window.__asAna(key, result|null). */
    @JavascriptInterface
    fun analyseRange(uri: String, key: String, startMs: Double, endMs: Double) {
        com.mymusic.cutter.FileAnalyser.run(activity, uri, startMs.toLong(), endMs.toLong()) { r ->
            main.post { if (!released) webView.evaluateJavascript("window.__asAna&&window.__asAna(${JSONObject.quote(key)},${r ?: "null"})", null) }
        }
    }

    @JavascriptInterface
    fun analyseFile(uri: String, key: String) {
        com.mymusic.cutter.FileAnalyser.run(activity, uri) { r ->
            main.post { if (!released) webView.evaluateJavascript("window.__asAna&&window.__asAna(${JSONObject.quote(key)},${r ?: "null"})", null) }
        }
    }

    @JavascriptInterface
    fun limiterMeter(): String {
        val r = try { FxNative.meter() } catch (_: Throwable) { floatArrayOf(0f, 0f, -90f) }
        return JSONObject().put("gr", r[0].toDouble()).put("hr", r[1].toDouble()).put("pk", (if (r.size > 2) r[2] else -90f).toDouble()).toString()
    }

    @JavascriptInterface
    fun analysisResult(): String {
        val r = FxNative.analysisResult()
        val acc = org.json.JSONArray(); for (i in 0 until 8) acc.put(r[5 + i].toDouble())
        val b32 = org.json.JSONArray(); if (r.size >= 52) for (i in 0 until 32) b32.put(r[13 + i].toDouble())
        return JSONObject()
            .put("frames", r[0].toDouble()).put("rmsAcc", r[1].toDouble())
            .put("humOn", r[2].toDouble()).put("humOff", r[3].toDouble()).put("sub", r[4].toDouble())
            .put("acc", acc).put("b32", b32)
            .put("ll", r[45].toDouble()).put("rr", r[46].toDouble()).put("lr", r[47].toDouble())
            .put("peak", r[48].toDouble()).put("minBlk", r[49].toDouble()).put("maxBlk", r[50].toDouble()).put("pow", r[51].toDouble())
            .toString()
    }

    /** Where the sound comes out: "speaker", or "ear" for wired / Bluetooth / USB earphones and speakers. */
    @JavascriptInterface
    fun outputKind(): String = try {
        val am = activity.getSystemService(Context.AUDIO_SERVICE) as AudioManager
        val ext = am.getDevices(AudioManager.GET_DEVICES_OUTPUTS).any {
            when (it.type) {
                android.media.AudioDeviceInfo.TYPE_WIRED_HEADSET, android.media.AudioDeviceInfo.TYPE_WIRED_HEADPHONES,
                android.media.AudioDeviceInfo.TYPE_BLUETOOTH_A2DP, android.media.AudioDeviceInfo.TYPE_USB_DEVICE,
                android.media.AudioDeviceInfo.TYPE_LINE_ANALOG, android.media.AudioDeviceInfo.TYPE_AUX_LINE,
                android.media.AudioDeviceInfo.TYPE_HDMI, 22 /* USB headset */, 26 /* BLE headset */, 27 /* BLE speaker */, 23 /* hearing aid */ -> true
                else -> false
            }
        }
        if (ext) "ear" else "speaker"
    } catch (_: Exception) { "ear" }

    @JavascriptInterface
    fun getVolume(): String {
        val am = activity.getSystemService(Context.AUDIO_SERVICE) as AudioManager
        return JSONObject().put("v", am.getStreamVolume(AudioManager.STREAM_MUSIC)).put("max", am.getStreamMaxVolume(AudioManager.STREAM_MUSIC)).toString()
    }

    @JavascriptInterface
    fun setBanner(on: Boolean) { PlaybackService.quiet = !on; main.post { PlaybackService.refreshNow() } }

    @JavascriptInterface
    fun dndAllowed(): Boolean = try { activity.getSystemService(android.app.NotificationManager::class.java).isNotificationPolicyAccessGranted } catch (_: Exception) { false }

    /** Do Not Disturb while playing. Returns "ok", or "need" after opening the permission screen. */
    @JavascriptInterface
    fun setDnd(on: Boolean): String {
        if (on && !dndAllowed()) {
            PlaybackService.dnd = false
            main.post { try { activity.startActivity(android.content.Intent(android.provider.Settings.ACTION_NOTIFICATION_POLICY_ACCESS_SETTINGS)) } catch (_: Exception) {} }
            return "need"
        }
        PlaybackService.dnd = on
        main.post { PlaybackService.applyDnd(activity) }
        return "ok"
    }

    @JavascriptInterface
    fun pickFiles() { activity.runOnUiThread { activity.pickAudio() } }

    // ------------------------------------------------------------------ loudness for Equal volume

    @Volatile private var loudJob = 0

    /** Measures a song's loudness once (0.4 s blocks, silence and quiet parts left out); answers window.__asLoud(key, dB|null). */
    @JavascriptInterface
    fun loudness(uri: String, key: String) {
        val u = uriOf(uri) ?: return
        val job = ++loudJob
        Thread {
            var res: Double? = null
            val ex = MediaExtractor(); var codec: MediaCodec? = null
            try {
                if (u.scheme == "file") ex.setDataSource(u.path ?: "") else ex.setDataSource(activity, u, null)
                var track = -1
                for (i in 0 until ex.trackCount) if ((ex.getTrackFormat(i).getString(MediaFormat.KEY_MIME) ?: "").startsWith("audio/")) { track = i; break }
                require(track >= 0)
                ex.selectTrack(track)
                val fmt = ex.getTrackFormat(track)
                var rate = if (fmt.containsKey(MediaFormat.KEY_SAMPLE_RATE)) fmt.getInteger(MediaFormat.KEY_SAMPLE_RATE) else 44100
                var chans = if (fmt.containsKey(MediaFormat.KEY_CHANNEL_COUNT)) fmt.getInteger(MediaFormat.KEY_CHANNEL_COUNT) else 2
                var isFloat = false
                val c = MediaCodec.createDecoderByType(fmt.getString(MediaFormat.KEY_MIME)!!); codec = c
                c.configure(fmt, null, null, 0); c.start()
                val blocks = ArrayList<Double>()
                var acc = 0.0; var n = 0L; var blockN = (rate * 0.4).toLong()
                val info = MediaCodec.BufferInfo(); var inDone = false; var outDone = false
                var sArr = ShortArray(0); var fArr = FloatArray(0)
                while (!outDone && loudJob == job) {
                    while (!inDone) {
                        val ii = c.dequeueInputBuffer(1000); if (ii < 0) break
                        val sz = ex.readSampleData(c.getInputBuffer(ii)!!, 0)
                        if (sz < 0) { c.queueInputBuffer(ii, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM); inDone = true }
                        else { c.queueInputBuffer(ii, 0, sz, ex.sampleTime, 0); ex.advance() }
                    }
                    var oi = c.dequeueOutputBuffer(info, if (inDone) 5000L else 0L)
                    while (oi != MediaCodec.INFO_TRY_AGAIN_LATER) {
                        if (oi == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                            val of = c.outputFormat
                            if (of.containsKey(MediaFormat.KEY_SAMPLE_RATE)) rate = of.getInteger(MediaFormat.KEY_SAMPLE_RATE)
                            if (of.containsKey(MediaFormat.KEY_CHANNEL_COUNT)) chans = of.getInteger(MediaFormat.KEY_CHANNEL_COUNT)
                            isFloat = of.containsKey("pcm-encoding") && of.getInteger("pcm-encoding") == 4
                            blockN = (rate * 0.4).toLong()
                        } else if (oi >= 0) {
                            val ob = c.getOutputBuffer(oi)
                            if (ob != null && info.size > 0) {
                                ob.position(info.offset); ob.limit(info.offset + info.size)
                                val bb = ob.slice().order(java.nio.ByteOrder.nativeOrder())
                                val ch = max(1, chans)
                                if (isFloat) {
                                    val fb = bb.asFloatBuffer(); val cnt = fb.remaining()
                                    if (fArr.size < cnt) fArr = FloatArray(cnt)
                                    fb.get(fArr, 0, cnt)
                                    var f = 0
                                    while (f + ch <= cnt) { var m = 0.0; for (k in 0 until ch) m += fArr[f + k]; m /= ch; acc += m * m; f += ch
                                        if (++n >= blockN) { blocks.add(acc / n); acc = 0.0; n = 0 } }
                                } else {
                                    val sb = bb.asShortBuffer(); val cnt = sb.remaining()
                                    if (sArr.size < cnt) sArr = ShortArray(cnt)
                                    sb.get(sArr, 0, cnt)
                                    var f = 0
                                    val inv = 1.0 / (32768.0 * ch)
                                    while (f + ch <= cnt) { var m = 0; for (k in 0 until ch) m += sArr[f + k]; val v = m * inv; acc += v * v; f += ch
                                        if (++n >= blockN) { blocks.add(acc / n); acc = 0.0; n = 0 } }
                                }
                            }
                            c.releaseOutputBuffer(oi, false)
                            if (info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0) { outDone = true; break }
                        }
                        oi = c.dequeueOutputBuffer(info, 0)
                    }
                }
                if (loudJob == job) {
                    val g1 = blocks.filter { it > 1e-7 }                      // silence (below -70 dB) left out
                    if (g1.isNotEmpty()) {
                        val m = g1.average(); val g2 = g1.filter { it > m * 0.1 }   // and quiet bits 10 dB below the average
                        if (g2.isNotEmpty()) res = 10 * log10(g2.average())
                    }
                }
            } catch (_: Exception) {
            } finally {
                try { codec?.stop() } catch (_: Exception) {}
                try { codec?.release() } catch (_: Exception) {}
                try { ex.release() } catch (_: Exception) {}
            }
            if (loudJob == job) main.post { if (!released) webView.evaluateJavascript("window.__asLoud&&window.__asLoud(${JSONObject.quote(key)},${res ?: "null"})", null) }
        }.start()
    }

    fun release() { released = true; main.removeCallbacksAndMessages(null); try { player.release() } catch (_: Exception) {} }
}
