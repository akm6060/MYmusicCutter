package com.mymusic.cutter

import android.content.Intent
import android.content.pm.PackageManager
import android.media.MediaScannerConnection
import android.net.Uri
import android.os.Build
import android.os.Environment
import android.provider.Settings
import android.webkit.JavascriptInterface
import android.webkit.WebView
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.util.concurrent.Executors

/**
 * Full file manager actions for the app's own browser: rename, delete to a recycle bin (restore / delete forever),
 * copy, move, new folder. Works on real files, so on Android 11+ it needs "All files access"
 * (on Android 10 and older: the storage permission). Answers go to window.__opsDone(job, result).
 *
 * Recycle bin: a hidden folder ".AKMediaBin" at the top of the same storage (phone or SD card), so a delete is
 * only a quick move. Each item is stored as "<id>__<name>" and listed in ".AKMediaBin/index.json" with its
 * original place, so it can be put back exactly there.
 */
class FileOps(private val activity: MainActivity, private val webView: WebView) {
    private val exec = Executors.newSingleThreadExecutor()

    private fun reply(job: Int, o: JSONObject) {
        webView.post { webView.evaluateJavascript("window.__opsDone&&window.__opsDone($job,$o)", null) }
    }

    @JavascriptInterface
    fun hasAll(): Boolean = when {
        Build.VERSION.SDK_INT >= 30 -> Environment.isExternalStorageManager()
        else -> activity.checkSelfPermission(android.Manifest.permission.WRITE_EXTERNAL_STORAGE) == PackageManager.PERMISSION_GRANTED
    }

