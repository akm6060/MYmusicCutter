package com.mymusic.cutter

import android.content.Context
import android.net.Uri
import android.util.Log
import androidx.media3.extractor.DefaultExtractorsFactory
import androidx.media3.extractor.Extractor
import androidx.media3.extractor.ExtractorsFactory
import androidx.media3.extractor.mp3.ExactMp3Extractor
import androidx.media3.extractor.mp3.Mp3Extractor
import java.io.BufferedInputStream
import java.util.concurrent.ConcurrentHashMap

/**
 * Exact seeking in MP3 files. The player normally guesses where a time is in an MP3 from the average bit rate, which
 * for files with a varying bit rate (and no seek table) can be seconds off: the waveform, the song finder and the
 * cutter count frames exactly, so they did not match what was heard. Here every frame of the file is counted once
 * (only the 4-byte headers are looked at) and the player is given the exact time -> byte table.
 */
@androidx.media3.common.util.UnstableApi
object Mp3Exact {
    class Table(val timesUs: LongArray, val positions: LongArray, val durationUs: Long, val dataEnd: Long)

    private val tables = ConcurrentHashMap<String, Table>()
    private val notMp3 = ConcurrentHashMap<String, Boolean>()

    fun get(uri: Uri): Table? = tables[uri.toString()]

