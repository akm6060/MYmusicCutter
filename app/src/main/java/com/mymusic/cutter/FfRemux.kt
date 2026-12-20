package com.mymusic.cutter

/** FFmpeg packet-level stream copy (see remux.cpp). Not available if the library could not be loaded. */
object FfRemux {
    interface Progress { fun progress(p: Double): Boolean }
    val ok: Boolean = try { System.loadLibrary("akremux"); true } catch (_: Throwable) { false }
    /** ranges: start,end pairs in microseconds (end -1 = to the end). Returns null when done, else the reason. */
    /** Loudness every 10 ms (RMS over 20 ms, dB + 100) of the sound only; null if FFmpeg cannot read the file. */
    @JvmStatic external fun levels(inFd: Int, fromUs: Long, toUs: Long, cb: Progress): FloatArray?
    /** Bytes of picture data in each second (no decoding); null if there is no picture. */
    @JvmStatic external fun keyframes(inFd: Int): LongArray?
    @JvmStatic external fun videoRates(inFd: Int): FloatArray?
    /** Many parts in one reading of the file: outFds[i] gets ranges[2i]..ranges[2i+1] (µs, -1 = end). */
    @JvmStatic external fun runMulti(inFd: Int, outFds: IntArray, format: String, ranges: LongArray, audioOnly: Boolean, cb: Progress): String?
    @JvmStatic external fun run(inFd: Int, outFd: Int, format: String, ranges: LongArray, audioOnly: Boolean, cb: Progress): String?
}
