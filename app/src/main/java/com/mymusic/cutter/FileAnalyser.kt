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
 *
 * A part (startMs..endMs) is read from 3 s before its start, so that a silence of more than 3 s can be
 * seen: such a silence means a new song in the file. If the new song begins near the part's start, the
 * measurement starts there (songStart); if it begins later, the measurement stops there (splitAt).
 */
object FileAnalyser {
    @Volatile private var job = 0

    /** Calls done(json) on a background thread; json is null when the file cannot be read. */
    /** startMs/endMs: measure only that part (endMs <= 0: the whole file). */
    fun run(ctx: Context, uriStr: String, startMs: Long = 0, endMs: Long = 0, done: (String?) -> Unit) {
        val my = ++job
        Thread {
            // low priority, so playback and the screen never wait for the reader
            try { android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_BACKGROUND) } catch (_: Throwable) {}
            val pace = endMs >= 86_400_000L && startMs > 0   // looking for the next song: no hurry, read gently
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
                val startUs = startMs * 1000
                if (ranged) ex.seekTo(maxOf(0L, startUs - 3_000_000L), MediaExtractor.SEEK_TO_PREVIOUS_SYNC)
                // silence watch, in 100 ms blocks
                var blkSum = 0.0; var blkN = 0; var blkStartUs = -1L; var silentUs = 0L; var loudDb = -60.0
                var soundFedUs = 0L; var splitAt = -1L; var songStart = -1L; var fedAny = false
                var sBuf = ShortArray(0); var fBuf = FloatArray(0)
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
                                val bpf = (if (isFloat) 4 else 2) * maxOf(1, chans)
                                val frames = info.size / bpf
                                if (!ranged) FxNative.fileAnaFeed(h, ob, info.offset, frames, isFloat)
                                else {
                                    // walk the buffer in 100 ms blocks: find a new song, feed only this part's sound
                                    // copy the samples out in one go (reading them one by one is slow)
                                    val ns = frames * chans
                                    val bb = ob.duplicate().order(java.nio.ByteOrder.nativeOrder())
                                    bb.limit(info.offset + frames * bpf); bb.position(info.offset)
                                    if (isFloat) { if (fBuf.size < ns) fBuf = FloatArray(ns); bb.asFloatBuffer().get(fBuf, 0, ns) }
                                    else { if (sBuf.size < ns) sBuf = ShortArray(ns); bb.asShortBuffer().get(sBuf, 0, ns) }
                                    val blk = maxOf(1, rate / 10); val usPerFrame = 1_000_000.0 / rate
                                    var feedFrom = -1; var stopAt = -1
                                    var f = 0
                                    while (f < frames) {
                                        val t = info.presentationTimeUs + (f * usPerFrame).toLong()
                                        if (blkStartUs < 0) blkStartUs = t
                                        val o = f * chans
                                        var e = 0.0
                                        for (ch in 0 until chans) {
                                            val v = if (isFloat) fBuf[o + ch].toDouble() else sBuf[o + ch] / 32768.0
                                            e += v * v
                                        }
                                        blkSum += e / chans; blkN++
                                        if (t >= startUs && feedFrom < 0) feedFrom = f
                                        if (blkN >= blk) {
                                            val db = 10 * Math.log10(blkSum / blkN + 1e-12)
                                            loudDb = if (db > loudDb) db else loudDb - 0.002
                                            val silent = db < -50 || (db < -42 && db < loudDb - 32)
                                            if (silent) silentUs += (blkN * usPerFrame).toLong()
                                            else {
                                                if (silentUs >= 3_000_000L) {   // sound after more than 3 s of silence: a new song
                                                    if (blkStartUs >= startUs && soundFedUs >= 1_500_000L) { splitAt = blkStartUs; stopAt = f - blkN + 1; break }
                                                    // the new song begins at (or just before) the part's start: measure from there
                                                    songStart = blkStartUs; soundFedUs = 0L
                                                    if (fedAny) { FxNative.fileAnaEnd(h); h = FxNative.fileAnaBegin(rate, chans); fedAny = false }
                                                    feedFrom = maxOf(0, f - blkN + 1)
                                                }
                                                if (blkStartUs >= startUs) soundFedUs += (blkN * usPerFrame).toLong()
                                                silentUs = 0L
                                            }
                                            blkSum = 0.0; blkN = 0; blkStartUs = -1L
                                        }
                                        f++
                                    }
                                    if (feedFrom >= 0) {
                                        val end = if (stopAt >= 0) stopAt else frames
                                        if (end > feedFrom) { FxNative.fileAnaFeed(h, ob, info.offset + feedFrom * bpf, end - feedFrom, isFloat); fedAny = true }
                                    }
                                }
                            }
                            c.releaseOutputBuffer(oi, false)
                            if (pace) try { Thread.sleep(10) } catch (_: InterruptedException) {}
                            if (splitAt >= 0) { outDone = true; break }   // the next song begins here: this part ends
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
                            .put("whole", true).put("splitAt", if (splitAt >= 0) splitAt / 1000.0 else -1.0).put("songStart", if (songStart >= 0) songStart / 1000.0 else -1.0)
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
