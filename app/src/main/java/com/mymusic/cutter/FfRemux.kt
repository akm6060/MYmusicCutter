package com.mymusic.cutter

/** FFmpeg packet-level stream copy (see remux.cpp). Not available if the library could not be loaded. */
object FfRemux {
    interface Progress { fun progress(p: Double): Boolean }
    val ok: Boolean = try { System.loadLibrary("akremux"); true } catch (_: Throwable) { false }
    /** ranges: start,end pairs in microseconds (end -1 = to the end). Returns null when done, else the reason. */
    @JvmStatic external fun run(inFd: Int, outFd: Int, format: String, ranges: LongArray, audioOnly: Boolean, cb: Progress): String?
}
