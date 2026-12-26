package com.owaissseeee.godhand

import android.app.ActivityManager
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.BatteryManager
import android.os.Build
import android.os.PowerManager
import androidx.core.content.FileProvider
import org.json.JSONObject
import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.io.BufferedReader
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.io.InputStreamReader
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.zip.ZipEntry
import java.util.zip.ZipFile
import java.util.zip.ZipOutputStream

data class DeepProfileExportResult(
    val ok: Boolean,
    val zipFile: File? = null,
    val entryCount: Int = 0,
    val sizeBytes: Long = 0L,
    val message: String = ""
)

object DeepProfilerExporter {
    fun getMissingVuDumpDir(context: Context): File {
        val dir = File(context.cacheDir, "deep_prof_vu_missing")
        if (!dir.exists()) dir.mkdirs()
        return dir
    }

    private fun ensureSymbolsCsv(context: Context): File? {
        return try {
            val out = File(context.cacheDir, "godhand_functions.csv")
            if (!out.exists() || out.length() < 1024L) {
                context.assets.open("godhand_functions.csv").use { input ->
                    FileOutputStream(out).use { output ->
                        input.copyTo(output)
                    }
                }
            }
            out
        } catch (_: Throwable) {
            null
        }
    }

    private fun buildDeviceInfoJson(context: Context, settings: SettingsRepository): String {
        val j = JSONObject()
        j.put("manufacturer", Build.MANUFACTURER ?: "")
        j.put("model", Build.MODEL ?: "")
        j.put("device", Build.DEVICE ?: "")
        j.put("hardware", Build.HARDWARE ?: "")
        j.put("android_release", Build.VERSION.RELEASE ?: "")
        j.put("sdk_int", Build.VERSION.SDK_INT)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            j.put("soc_manufacturer", Build.SOC_MANUFACTURER ?: "")
            j.put("soc_model", Build.SOC_MODEL ?: "")
        }
        j.put("supported_abis", Build.SUPPORTED_ABIS?.joinToString(",") ?: "")
        j.put("cpu_cores", Runtime.getRuntime().availableProcessors())
        j.put("device_tier", SettingsRepository.deviceTier)
        j.put("is_potato_detected", SettingsRepository.isCortexA53OrPotato)

        try {
            val am = context.getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager
            val mi = ActivityManager.MemoryInfo()
            am.getMemoryInfo(mi)
            j.put("ram_total_mb", mi.totalMem / (1024L * 1024L))
            j.put("ram_avail_mb", mi.availMem / (1024L * 1024L))
            j.put("low_memory", mi.lowMemory)
        } catch (_: Throwable) {}

