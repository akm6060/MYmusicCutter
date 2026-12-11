package com.mymusic.cutter

import android.content.Context
import android.media.MediaCodec
import android.media.MediaExtractor
import android.media.MediaFormat
import android.net.Uri
import org.json.JSONArray
import org.json.JSONObject
import java.nio.ByteOrder
import java.util.concurrent.atomic.AtomicInteger

/**
 * Finds where songs start in a long audio or video file (a whole CD, a cassette side, a concert video),
 * as fast as the phone allows: only the sound track is decoded (video is skipped), the file is split into
 * up to 4 parts read at the same time on separate cores, and each 100 ms is reduced to one loudness number.
 * A silence of more than 3 s followed by sound starts a new song.
 */
object SongFinder {
    @Volatile private var job = 0

    /** done(json) on a background thread: {"starts":[s...],"secs":total,"ms":time taken} or null. */
    fun run(ctx: Context, uriStr: String, done: (String?) -> Unit) {
        val my = ++job
        Thread {
            val t0 = System.currentTimeMillis()
            var out: String? = null
            try {
                val u = Uri.parse(uriStr)
                val first = open(ctx, u, uriStr) ?: throw IllegalStateException("no sound track")
                val fmt = first.second
                val durUs = if (fmt.containsKey(MediaFormat.KEY_DURATION)) fmt.getLong(MediaFormat.KEY_DURATION) else 0L
                first.first.release()
                require(durUs > 0)
                val blocks = (durUs / 100_000L + 2).toInt()
                val db = ByteArray(blocks) { -128 }                 // loudness per 100 ms, in dB (-128 = not read)
                val cores = Runtime.getRuntime().availableProcessors()
                val parts = when { durUs < 4L * 60_000_000 -> 1; cores >= 6 -> 4; cores >= 4 -> 3; else -> 2 }
                val left = AtomicInteger(parts)
                val partUs = durUs / parts
                val threads = (0 until parts).map { p ->
                    Thread {
                        try { readPart(ctx, u, uriStr, p * partUs, if (p == parts - 1) Long.MAX_VALUE else (p + 1) * partUs, db, my) } catch (_: Throwable) {}
                        left.decrementAndGet()
                    }.also { it.start() }
                }
                threads.forEach { it.join() }
                if (job != my) { done(null); return@Thread }
                // loud level of the file (95th percentile of what was read): quiet hiss between songs is judged against it
                val read = db.filter { it > -128 }.map { it.toInt() }.sorted()
                val loud = if (read.isNotEmpty()) read[(read.size * 0.95).toInt().coerceAtMost(read.size - 1)] else -20
                val starts = JSONArray(); var silent = 0
                for (b in 0 until blocks) {
                    val d = db[b].toInt(); if (d == -128) continue
                    val isSilent = d < -50 || (d < -42 && d < loud - 32)
                    if (isSilent) silent++
                    else { if (silent >= 30 && b > 30) starts.put(b / 10.0); silent = 0 }
                }
                out = JSONObject().put("starts", starts).put("secs", durUs / 1e6).put("ms", System.currentTimeMillis() - t0).put("parts", parts).toString()
            } catch (_: Throwable) {}
            done(if (job == my) out else null)
        }.start()
    }

    private fun open(ctx: Context, u: Uri, uriStr: String): Pair<MediaExtractor, MediaFormat>? {
        val ex = MediaExtractor()
        when (u.scheme) {
            null, "file" -> ex.setDataSource(if (u.scheme == null) uriStr else (u.path ?: ""))
            "content", "android.resource" -> ex.setDataSource(ctx, u, null)
            else -> { ex.release(); return null }
        }
        for (i in 0 until ex.trackCount) {
            val f = ex.getTrackFormat(i)
            if ((f.getString(MediaFormat.KEY_MIME) ?: "").startsWith("audio/")) { ex.selectTrack(i); return ex to f }
        }
        ex.release(); return null
    }

