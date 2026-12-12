package com.mymusic.cutter

import android.app.RecoverableSecurityException
import android.content.ContentUris
import android.content.ContentValues
import android.media.MediaScannerConnection
import android.net.Uri
import android.os.Build
import android.provider.DocumentsContract
import android.provider.MediaStore
import android.webkit.JavascriptInterface
import android.webkit.WebView
import org.json.JSONObject
import java.io.File

/**
 * Renames or deletes the real file behind a playlist item (the phone's own storage, not only the list).
 * Files the app made itself are changed at once; for other files Android shows its own "Allow" box first
 * (Android 10 and newer), then the change is made.
 */
class FileEdit(private val activity: MainActivity, private val webView: WebView) {
    companion object { const val REQ = 4120 }

    private class Pending(val job: Int, val op: String, val key: String, val newName: String, val uri: Uri)
    private var pending: Pending? = null

    private fun reply(job: Int, o: JSONObject) {
        webView.post { webView.evaluateJavascript("window.__mmEditDone&&window.__mmEditDone($job,$o)", null) }
    }

    /** file:// path → MediaStore item; content:// → as it is */
    private fun resolve(key: String): Pair<Uri?, File?> {
        val u = Uri.parse(key)
        if (u.scheme == "content") return u to null
        val path = if (u.scheme == "file") u.path else if (key.startsWith("/")) key else null
        path ?: return null to null
        val f0 = File(path)
        val f = try { f0.canonicalFile } catch (_: Exception) { f0 }
        fun look(): Uri? {
            var ms: Uri? = null
            try {
                // Android's "Allow" box only accepts items of the audio / video / image / download lists, not the general file list
                val cols = ArrayList<Uri>().apply {
                    add(MediaStore.Audio.Media.EXTERNAL_CONTENT_URI); add(MediaStore.Video.Media.EXTERNAL_CONTENT_URI); add(MediaStore.Images.Media.EXTERNAL_CONTENT_URI)
                    if (Build.VERSION.SDK_INT >= 29) add(MediaStore.Downloads.EXTERNAL_CONTENT_URI)
                    add(MediaStore.Files.getContentUri("external"))
                }
                val names = LinkedHashSet<String>().apply { add(f.absolutePath); add(f0.absolutePath)
                    add(f.absolutePath.replaceFirst("/sdcard/", "/storage/emulated/0/")); add(f.absolutePath.replaceFirst("/storage/self/primary/", "/storage/emulated/0/")) }
                outer@ for (vol in cols) for (n in names) {
                    try {
                        activity.contentResolver.query(vol, arrayOf(MediaStore.MediaColumns._ID), MediaStore.MediaColumns.DATA + "=?", arrayOf(n), null)?.use { c ->
                            if (c.moveToFirst()) ms = ContentUris.withAppendedId(vol, c.getLong(0))
                        }
                    } catch (_: Exception) {}
                    if (ms != null) break@outer
                }
            } catch (_: Exception) {}
            return ms
        }
        var ms = look()
        if (ms == null && Build.VERSION.SDK_INT >= 29 && f.exists()) {
            // not in the phone's media list yet: ask Android to add it, then use the item it gives back
            val lock = java.util.concurrent.CountDownLatch(1); var got: Uri? = null
            try { MediaScannerConnection.scanFile(activity, arrayOf(f.absolutePath), null) { _, u -> got = u; lock.countDown() } } catch (_: Exception) { lock.countDown() }
            try { lock.await(6, java.util.concurrent.TimeUnit.SECONDS) } catch (_: Exception) {}
            ms = look() ?: got
        }
        return ms to f
    }

    @JavascriptInterface
    fun rename(key: String, newName: String, job: Int) {
        Thread { run(Pending(job, "rename", key, newName.trim(), Uri.EMPTY), false) }.start()
    }

    @JavascriptInterface
    fun delete(key: String, job: Int) {
        Thread { run(Pending(job, "delete", key, "", Uri.EMPTY), false) }.start()
    }

