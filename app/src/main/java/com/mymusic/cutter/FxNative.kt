package com.mymusic.cutter

/** The C++ sound engine (app/src/main/cpp/mmfx.cpp). */
object FxNative {
    init {
        System.loadLibrary("mmfx")
    }

    @JvmStatic external fun configure(sampleRate: Int, channels: Int)
    @JvmStatic external fun reset()
    @JvmStatic external fun setParams(params: FloatArray)
    @JvmStatic external fun process(input: java.nio.ByteBuffer, offset: Int, frames: Int, isFloat: Boolean, output: java.nio.ByteBuffer)
    @JvmStatic external fun analyse(on: Boolean)
    @JvmStatic external fun analysisResult(): FloatArray
    @JvmStatic external fun meter(): FloatArray
    // whole-song measurement for the Auto enhancer
    @JvmStatic external fun fileAnaBegin(sampleRate: Int, channels: Int): Long
    @JvmStatic external fun fileAnaFeed(handle: Long, input: java.nio.ByteBuffer, offset: Int, frames: Int, isFloat: Boolean)
    @JvmStatic external fun fileAnaEnd(handle: Long): FloatArray
}