    /** decodes [fromUs, toUs) and writes one loudness value per 100 ms into db */
    private fun readPart(ctx: Context, u: Uri, uriStr: String, fromUs: Long, toUs: Long, db: ByteArray, my: Int) {
        val (ex, fmt) = open(ctx, u, uriStr) ?: return
        var codec: MediaCodec? = null
        try {
            if (fromUs > 0) ex.seekTo(fromUs, MediaExtractor.SEEK_TO_PREVIOUS_SYNC)
            val c = MediaCodec.createDecoderByType(fmt.getString(MediaFormat.KEY_MIME)!!); codec = c
            c.configure(fmt, null, null, 0); c.start()
            var rate = if (fmt.containsKey(MediaFormat.KEY_SAMPLE_RATE)) fmt.getInteger(MediaFormat.KEY_SAMPLE_RATE) else 44100
            var chans = if (fmt.containsKey(MediaFormat.KEY_CHANNEL_COUNT)) fmt.getInteger(MediaFormat.KEY_CHANNEL_COUNT) else 2
            var isFloat = false
            val info = MediaCodec.BufferInfo()
            var inDone = false; var outDone = false
            var sBuf = ShortArray(0); var fBuf = FloatArray(0)
            var curBlock = -1; var acc = 0.0; var n = 0
            fun flush() { if (curBlock in db.indices && n > 0) db[curBlock] = (10 * Math.log10(acc / n + 1e-12)).toInt().coerceIn(-127, 0).toByte() }
            while (!outDone && job == my) {
                while (!inDone) {
                    val ii = c.dequeueInputBuffer(0); if (ii < 0) break
                    val ib = c.getInputBuffer(ii) ?: break
                    val sz = ex.readSampleData(ib, 0)
                    if (sz < 0 || ex.sampleTime >= toUs) { c.queueInputBuffer(ii, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM); inDone = true }
                    else { c.queueInputBuffer(ii, 0, sz, ex.sampleTime, 0); ex.advance() }
                }
                val oi = c.dequeueOutputBuffer(info, 5000)
                if (oi == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    val of = c.outputFormat
                    if (of.containsKey(MediaFormat.KEY_SAMPLE_RATE)) rate = of.getInteger(MediaFormat.KEY_SAMPLE_RATE)
                    if (of.containsKey(MediaFormat.KEY_CHANNEL_COUNT)) chans = of.getInteger(MediaFormat.KEY_CHANNEL_COUNT)
                    if (android.os.Build.VERSION.SDK_INT >= 24 && of.containsKey("pcm-encoding")) isFloat = of.getInteger("pcm-encoding") == 4
                    continue
                }
                if (oi < 0) continue
                val ob = c.getOutputBuffer(oi)
                if (ob != null && info.size > 0 && info.presentationTimeUs >= fromUs - 200_000) {
                    val bpf = (if (isFloat) 4 else 2) * maxOf(1, chans)
                    val frames = info.size / bpf; val ns = frames * chans
                    val bb = ob.duplicate().order(ByteOrder.nativeOrder()); bb.limit(info.offset + frames * bpf); bb.position(info.offset)
                    if (isFloat) { if (fBuf.size < ns) fBuf = FloatArray(ns); bb.asFloatBuffer().get(fBuf, 0, ns) }
                    else { if (sBuf.size < ns) sBuf = ShortArray(ns); bb.asShortBuffer().get(sBuf, 0, ns) }
                    val usPerFrame = 1_000_000.0 / rate
                    // every 4th frame, first channel: plenty for a loudness reading, 4x less work
                    var f = 0
                    while (f < frames) {
                        val b = ((info.presentationTimeUs + f * usPerFrame) / 100_000).toInt()
                        if (b != curBlock) { flush(); curBlock = b; acc = 0.0; n = 0 }
                        val v = if (isFloat) fBuf[f * chans].toDouble() else sBuf[f * chans] / 32768.0
                        acc += v * v; n++
                        f += 4
                    }
                }
                c.releaseOutputBuffer(oi, false)
                if (info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0 || info.presentationTimeUs >= toUs) outDone = true
            }
            flush()
        } finally {
            try { codec?.stop() } catch (_: Throwable) {}
            try { codec?.release() } catch (_: Throwable) {}
            try { ex.release() } catch (_: Throwable) {}
        }
    }
}