    /** Counts the frames of [uri] if it is an MP3 (fast: about 1 s for 100 MB). Returns quickly for other files. */
    fun prepare(ctx: Context, uri: Uri) {
        val key = uri.toString()
        if (tables.containsKey(key) || notMp3.containsKey(key)) return
        // only MP3 files (by name or type): other files are never scanned
        val name = (try { ctx.contentResolver.query(uri, arrayOf(android.provider.OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c -> if (c.moveToFirst()) c.getString(0) else null } } catch (_: Exception) { null })
            ?: uri.lastPathSegment ?: ""
        val type = try { ctx.contentResolver.getType(uri) ?: "" } catch (_: Exception) { "" }
        if (!name.lowercase().endsWith(".mp3") && type != "audio/mpeg" && type != "audio/mp3") { notMp3[key] = true; return }
        val t0 = android.os.SystemClock.uptimeMillis()
        val t = try { ctx.contentResolver.openInputStream(uri)?.use { scan(it) } } catch (e: Throwable) { null }
        if (t != null) tables[key] = t else notMp3[key] = true
        Log.i("MMP", "mp3 exact table: ${t?.timesUs?.size ?: -1} points in ${android.os.SystemClock.uptimeMillis() - t0} ms")
    }

    private fun isInfo(b: ByteArray, len: Int): Boolean {
        val n = minOf(len, 200)
        for (i in 4 until n - 4) {
            if ((b[i] == 'X'.code.toByte() && b[i + 1] == 'i'.code.toByte() && b[i + 2] == 'n'.code.toByte() && b[i + 3] == 'g'.code.toByte()) ||
                (b[i] == 'I'.code.toByte() && b[i + 1] == 'n'.code.toByte() && b[i + 2] == 'f'.code.toByte() && b[i + 3] == 'o'.code.toByte()) ||
                (b[i] == 'V'.code.toByte() && b[i + 1] == 'B'.code.toByte() && b[i + 2] == 'R'.code.toByte() && b[i + 3] == 'I'.code.toByte())) return true
        }
        return false
    }

    private fun scan(raw: java.io.InputStream): Table? {
        val input = BufferedInputStream(raw, 1 shl 17)
        var pos = 0L
        val head = ByteArray(10)
        input.mark(16)
        val n = readFullyIn(input, head, 0, 10)
        val tag = if (n == 10) id3Size(head) else -1
        if (tag > 0) { skipIn(input, (tag - 10).toLong()); pos = tag.toLong() } else input.reset()
        val times = LongArrayList(); val offs = LongArrayList()
        val hdr = ByteArray(4); val frame = ByteArray(8192)
        var lockV = -1; var lockL = -1; var lockR = -1
        var timeUs = 0.0; var nextPoint = 0.0; var frames = 0; var junk = 0L; var lastEnd = pos
        while (true) {
            input.mark(8)
            if (readFullyIn(input, hdr, 0, 4) < 4) break
            val h = Mp3Header.parse(hdr, 0)
            var ok = h != null && h.layer == 3 && (lockV < 0 || (h.version == lockV && h.layer == lockL && h.sampleRate == lockR))
            if (!ok && h != null && h.layer == 3 && frames > 0) {
                // albums: MP3s of different sample rates joined; follow the new format when the next frame confirms it
                input.reset(); input.mark(h.frameLength + 8)
                skipIn(input, h.frameLength.toLong())
                val nx = ByteArray(4)
                val good = readFullyIn(input, nx, 0, 4) == 4 && Mp3Header.parse(nx, 0)?.let { it.version == h.version && it.sampleRate == h.sampleRate && it.layer == 3 } == true
                input.reset(); skipIn(input, 4)
                if (good) { lockV = h.version; lockL = h.layer; lockR = h.sampleRate; ok = true }
            }
            if (!ok) {
                // not a frame here: step one byte on (stop on long junk such as a tag at the end)
                input.reset(); skipIn(input, 1); pos += 1; junk++
                if (frames <= 0 && junk > 4096) return null      // no MP3 frame at the start: not an MP3
                if (frames in 1..2) return null                   // the first frames must follow each other
                if (frames > 0 && junk > 256 * 1024) break
                continue
            }
            h!!
            if (frames == 0) {
                // the first frame may be a Xing / Info / VBRI tag frame without sound: it is not counted
                val body = minOf(h.frameLength - 4, frame.size)
                input.mark(body + 8)
                val got = readFullyIn(input, frame, 0, body)
                input.reset()
                lockV = h.version; lockL = h.layer; lockR = h.sampleRate
                if (got > 0 && isInfo(frame, got)) {
                    skipIn(input, (h.frameLength - 4).toLong()); pos += h.frameLength; frames = 0; junk = 0
                    // still need a real first frame
                    lockV = -1; lockL = -1; lockR = -1
                    if (times.size == 0) { /* no point yet */ }
                    frames = 0
                    // mark that the tag frame is done so it is not checked again
                    lockV = h.version; lockL = h.layer; lockR = h.sampleRate
                    frames = -1
                    continue
                }
            }
            if (frames < 0) frames = 0
            if (timeUs >= nextPoint) { times.add(timeUs.toLong()); offs.add(pos); nextPoint = timeUs + 200_000.0 }
            skipIn(input, (h.frameLength - 4).toLong())
            pos += h.frameLength; lastEnd = pos; junk = 0; frames++
            timeUs += h.samples * 1_000_000.0 / h.sampleRate
        }
        if (frames < 20 || times.size < 2) return null
        return Table(times.toArray(), offs.toArray(), timeUs.toLong(), lastEnd)
    }

    private class LongArrayList {
        private var a = LongArray(4096); var size = 0
        fun add(v: Long) { if (size == a.size) a = a.copyOf(size * 2); a[size++] = v }
        fun toArray() = a.copyOf(size)
    }

    /** The normal extractors, with the exact MP3 one in front for files whose table is ready. */
    class Factory(private val base: DefaultExtractorsFactory) : ExtractorsFactory {
        override fun createExtractors(): Array<Extractor> = base.createExtractors()
        override fun createExtractors(uri: Uri, responseHeaders: Map<String, List<String>>): Array<Extractor> {
            val list = base.createExtractors(uri, responseHeaders)
            val t = get(uri) ?: return list
            return arrayOf<Extractor>(ExactMp3Extractor(t.timesUs, t.positions, t.durationUs, t.dataEnd)) +
                list.filter { it !is Mp3Extractor }.toTypedArray()
        }
    }
}