    @JavascriptInterface
    fun requestAll() {
        activity.runOnUiThread {
            try {
                if (Build.VERSION.SDK_INT >= 30) {
                    try {
                        activity.startActivity(Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, Uri.parse("package:" + activity.packageName)))
                    } catch (_: Exception) {
                        activity.startActivity(Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION))
                    }
                } else {
                    activity.requestPermissions(arrayOf(android.Manifest.permission.WRITE_EXTERNAL_STORAGE, android.Manifest.permission.READ_EXTERNAL_STORAGE), 4130)
                }
            } catch (_: Exception) {}
        }
    }

    private fun scan(vararg paths: String) {
        try { MediaScannerConnection.scanFile(activity, paths, null, null) } catch (_: Exception) {}
    }

    private fun scanTree(f: File) {
        val list = ArrayList<String>()
        fun walk(x: File) { if (x.isDirectory) x.listFiles()?.forEach { walk(it) } else list.add(x.absolutePath); if (list.size > 2000) return }
        walk(f); if (list.isNotEmpty()) scan(*list.toTypedArray())
    }

    private fun need(job: Int): Boolean {
        if (hasAll()) return true
        reply(job, JSONObject().put("ok", false).put("needAll", true).put("error", "Allow \"All files access\" for Ak Media Center first."))
        return false
    }

    // ------------------------------------------------------------------ rename / new folder

    @JavascriptInterface
    fun rename(path: String, newName: String, job: Int) {
        exec.execute {
            val o = JSONObject()
            try {
                if (!need(job)) return@execute
                val f = File(path); val n = newName.trim()
                require(n.isNotEmpty() && !n.contains('/')) { "That name cannot be used." }
                val dest = File(f.parentFile, n)
                if (dest.exists() && !dest.absolutePath.equals(f.absolutePath, true)) throw IllegalStateException("A file with that name already exists.")
                val ok = f.renameTo(dest)
                if (ok) { if (dest.isDirectory) { scan(f.absolutePath); scanTree(dest) } else scan(f.absolutePath, dest.absolutePath) }
                reply(job, o.put("ok", ok).put("path", dest.absolutePath).put("name", n).apply { if (!ok) put("error", "Android did not allow the rename.") })
            } catch (e: Exception) { reply(job, o.put("ok", false).put("error", e.message ?: "Could not rename.")) }
        }
    }

    @JavascriptInterface
    fun mkdir(parent: String, name: String, job: Int) {
        exec.execute {
            try {
                if (!need(job)) return@execute
                val d = File(parent, name.trim())
                if (d.exists()) throw IllegalStateException("That folder already exists.")
                reply(job, JSONObject().put("ok", d.mkdirs()).put("path", d.absolutePath))
            } catch (e: Exception) { reply(job, JSONObject().put("ok", false).put("error", e.message ?: "Could not make the folder.")) }
        }
    }

    // ------------------------------------------------------------------ recycle bin

    private fun volumeRoot(f: File): File {
        val p = f.absolutePath
        val m = Regex("^(/storage/emulated/\\d+|/storage/[^/]+|/mnt/[^/]+/[^/]+)").find(p)
        return File(m?.value ?: Environment.getExternalStorageDirectory().absolutePath)
    }

    // Recycle bin shared with the built-in AK FileManager: "<storage>/.AKRecycle/<id>" plus a ".index" file with one
    // line per item: id <tab> original path <tab> time. Items deleted here show in AK FileManager's bin and the other way round.
    private fun binDir(root: File) = File(root, ".AKRecycle").also { if (!it.exists()) { it.mkdirs(); try { File(it, ".nomedia").createNewFile() } catch (_: Exception) {} } }
    private fun readBinIndex(bin: File): LinkedHashMap<String, Array<String>> {
        val m = LinkedHashMap<String, Array<String>>()
        try { File(bin, ".index").forEachLine { l -> val p = l.split('\t'); if (p.size >= 3) m[p[0]] = arrayOf(p[1], p[2]) } } catch (_: Exception) {}
        return m
    }
    private fun writeBinIndex(bin: File, m: Map<String, Array<String>>) {
        File(bin, ".index").writeText(m.entries.joinToString("") { it.key + "\t" + it.value[0] + "\t" + it.value[1] + "\n" })
    }

    private fun roots(): List<File> {
        val out = LinkedHashSet<String>()
        out.add(Environment.getExternalStorageDirectory().absolutePath)
        File("/storage").listFiles()?.forEach { if (it.isDirectory && it.name != "emulated" && it.name != "self" && it.canRead()) out.add(it.absolutePath) }
        return out.map { File(it) }
    }

    private fun sizeOf(f: File): Long = if (f.isDirectory) (f.listFiles()?.sumOf { sizeOf(it) } ?: 0L) else f.length()

    /** Moves files/folders into the recycle bin. */
    @JavascriptInterface
    fun trash(pathsJson: String, job: Int) {
        exec.execute {
            val done = JSONArray(); val failed = JSONArray()
            try {
                if (!need(job)) return@execute
                val a = JSONArray(pathsJson)
                for (i in 0 until a.length()) {
                    val f = File(a.getString(i))
                    try {
                        val bin = binDir(volumeRoot(f))
                        if (f.absolutePath.startsWith(bin.absolutePath)) throw IllegalStateException("already in the bin")
                        val id = System.currentTimeMillis().toString() + "_" + Integer.toHexString(java.util.Random().nextInt(1048575))
                        val dest = File(bin, id)
                        var ok = f.renameTo(dest)
                        if (!ok) { ok = copyAny(f, dest) && deleteAny(f) }
                        if (!ok) throw IllegalStateException("Android did not allow it")
                        java.io.FileOutputStream(File(bin, ".index"), true).use { it.write((id + "\t" + f.absolutePath + "\t" + System.currentTimeMillis() + "\n").toByteArray()) }
                        scan(f.absolutePath)
                        done.put(f.absolutePath)
                    } catch (e: Exception) { failed.put(f.name + ": " + (e.message ?: "error")) }
                }
                reply(job, JSONObject().put("ok", done.length() > 0).put("done", done).put("failed", failed))
            } catch (e: Exception) { reply(job, JSONObject().put("ok", false).put("error", e.message ?: "Could not delete.")) }
        }
    }

    /** Deletes files for good (no bin). */
    @JavascriptInterface
    fun deleteForever(pathsJson: String, job: Int) {
        exec.execute {
            val done = JSONArray(); val failed = JSONArray()
            if (!need(job)) return@execute
            val a = JSONArray(pathsJson)
            for (i in 0 until a.length()) {
                val f = File(a.getString(i))
                if (deleteAny(f)) { scan(f.absolutePath); done.put(f.absolutePath) } else failed.put(f.name)
            }
            reply(job, JSONObject().put("ok", done.length() > 0).put("done", done).put("failed", failed))
        }
    }

    @JavascriptInterface
    fun binList(job: Int) {
        exec.execute {
            val all = JSONArray()
            try {
                for (r in roots()) {
                    val bin = File(r, ".AKRecycle"); if (!bin.isDirectory) continue
                    val idx = readBinIndex(bin)
                    for (f in bin.listFiles() ?: emptyArray()) {
                        if (f.name == ".index" || f.name == ".nomedia") continue
                        val e = idx[f.name]; val orig = e?.get(0) ?: File(r, f.name).absolutePath
                        all.put(JSONObject().put("id", r.absolutePath + "|" + f.name).put("name", orig.substringAfterLast('/')).put("orig", orig)
                            .put("time", e?.get(1)?.toLongOrNull() ?: f.lastModified()).put("size", sizeOf(f)).put("dir", f.isDirectory).put("bin", f.absolutePath))
                    }
                }
            } catch (_: Exception) {}
            reply(job, JSONObject().put("ok", true).put("items", all))
        }
    }

    /** ids ("<storage>|<id>"): put back (restore=true) or delete for good. */
    @JavascriptInterface
    fun binAction(idsJson: String, restore: Boolean, job: Int) {
        exec.execute {
            if (!need(job)) return@execute
            val ids = JSONArray(idsJson).let { a -> (0 until a.length()).map { a.getString(it) }.toSet() }
            var n = 0; val failed = JSONArray()
            for (r in roots()) {
                val bin = File(r, ".AKRecycle"); if (!bin.isDirectory) continue
                val idx = readBinIndex(bin); var changed = false
                for (f in bin.listFiles() ?: emptyArray()) {
                    if (r.absolutePath + "|" + f.name !in ids) continue
                    val orig = idx[f.name]?.get(0) ?: File(r, f.name).absolutePath
                    val ok = if (restore) {
                        var dest = File(orig); dest.parentFile?.mkdirs()
                        if (dest.exists()) { val dot = dest.name.lastIndexOf('.'); val b = if (dot > 0) dest.name.substring(0, dot) else dest.name; val e = if (dot > 0) dest.name.substring(dot) else ""; var k = 2; while (File(dest.parentFile, "$b ($k)$e").exists()) k++; dest = File(dest.parentFile, "$b ($k)$e") }
                        (f.renameTo(dest) || (copyAny(f, dest) && deleteAny(f))).also { if (it) { if (dest.isDirectory) scanTree(dest) else scan(dest.absolutePath) } }
                    } else deleteAny(f)
                    if (ok) { n++; idx.remove(f.name); changed = true } else failed.put(orig.substringAfterLast('/'))
                }
                if (changed) writeBinIndex(bin, idx)
            }
            reply(job, JSONObject().put("ok", n > 0).put("count", n).put("failed", failed))
        }
    }

    /** Opens the built-in AK FileManager (all its features: encryption, bin, cloud, FTP, zip, search...). */
    @JavascriptInterface
    fun openFileManager() {
        try { activity.startActivity(android.content.Intent().setClassName(activity.packageName, "com.ak.filemanager.MainActivity").addFlags(android.content.Intent.FLAG_ACTIVITY_NEW_TASK)) } catch (_: Exception) {}
    }

    // ------------------------------------------------------------------ copy / move

    @JavascriptInterface
    fun paste(pathsJson: String, destDir: String, move: Boolean, job: Int) {
        exec.execute {
            if (!need(job)) return@execute
            val a = JSONArray(pathsJson); var n = 0; val failed = JSONArray()
            val dd = File(destDir)
            for (i in 0 until a.length()) {
                val f = File(a.getString(i))
                try {
                    if (dd.absolutePath.startsWith(f.absolutePath + "/") || dd.absolutePath == f.absolutePath) throw IllegalStateException("cannot go inside itself")
                    var dest = File(dd, f.name)
                    if (dest.absolutePath == f.absolutePath) { if (move) { n++; continue } }
                    if (dest.exists()) { val dot = f.name.lastIndexOf('.'); val b = if (dot > 0 && !f.isDirectory) f.name.substring(0, dot) else f.name; val e = if (dot > 0 && !f.isDirectory) f.name.substring(dot) else ""; var k = 2; while (File(dd, "$b ($k)$e").exists()) k++; dest = File(dd, "$b ($k)$e") }
                    val ok = if (move) (f.renameTo(dest) || (copyAny(f, dest) && deleteAny(f))) else copyAny(f, dest)
                    if (!ok) throw IllegalStateException("not allowed")
                    if (move) scan(f.absolutePath)
                    if (dest.isDirectory) scanTree(dest) else scan(dest.absolutePath)
                    n++
                    reply(-job, JSONObject().put("progress", n).put("of", a.length()))
                } catch (e: Exception) { failed.put(f.name + ": " + (e.message ?: "error")) }
            }
            reply(job, JSONObject().put("ok", n > 0).put("count", n).put("failed", failed))
        }
    }

    private fun copyAny(src: File, dest: File): Boolean = try {
        if (src.isDirectory) { dest.mkdirs(); (src.listFiles() ?: emptyArray()).all { copyAny(it, File(dest, it.name)) } }
        else { src.inputStream().use { i -> dest.outputStream().use { o -> i.copyTo(o, 1 shl 16) } }; dest.setLastModified(src.lastModified()); true }
    } catch (_: Exception) { false }

    private fun deleteAny(f: File): Boolean = if (f.isDirectory) { (f.listFiles() ?: emptyArray()).forEach { deleteAny(it) }; f.delete() } else f.delete() || !f.exists()
}
