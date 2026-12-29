package com.arvind.akaudioplus;

import java.nio.ByteBuffer;

/** AK Audio Plus 1.3 sound engine (libakplus.so), used unchanged for its sound. */
public final class Nat {
    public static native void curve(float[] g, int n, float[] out);
    public static native void dspFree(long h);
    public static native float dspGr(long h);
    public static native long dspNew(int rate);
    public static native void dspRun(long h, float[] buf, int frames);
    public static native void dspSet(long h, float[] p);
    public static native void dspSpec(long h, float[] out);
    public static native int srcAvail(long h);
    public static native void srcClear(long h);
    public static native void srcConfig(long h, double inRate, double speed, double pitch);
    public static native void srcEos(long h);
    public static native void srcFeed(long h, ByteBuffer b, int off, int size, int ch, int enc, int skip);
    public static native void srcFree(long h);
    public static native long srcNew(int outRate);
    public static native double srcPos(long h);
    public static native int srcRead(long h, float[] out, int frames);

    public static final boolean OK;
    static {
        boolean ok = false;
        try { System.loadLibrary("akplus"); ok = true; } catch (Throwable t) { ok = false; }
        OK = ok;
    }
    private Nat() {}
}
