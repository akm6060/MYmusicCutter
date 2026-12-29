package com.mymusic.cutter

import android.content.Context
import android.media.AudioDeviceCallback
import android.media.AudioDeviceInfo
import android.media.AudioManager
import com.arvind.akaudioplus.Nat

/**
 * Settings for the AK Audio Plus 1.3 effects (Smooth voice, AK Spatial, Viva, True Bass,
 * MP3 enhance, Clarity HD, Space 3D, Bass boost, Auto volume and its limiter).
 * The page sends the 62 numbers; the audio thread picks them up by version.
 * Ak Media Center's own 20-band equalizer runs first, so the Plus equalizer stays off.
 */
object PlusFx {
    const val N = 62
    @Volatile var p: FloatArray = defaults()
    @Volatile var ver = 1
    @Volatile var phones = 0f
    @Volatile var gr = 0f            // limiter cut, dB (for the meter)
    val ok: Boolean get() = try { Nat.OK } catch (_: Throwable) { false }

    fun defaults(): FloatArray {
        val a = FloatArray(N)
        a[1] = 20f
        a[26] = 40f; a[28] = 40f; a[30] = 40f; a[33] = 25f; a[32] = 1f; a[36] = 35f; a[38] = 40f
        a[40] = 60f; a[43] = 45f; a[44] = 60f; a[45] = 1f; a[46] = 0f; a[48] = 50f; a[50] = 50f
        a[52] = 45f; a[57] = 40f; a[55] = 35f; a[58] = 35f; a[59] = 25f
        a[60] = 1f; a[61] = 60f
        return a
    }

    fun set(arr: FloatArray) {
        val a = FloatArray(N)
        for (i in 0 until minOf(N, arr.size)) a[i] = if (arr[i].isNaN()) 0f else arr[i]
        // Ak Media Center's equalizer and preamp do this part; reverb, wide, balance, mono, DRC unused
        a[0] = 0f; a[1] = 20f; for (i in 2 until 22) a[i] = 0f
        a[22] = 0f; a[23] = 0f; a[29] = 0f; a[31] = 0f; a[37] = 0f; a[41] = 0f
        a[56] = phones
        p = a; ver++
    }

    private var watching = false
    fun watch(ctx: Context) {
        if (watching) return
        watching = true
        val am = ctx.getSystemService(Context.AUDIO_SERVICE) as AudioManager
        fun check() {
            var z = 0f
            try {
                for (d in am.getDevices(AudioManager.GET_DEVICES_OUTPUTS)) {
                    val t = d.type
                    if (t == AudioDeviceInfo.TYPE_WIRED_HEADSET || t == AudioDeviceInfo.TYPE_WIRED_HEADPHONES ||
                        t == AudioDeviceInfo.TYPE_BLUETOOTH_A2DP || t == AudioDeviceInfo.TYPE_USB_HEADSET || t == 26) z = 1f
                }
            } catch (_: Throwable) {}
            if (z != phones) { phones = z; val a = p.copyOf(); a[56] = z; p = a; ver++ }
        }
        check()
        try {
            am.registerAudioDeviceCallback(object : AudioDeviceCallback() {
                override fun onAudioDevicesAdded(a: Array<out AudioDeviceInfo>?) = check()
                override fun onAudioDevicesRemoved(a: Array<out AudioDeviceInfo>?) = check()
            }, android.os.Handler(android.os.Looper.getMainLooper()))
        } catch (_: Throwable) {}
    }
}
