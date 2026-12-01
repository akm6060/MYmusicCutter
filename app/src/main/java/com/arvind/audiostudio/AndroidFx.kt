package com.arvind.audiostudio

import android.media.audiofx.BassBoost
import android.media.audiofx.Virtualizer
import android.os.Handler
import android.os.Looper
import androidx.media3.common.Player
import androidx.media3.common.util.UnstableApi
import androidx.media3.exoplayer.ExoPlayer
import org.json.JSONObject

/**
 * Android's own Virtualizer and Bass Boost, attached to the player's sound output.
 * They work after the app's own sound engine (equalizer, studio effects, surround).
 */
@UnstableApi
class AndroidFx(private val player: ExoPlayer) {
    private val main = Handler(Looper.getMainLooper())
    private var virt: Virtualizer? = null
    private var bass: BassBoost? = null
    private var session = 0
    private var vOn = false; private var vS = 50
    private var bOn = false; private var bS = 50

    init {
        player.addListener(object : Player.Listener {
            override fun onAudioSessionIdChanged(audioSessionId: Int) { attach(audioSessionId) }
        })
        main.post { attach(player.audioSessionId) }
    }

    private fun attach(id: Int) {
        if (id == session && (virt != null || bass != null)) { apply(); return }
        free()
        session = id
        if (id == 0) return
        if (vOn) virt = try { Virtualizer(0, id) } catch (_: Throwable) { null }
        if (bOn) bass = try { BassBoost(0, id) } catch (_: Throwable) { null }
        apply()
    }

    private fun apply() {
        if (session == 0) return
        // created only when switched on, so phones whose effects misbehave are untouched while off
        if (vOn && virt == null) virt = try { Virtualizer(0, session) } catch (_: Throwable) { null }
        if (bOn && bass == null) bass = try { BassBoost(0, session) } catch (_: Throwable) { null }
        try { virt?.let { if (it.strengthSupported) it.setStrength((vS * 10).coerceIn(0, 1000).toShort()); it.enabled = vOn } } catch (_: Throwable) {}
        try { bass?.let { if (it.strengthSupported) it.setStrength((bS * 10).coerceIn(0, 1000).toShort()); it.enabled = bOn } } catch (_: Throwable) {}
        if (!vOn) { try { virt?.release() } catch (_: Throwable) {}; virt = null }
        if (!bOn) { try { bass?.release() } catch (_: Throwable) {}; bass = null }
    }

    private fun free() {
        try { virt?.release() } catch (_: Throwable) {}
        try { bass?.release() } catch (_: Throwable) {}
        virt = null; bass = null
    }

    /** {v, vs, b, bs} -> {virt, bass}: "on", "off", "none" (not on this phone) or "busy" (another app controls it). */
    fun set(json: String): String {
        val o = try { JSONObject(json) } catch (_: Exception) { JSONObject() }
        val r = java.util.concurrent.FutureTask {
            vOn = o.optBoolean("v", false); vS = o.optInt("vs", 50).coerceIn(0, 100)
            bOn = o.optBoolean("b", false); bS = o.optInt("bs", 50).coerceIn(0, 100)
            if (session == 0) session = player.audioSessionId
            apply()
            fun st(on: Boolean, e: android.media.audiofx.AudioEffect?): String = when {
                !on -> "off"; e == null -> "none"
                else -> try { if (e.hasControl() && e.enabled) "on" else "busy" } catch (_: Throwable) { "busy" }
            }
            JSONObject().put("virt", st(vOn, virt)).put("bass", st(bOn, bass)).toString()
        }
        if (Looper.myLooper() == Looper.getMainLooper()) r.run() else main.post(r)
        return try { r.get(2, java.util.concurrent.TimeUnit.SECONDS) } catch (_: Exception) { "{}" }
    }

    fun release() { main.post { free() } }
}