        try {
            val pm = context.getSystemService(Context.POWER_SERVICE) as PowerManager
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                j.put("thermal_status", pm.currentThermalStatus)
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                val headroom = pm.getThermalHeadroom(30)
                if (!headroom.isNaN()) j.put("thermal_headroom_30s", headroom.toDouble())
            }
        } catch (_: Throwable) {}

        try {
            val bm = context.getSystemService(Context.BATTERY_SERVICE) as BatteryManager
            val batIntent = context.registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
            if (batIntent != null) {
                val temp = batIntent.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, -1)
                val level = batIntent.getIntExtra(BatteryManager.EXTRA_LEVEL, -1)
                val status = batIntent.getIntExtra(BatteryManager.EXTRA_STATUS, -1)
                if (temp >= 0) j.put("battery_temp_c", temp / 10.0)
                if (level >= 0) j.put("battery_pct", level)
                j.put("charging", status == BatteryManager.BATTERY_STATUS_CHARGING || status == BatteryManager.BATTERY_STATUS_FULL)
            }
            j.put("battery_current_ua", bm.getIntProperty(BatteryManager.BATTERY_PROPERTY_CURRENT_NOW))
        } catch (_: Throwable) {}

        val s = JSONObject()
        val resScaleLabel = when (settings.resolutionIdx) {
            0 -> "0.5x"
            1 -> "0.75x"
            2 -> "1.0x"
            3 -> "2.0x"
            4 -> "3.0x"
            5 -> "4.0x"
            else -> "custom"
        }
        s.put("renderer_idx", settings.rendererIdx)
        s.put("renderer_label", when (settings.rendererIdx) { 0 -> "Vulkan"; 1 -> "OpenGL ES"; else -> "Auto" })
        s.put("resolution_idx", settings.resolutionIdx)
        s.put("resolution_scale", resScaleLabel)
        s.put("aspect_idx", settings.aspectIdx)
        s.put("fps_idx", settings.fpsIdx)
        s.put("fps_mode", if (settings.fpsIdx == 1) "60 FPS" else "30 FPS")
        s.put("frameskip_idx", settings.frameskipIdx)
        s.put("ultra_potato", settings.ultraPotatoMode)
        s.put("cas_mode", settings.casModeIdx)
        s.put("cas_sharpness", settings.casSharpness)
        s.put("fxaa", settings.fxaaEnabled)
        s.put("texture_filtering", settings.textureFilteringIdx)
        s.put("blending", settings.blendingIdx)
        s.put("character_detail", settings.characterDetailEnabled)
        s.put("smoke_filter", settings.smokeFilterIdx)
        s.put("dev_max_queued_jobs", settings.devMaxQueuedJobs)
        s.put("dev_max_queued_gif_kb", settings.devMaxQueuedGifKb)
        s.put("dev_disable_native_audio_hle", settings.devDisableNativeAudioHle)
        s.put("deep_prof_enabled", settings.deepProfilerEnabled)
        s.put("deep_prof_flags", settings.deepProfilerFlags())
        j.put("settings", s)
        return j.toString(2)
    }

    private fun writeFilteredLogcat(outFile: File) {
        try {
            val proc = Runtime.getRuntime().exec(arrayOf("logcat", "-d", "-t", "5000"))
            val tags = listOf("GodHand", "pcsx2", "gs-signal", "spu2-silence", "vulkan", "GLES", "EGL", "Adreno", "Mali", "PowerVR", "DEBUG", "AndroidRuntime", "FATAL", "recomp")
            val sb = StringBuilder(32768)
            BufferedReader(InputStreamReader(proc.inputStream)).use { reader ->
                var line: String?
                while (reader.readLine().also { line = it } != null) {
                    val l = line ?: continue
                    if (tags.any { l.contains(it, ignoreCase = true) }) {
                        sb.append(l).append('\n')
                    }
                }
            }
            proc.waitFor()
            outFile.writeText(if (sb.isNotEmpty()) sb.toString() else "[No matching logcat lines]\n")
        } catch (e: Throwable) {
            outFile.writeText("[logcat capture error: ${e.message}]\n")
        }
    }

    private fun chooseExportDir(context: Context): File {
        try {
            val downloads = File("/storage/emulated/0/Download/GodHand_Profiles")
            if (!downloads.exists()) downloads.mkdirs()
            if (downloads.exists() && downloads.isDirectory && downloads.canWrite()) {
                return downloads
            }
        } catch (_: Throwable) {}
        val ext = context.getExternalFilesDir("Profiles") ?: File(context.filesDir, "Profiles")
        if (!ext.exists()) ext.mkdirs()
        return ext
    }

    private fun addFileToZip(zos: ZipOutputStream, file: File, entryName: String): Int {
        if (!file.exists() || !file.isFile) return 0
        val normalized = entryName.replace('\\', '/').trimStart('/')
        zos.putNextEntry(ZipEntry(normalized))
        BufferedInputStream(FileInputStream(file)).use { bis ->
            val buf = ByteArray(16384)
            var n: Int
            while (bis.read(buf).also { n = it } != -1) {
                if (n > 0) zos.write(buf, 0, n)
            }
        }
        zos.closeEntry()
        return 1
    }

    private fun addDirToZip(zos: ZipOutputStream, baseDir: File, currentDir: File): Int {
        val children = currentDir.listFiles() ?: return 0
        var count = 0
        for (child in children) {
            if (child.isDirectory) {
                count += addDirToZip(zos, baseDir, child)
            } else if (child.isFile) {
                val rel = baseDir.toURI().relativize(child.toURI()).path
                count += addFileToZip(zos, child, rel)
            }
        }
        return count
    }

    fun export(context: Context, settings: SettingsRepository): DeepProfileExportResult {
        val ts = SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(Date())
        val safeModel = (Build.MODEL ?: "android").replace(Regex("[^A-Za-z0-9_-]"), "_").take(24)
        val stagingDir = File(context.cacheDir, "deep_prof_staging_$ts")
        return try {
            if (stagingDir.exists()) stagingDir.deleteRecursively()
            stagingDir.mkdirs()

            try { GodHandCrashHelper.syncOsExitReasons(context) } catch (_: Throwable) {}

            val symbolsFile = ensureSymbolsCsv(context)
            val logcatFile = File(stagingDir, "logcat.txt")
            writeFilteredLogcat(logcatFile)

            val crashFile = File(stagingDir, "crash_log.txt")
            val crashText = try { NativeBridge.getCrashLog() } catch (_: Throwable) { null }
            if (!crashText.isNullOrBlank()) {
                crashFile.writeText(crashText)
            }

            val spikeFile = File(stagingDir, "session_spikes.log")
            val spikeText = try { NativeBridge.getSessionSpikeLog() } catch (_: Throwable) { null }
            if (!spikeText.isNullOrBlank()) {
                spikeFile.writeText(spikeText)
            }

            NativeBridge.setDeepProfilerMissingVuDir(getMissingVuDumpDir(context).absolutePath)
            val deviceJson = buildDeviceInfoJson(context, settings)

            val ok = NativeBridge.exportDeepProfile(
                stagingDir.absolutePath,
                deviceJson,
                symbolsFile?.absolutePath ?: "",
                logcatFile.absolutePath,
                if (spikeFile.exists()) spikeFile.absolutePath else "",
                if (crashFile.exists()) crashFile.absolutePath else ""
            )
            if (!ok) {
                return DeepProfileExportResult(false, message = "Native deep profile export returned false.")
            }

            val exportDir = chooseExportDir(context)
            val zipFile = File(exportDir, "godhand_profile_${ts}_${safeModel}.zip")
            var writtenEntries = 0
            ZipOutputStream(BufferedOutputStream(FileOutputStream(zipFile))).use { zos ->
                zos.setLevel(6)
                writtenEntries = addDirToZip(zos, stagingDir, stagingDir)
            }

            // Integrity check: verify ZIP opens cleanly and contains expected entries
            var verifiedEntries = 0
            if (zipFile.exists() && zipFile.length() > 22L) {
                ZipFile(zipFile).use { zf ->
                    verifiedEntries = zf.size()
                }
            }
            if (verifiedEntries == 0 || verifiedEntries != writtenEntries) {
                return DeepProfileExportResult(
                    false,
                    zipFile = zipFile,
                    message = "ZIP verification failed (written=$writtenEntries, verified=$verifiedEntries)."
                )
            }

            try {
                val clip = ClipData.newPlainText("GodHandDeepProfilePath", zipFile.absolutePath)
                (context.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager).setPrimaryClip(clip)
            } catch (_: Throwable) {}

            DeepProfileExportResult(
                ok = true,
                zipFile = zipFile,
                entryCount = verifiedEntries,
                sizeBytes = zipFile.length(),
                message = "Exported $verifiedEntries files (${zipFile.length() / 1024} KB) to ${zipFile.absolutePath}"
            )
        } catch (e: Throwable) {
            DeepProfileExportResult(false, message = "Export error: ${e.message}")
        } finally {
            try { stagingDir.deleteRecursively() } catch (_: Throwable) {}
        }
    }

    fun shareZip(context: Context, zipFile: File): Boolean {
        return try {
            if (!zipFile.exists()) return false
            val uri = FileProvider.getUriForFile(context, "${context.packageName}.fileprovider", zipFile)
            val intent = Intent(Intent.ACTION_SEND).apply {
                type = "application/zip"
                putExtra(Intent.EXTRA_STREAM, uri)
                putExtra(Intent.EXTRA_SUBJECT, "GodHandAndroid Deep Profile: ${zipFile.name}")
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
            }
            context.startActivity(Intent.createChooser(intent, "Share Deep Profile ZIP"))
            true
        } catch (_: Throwable) {
            false
        }
    }
}

