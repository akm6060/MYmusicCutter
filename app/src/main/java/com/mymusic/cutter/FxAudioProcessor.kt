package com.mymusic.cutter

import androidx.media3.common.C
import androidx.media3.common.audio.AudioProcessor
import androidx.media3.common.audio.BaseAudioProcessor
import androidx.media3.common.util.UnstableApi
import com.arvind.akaudioplus.Nat
import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * Sends every decoded audio block through the sound engines inside the player's own
 * audio pipeline (before Android's audio output), so effects never lag behind the music.
 * 1) Ak Media Center's C++ engine: the 20-band equalizer and preamp (mono / 5.1 folded to stereo).
 * 2) AK Audio Plus 1.3 engine: all the other effects and its limiter. Songs at rates other
 *    than 44.1 / 48 / 96 kHz go through the Plus resampler to 48 kHz first, as in AK Audio Plus.
 * Output is always stereo 16-bit.
 */
@UnstableApi
class FxAudioProcessor : BaseAudioProcessor() {
    private var inChannels = 2
    private var isFloat = false
    private var scratch: ByteBuffer? = null
    private var mid: ByteBuffer? = null
    private var inRate = 48000
    private var outRate = 48000
    private var dsp = 0L
    private var src = 0L
    private var ver = 0
    private var fb = FloatArray(2048)

    override fun onConfigure(inputAudioFormat: AudioProcessor.AudioFormat): AudioProcessor.AudioFormat {
        val enc = inputAudioFormat.encoding
        if (enc != C.ENCODING_PCM_16BIT && enc != C.ENCODING_PCM_FLOAT) {
            throw AudioProcessor.UnhandledAudioFormatException(inputAudioFormat)
        }
        inChannels = inputAudioFormat.channelCount
        isFloat = enc == C.ENCODING_PCM_FLOAT
        inRate = inputAudioFormat.sampleRate
        FxNative.configure(inRate, inChannels)
        freePlus()
        outRate = inRate
        if (PlusFx.ok) {
            try {
                outRate = if (inRate == 44100 || inRate == 48000 || inRate == 96000) inRate else 48000
                dsp = Nat.dspNew(outRate)
                ver = -1
                if (outRate != inRate) {
                    src = Nat.srcNew(outRate)
                    Nat.srcConfig(src, inRate.toDouble(), 1.0, 1.0)
                }
            } catch (_: Throwable) { freePlus(); outRate = inRate }
        }
        return AudioProcessor.AudioFormat(outRate, 2, C.ENCODING_PCM_16BIT)
    }

    private fun freePlus() {
        try { if (dsp != 0L) Nat.dspFree(dsp) } catch (_: Throwable) {}
        try { if (src != 0L) Nat.srcFree(src) } catch (_: Throwable) {}
        dsp = 0L; src = 0L
    }

    override fun queueInput(inputBuffer: ByteBuffer) {
        val pos = inputBuffer.position()
        val bytes = inputBuffer.limit() - pos
        val frameBytes = (if (isFloat) 4 else 2) * inChannels
        val frames = bytes / frameBytes
        if (frames <= 0) {
            inputBuffer.position(inputBuffer.limit())
            return
        }
        val inb: ByteBuffer
        val off: Int
        if (inputBuffer.isDirect) { inb = inputBuffer; off = pos } else {
            var s = scratch
            if (s == null || s.capacity() < frames * frameBytes) {
                s = ByteBuffer.allocateDirect(frames * frameBytes).order(ByteOrder.nativeOrder())
                scratch = s
            }
            s!!.clear()
            val dup = inputBuffer.duplicate()
            dup.limit(pos + frames * frameBytes)
            s.put(dup)
            inb = s; off = 0
        }
        if (dsp == 0L) {
            val out = replaceOutputBuffer(frames * 4)
            FxNative.process(inb, off, frames, isFloat, out)
            inputBuffer.position(pos + frames * frameBytes)
            out.position(frames * 4)
            out.flip()
            return
        }
        // 1) equalizer into a 16-bit stereo block
        var m = mid
        if (m == null || m.capacity() < frames * 4) {
            m = ByteBuffer.allocateDirect(frames * 4 + 4096).order(ByteOrder.nativeOrder())
            mid = m
        }
        m!!.clear()
        FxNative.process(inb, off, frames, isFloat, m)
        inputBuffer.position(pos + frames * frameBytes)
        if (ver != PlusFx.ver) { ver = PlusFx.ver; Nat.dspSet(dsp, PlusFx.p) }
        if (src == 0L) {
            val out = replaceOutputBuffer(frames * 4)
            val sb = m.asShortBuffer()
            var done = 0
            while (done < frames) {
                val n = minOf(1024, frames - done)
                for (i in 0 until n * 2) fb[i] = sb.get((done * 2) + i) / 32768f
                Nat.dspRun(dsp, fb, n)
                put(out, n)
                done += n
            }
            out.flip()
        } else {
            Nat.srcFeed(src, m, 0, frames * 4, 2, 2, 0)
            val avail = Nat.srcAvail(src)
            val out = replaceOutputBuffer(maxOf(0, avail) * 4 + 16)
            var left = avail
            while (left > 0) {
                val n = Nat.srcRead(src, fb, minOf(1024, left))
                if (n <= 0) break
                Nat.dspRun(dsp, fb, n)
                put(out, n)
                left -= n
            }
            out.flip()
        }
        try { PlusFx.gr = Nat.dspGr(dsp) } catch (_: Throwable) {}
    }

    private fun put(out: ByteBuffer, n: Int) {
        for (i in 0 until n * 2) {
            var v = fb[i]
            if (v.isNaN()) v = 0f
            val s = Math.round(v * 32767f).coerceIn(-32768, 32767)
            out.putShort(s.toShort())
        }
    }

    override fun onFlush() {
        FxNative.reset()
        try { if (src != 0L) { Nat.srcClear(src); Nat.srcConfig(src, inRate.toDouble(), 1.0, 1.0) } } catch (_: Throwable) {}
    }

    override fun onReset() {
        FxNative.reset()
        freePlus()
    }
}