    private fun run(p: Pending, afterAllow: Boolean) {
        val out = JSONObject().put("op", p.op)
        try {
            val (ms, file) = resolve(p.key)
            val src = Uri.parse(p.key)
            // files picked through the Documents screen
            if (src.scheme == "content" && Build.VERSION.SDK_INT >= 19 && DocumentsContract.isDocumentUri(activity, src)) {
                if (p.op == "delete") { val ok = DocumentsContract.deleteDocument(activity.contentResolver, src); reply(p.job, out.put("ok", ok)); return }
                val nu = DocumentsContract.renameDocument(activity.contentResolver, src, p.newName)
                reply(p.job, out.put("ok", nu != null).put("key", (nu ?: src).toString()).put("name", p.newName)); return
            }
            // first the plain way (works on Android 9 and older, and for files the app may change directly)
            if (file != null && file.exists() && !afterAllow) {
                if (p.op == "delete") {
                    if (file.isFile && file.delete()) { scan(file.absolutePath); reply(p.job, out.put("ok", true)); return }
                } else {
                    val dest = File(file.parentFile, p.newName)
                    if (dest.exists()) { reply(p.job, out.put("ok", false).put("error", "A file with that name already exists.")); return }
                    if (file.renameTo(dest)) {
                        scan(file.absolutePath); scan(dest.absolutePath)
                        reply(p.job, out.put("ok", true).put("key", Uri.fromFile(dest).toString()).put("name", p.newName)); return
                    }
                }
            }
            // Android 9 and older: plain files
            if (Build.VERSION.SDK_INT < 29 && file != null) {
                if (p.op == "delete") {
                    val ok = file.delete(); if (ok) scan(file.absolutePath)
                    reply(p.job, out.put("ok", ok)); return
                }
                val dest = File(file.parentFile, p.newName)
                if (dest.exists()) { reply(p.job, out.put("ok", false).put("error", "A file with that name already exists.")); return }
                val ok = file.renameTo(dest); if (ok) { scan(file.absolutePath); scan(dest.absolutePath) }
                reply(p.job, out.put("ok", ok).put("key", Uri.fromFile(dest).toString()).put("name", p.newName)); return
            }
            val target = ms ?: (if (src.scheme == "content") src else null)
            if (target == null) { reply(p.job, out.put("ok", false).put("error", "This file cannot be found in the phone's media list.")); return }
            try {
                if (p.op == "delete") {
                    val n = activity.contentResolver.delete(target, null, null)
                    reply(p.job, out.put("ok", n > 0 || (file != null && !file.exists()))); return
                }
                val n = activity.contentResolver.update(target, ContentValues().apply { put(MediaStore.MediaColumns.DISPLAY_NAME, p.newName) }, null, null)
                val newKey = if (file != null) Uri.fromFile(File(file.parentFile, p.newName)).toString() else target.toString()
                val moved = file != null && !file.exists() && File(file.parentFile, p.newName).exists()
                reply(p.job, out.put("ok", n > 0 || moved).put("key", newKey).put("name", p.newName)); return
            } catch (se: SecurityException) {
                if (afterAllow) throw se
                // ask Android for permission to change this one file (its own "Allow" box)
                val sender = when {
                    Build.VERSION.SDK_INT >= 30 && p.op == "delete" -> MediaStore.createDeleteRequest(activity.contentResolver, listOf(target)).intentSender
                    Build.VERSION.SDK_INT >= 30 -> MediaStore.createWriteRequest(activity.contentResolver, listOf(target)).intentSender
                    Build.VERSION.SDK_INT == 29 && se is RecoverableSecurityException -> se.userAction.actionIntent.intentSender
                    else -> throw se
                }
                pending = Pending(p.job, p.op, p.key, p.newName, target)
                activity.runOnUiThread {
                    try { activity.startIntentSenderForResult(sender, REQ, null, 0, 0, 0) }
                    catch (e: Exception) { pending = null; reply(p.job, JSONObject().put("op", p.op).put("ok", false).put("error", "Android did not allow the change.")) }
                }
            }
        } catch (e: Exception) {
            reply(p.job, out.put("ok", false).put("error", e.message ?: "The file could not be changed."))
        }
    }

    /** the answer from Android's "Allow" box */
    fun onResult(resultCode: Int) {
        val p = pending ?: return; pending = null
        if (resultCode != android.app.Activity.RESULT_OK) { reply(p.job, JSONObject().put("op", p.op).put("ok", false).put("cancelled", true)); return }
        // Android 11+: the delete box already deleted the file
        if (p.op == "delete" && Build.VERSION.SDK_INT >= 30) { reply(p.job, JSONObject().put("op", "delete").put("ok", true)); return }
        Thread { run(p, true) }.start()
    }

    private fun scan(path: String) {
        try { MediaScannerConnection.scanFile(activity, arrayOf(path), null, null) } catch (_: Exception) {}
    }

}
