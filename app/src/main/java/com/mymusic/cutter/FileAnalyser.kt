package com.mymusic.cutter

import android.content.Context
import android.media.MediaCodec
import android.media.MediaExtractor
import android.media.MediaFormat
import android.net.Uri
import org.json.JSONArray
import org.json.JSONObject

/**
 * Measures a whole song for the Auto enhancer: the file is decoded in the background (it need not be
 * playing) and every part of it goes through the sound engine's analysis. Files longer than 6 minutes
 * are measured at 16 places spread over their length.
 */
object FileAnalyser {
    @Volatile private var job = 0

    /** Calls done(json) on a background thread; json is null when the file cannot be read. */
    /** startMs/endMs: measure only that part (endMs <= 0: the whole file). */
    fun run(ctx: Context, uriStr: String, startMs: Long = 0, endMs: Long = 0, done: (String?) -> Unit) {
        val my = ++job
        Thread {
            var out: String? = null
            val ex = MediaExtractor(); var codec: MediaCodec? = null; var h = 0L
            try {
                val u = Uri.parse(uriStr)
                when (u.scheme) {
                    null, "file" -> ex.setDataSource(if (u.scheme == null) uriStr else (u.path ?: ""))
                    "content", "android.resource" -> ex.setDataSource(ctx, u, null)
                    else -> throw IllegalArgumentException("network")   // web links: measured while playing instead
                }
                var track = -1
                for (i in 0 until ex.trackCount) if ((ex.getTrackFormat(i).getString(MediaFormat.KEY_MIME) ?: "").startsWith("audio/")) { track = i; break }
                require(track >= 0)
                ex.selectTrack(track)
                val fmt = ex.getTrackFormat(track)
                var rate = if (fmt.containsKey(MediaFormat.KEY_SAMPLE_RATE)) fmt.getInteger(MediaFormat.KEY_SAMPLE_RATE) else 44100
                var chans = if (fmt.containsKey(MediaFormat.KEY_CHANNEL_COUNT)) fmt.getInteger(MediaFormat.KEY_CHANNEL_COUNT) else 2
                val durUs = if (fmt.containsKey(MediaFormat.KEY_DURATION)) fmt.getLong(MediaFormat.KEY_DURATION) else 0L
                val c = MediaCodec.createDecoderByType(fmt.getString(MediaFormat.KEY_MIME)!!); codec = c
                c.configure(fmt, null, null, 0); c.start()
                h = FxNative.fileAnaBegin(rate, chans)
                var isFloat = false
                // long files: 16 pieces of 30 s spread over the length
                val ranged = endMs > startMs
                val endUs = endMs * 1000
                val pieces = if (!ranged && durUs > 6L * 60 * 1000000) 16 else 1
                val pieceUs = 30L * 1000000
                var piece = 0
                var pieceEnd = if (pieces > 1) pieceUs else Long.MAX_VALUE
                if (pieces > 1) ex.seekTo(0, MediaExtractor.SEEK_TO_CLOSEST_SYNC)
                if (ranged) ex.seekTo(startMs * 1000, MediaExtractor.SEEK_TO_PREVIOUS_SYNC)
                val info = MediaCodec.BufferInfo(); var inDone = false; var outDone = false
                while (!outDone && job == my) {
                    while (!inDone) {
                        val ii = c.dequeueInputBuffer(1000); if (ii < 0) break
                        var t = ex.sampleTime
                        if (ranged && t > endUs) t = -1L
                        if (pieces > 1 && t >= 0 && t > pieceEnd) {
                            piece++
                            if (piece >= pieces) t = -1L
                            else {
                                val start = durUs * piece / pieces
                                ex.seekTo(start, MediaExtractor.SEEK_TO_CLOSEST_SYNC); pieceEnd = start + pieceUs; t = ex.sampleTime
                            }
                        }
                        val sz = if (t < 0) -1 else ex.readSampleData(c.getInputBuffer(ii)!!, 0)
                        if (sz < 0) { c.queueInputBuffer(ii, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM); inDone = true }
                        else { c.queueInputBuffer(ii, 0, sz, ex.sampleTime, 0); ex.advance() }
                    }
                    var oi = c.dequeueOutputBuffer(info, if (inDone) 5000L else 0L)
                    while (oi != MediaCodec.INFO_TRY_AGAIN_LATER) {
                        if (oi == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                            val of = c.outputFormat
                            val r2 = if (of.containsKey(MediaFormat.KEY_SAMPLE_RATE)) of.getInteger(MediaFormat.KEY_SAMPLE_RATE) else rate
                            val c2 = if (of.containsKey(MediaFormat.KEY_CHANNEL_COUNT)) of.getInteger(MediaFormat.KEY_CHANNEL_COUNT) else chans
                            isFloat = of.containsKey("pcm-encoding") && of.getInteger("pcm-encoding") == 4
                            if (r2 != rate || c2 != chans) {   // the decoder corrected the format: start the measurement again
                                rate = r2; chans = c2
                                FxNative.fileAnaEnd(h); h = FxNative.fileAnaBegin(rate, chans)
                            }
                        } else if (oi >= 0) {
                            val ob = c.getOutputBuffer(oi)
                            if (ob != null && info.size > 0 && ob.isDirect) {
                                val frames = info.size / ((if (isFloat) 4 else 2) * maxOf(1, chans))
                                FxNative.fileAnaFeed(h, ob, info.offset, frames, isFloat)
                            }
                            c.releaseOutputBuffer(oi, false)
                            if (info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0) { outDone = true; break }
                        }
                        oi = c.dequeueOutputBuffer(info, 0)
                    }
                }
                if (job == my) {
                    val r = FxNative.fileAnaEnd(h); h = 0L
                    if (r[0] >= 3) {
                        val acc = JSONArray(); for (i in 0 until 8) acc.put(r[5 + i].toDouble())
                        val b32 = JSONArray(); for (i in 0 until 32) b32.put(r[13 + i].toDouble())
                        out = JSONObject()
                            .put("frames", r[0].toDouble()).put("rmsAcc", r[1].toDouble())
                            .put("humOn", r[2].toDouble()).put("humOff", r[3].toDouble()).put("sub", r[4].toDouble())
                            .put("acc", acc).put("b32", b32)
                            .put("ll", r[45].toDouble()).put("rr", r[46].toDouble()).put("lr", r[47].toDouble())
                            .put("peak", r[48].toDouble()).put("minBlk", r[49].toDouble()).put("maxBlk", r[50].toDouble()).put("pow", r[51].toDouble())
                            .put("pauses", r[52].toDouble()).put("jumps", r[53].toDouble()).put("secs", r[54].toDouble())
                            .put("whole", true)
                            .toString()
                    }
                }
            } catch (_: Throwable) {
            } finally {
                if (h != 0L) try { FxNative.fileAnaEnd(h) } catch (_: Throwable) {}
                try { codec?.stop() } catch (_: Throwable) {}
                try { codec?.release() } catch (_: Throwable) {}
                try { ex.release() } catch (_: Throwable) {}
            }
            done(if (job == my) out else null)
        }.start()
    }
}
