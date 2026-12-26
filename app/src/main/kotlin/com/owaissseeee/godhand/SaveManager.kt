package com.owaissseeee.godhand

import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.Environment
import android.provider.OpenableColumns
import android.util.Log
import androidx.core.content.FileProvider
import java.io.*
import java.text.SimpleDateFormat
import java.util.*
import java.util.zip.ZipEntry
import java.util.zip.ZipInputStream
import java.util.zip.ZipOutputStream

object SaveManager {

    private const val TAG = "SaveManager"

    data class SaveInfo(
        val folderName: String,
        val lastModified: Long,
        val totalBytes: Long,
        val fileCount: Int,
        val path: String,
        val isRawMemoryCard: Boolean = false
    )

    private val SAVE_FOLDER_PREFIXES = listOf(
        "BASLUS-21503", "BISLPM-66303", "BESLES-54460", "SLUS-21503", "BASLUS", "BISLPM", "BESLES"
    )

    fun getMemoryCardRoots(context: Context): List<File> {
        val list = mutableListOf<File>()
        list.add(context.filesDir)
        list.add(File(context.filesDir, "godhand_cache"))
        list.add(File(context.filesDir, "godhand_cache/mc0"))
        list.add(File(context.filesDir, "mc0"))
        list.add(File(context.filesDir, "memcards"))
        list.add(File(context.filesDir, "memcards/mc0"))
        context.getExternalFilesDir(null)?.let {
            list.add(it)
            list.add(File(it, "godhand_cache"))
            list.add(File(it, "godhand_cache/mc0"))
            list.add(File(it, "mc0"))
            list.add(File(it, "memcards"))
        }
        list.add(File("/sdcard/Download/God Hand (USA)"))
        list.add(File("/sdcard/godhand_cache"))
        list.add(File("/sdcard/Download/GodHand_Saves"))
        return list.distinct()
    }

    fun findMemoryCardFiles(context: Context): List<File> {
        val result = mutableListOf<File>()
        for (root in getMemoryCardRoots(context)) {
            if (!root.exists() || !root.isDirectory) continue
            root.listFiles()?.forEach { file ->
                if (file.isFile && (file.name.equals("Mcd001.ps2", ignoreCase = true) ||
                                    file.name.equals("Mcd002.ps2", ignoreCase = true) ||
                                    file.name.endsWith(".ps2", ignoreCase = true))) {
                    result.add(file)
                }
            }
        }
        return result.distinctBy { it.absolutePath }
    }

    fun findGodHandSaveFolders(context: Context): List<File> {
        val result = mutableListOf<File>()
        for (root in getMemoryCardRoots(context)) {
            if (!root.exists() || !root.isDirectory) continue
            root.listFiles()?.forEach { file ->
                if (file.isDirectory) {
                    val name = file.name
                    val isSaveDir = SAVE_FOLDER_PREFIXES.any { name.startsWith(it, ignoreCase = true) } ||
                                    File(file, "icon.sys").exists() ||
                                    File(file, "BASLUS-21503").exists()
                    if (isSaveDir) {
                        result.add(file)
                    }
                }
            }
        }
        return result.distinctBy { it.absolutePath }
    }

    fun getActiveSaveInfo(context: Context): SaveInfo? {
        // MemoryCard.cpp reads directly from filesDir/godhand_cache/<FOLDER>/* (mcRoot).
        // Always prioritize that active directory so stray Mcd001.ps2 copies never mask it.
        val mcRoot = File(context.filesDir, "godhand_cache")
        val activeDir = mcRoot.listFiles()?.firstOrNull { file ->
            file.isDirectory && (
                SAVE_FOLDER_PREFIXES.any { file.name.startsWith(it, ignoreCase = true) } ||
                    File(file, "icon.sys").exists()
                )
        }
        if (activeDir != null) {
            var totalBytes = 0L
            var count = 0
            activeDir.walkTopDown().forEach { f ->
                if (f.isFile) {
                    totalBytes += f.length()
                    count++
                }
            }
            if (count > 0) {
                return SaveInfo(
                    folderName = activeDir.name,
                    lastModified = activeDir.lastModified(),
                    totalBytes = totalBytes,
                    fileCount = count,
                    path = activeDir.absolutePath,
                    isRawMemoryCard = false
                )
            }
        }

        val folders = findGodHandSaveFolders(context)
        val newestFolder = folders.maxByOrNull { it.lastModified() }
        if (newestFolder != null) {
            var totalBytes = 0L
            var count = 0
            newestFolder.walkTopDown().forEach { f ->
                if (f.isFile) {
                    totalBytes += f.length()
                    count++
                }
            }
            if (count > 0) {
                return SaveInfo(
                    folderName = newestFolder.name,
                    lastModified = newestFolder.lastModified(),
                    totalBytes = totalBytes,
                    fileCount = count,
                    path = newestFolder.absolutePath,
                    isRawMemoryCard = false
                )
            }
        }

        val newestMc = findMemoryCardFiles(context).maxByOrNull { it.lastModified() }
        if (newestMc != null) {
            return SaveInfo(
                folderName = newestMc.name,
                lastModified = newestMc.lastModified(),
                totalBytes = newestMc.length(),
                fileCount = 1,
                path = newestMc.absolutePath,
                isRawMemoryCard = true
            )
        }

        return null
    }

    fun getBackupDirectory(context: Context): File {
        val dir = File(context.getExternalFilesDir(null), "save_backups")
        if (!dir.exists()) dir.mkdirs()
        return dir
    }

    fun listLocalBackups(context: Context): List<File> {
        val dir = getBackupDirectory(context)
        return dir.listFiles { f -> f.isFile && f.name.endsWith(".zip", ignoreCase = true) }
            ?.sortedByDescending { it.lastModified() }
            ?: emptyList()
    }

    fun exportSaveToZip(context: Context): Pair<Boolean, String> {
        val mcFiles = findMemoryCardFiles(context)
        val saveFolders = findGodHandSaveFolders(context)

        if (mcFiles.isEmpty() && saveFolders.isEmpty()) {
            return Pair(false, "No PS2 save data found (Mcd001.ps2 or save folders). Please save game in-game first.")
        }

        val timestamp = SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(Date())
        val backupDir = getBackupDirectory(context)
        val zipFile = File(backupDir, "GodHand_SaveBackup_$timestamp.zip")

        try {
            ZipOutputStream(BufferedOutputStream(FileOutputStream(zipFile))).use { zos ->
                // 1. Pack raw .ps2 memory card images
                for (mc in mcFiles) {
                    val entry = ZipEntry(mc.name)
                    entry.time = mc.lastModified()
                    zos.putNextEntry(entry)
                    mc.inputStream().use { it.copyTo(zos) }
                    zos.closeEntry()
                }

                // 2. Pack folder saves
                for (folder in saveFolders) {
                    val baseDir = folder.parentFile ?: folder
                    folder.walkTopDown().forEach { file ->
                        if (file.isFile) {
                            val relPath = file.relativeTo(baseDir).path.replace('\\', '/')
                            val entry = ZipEntry(relPath)
                            entry.time = file.lastModified()
                            zos.putNextEntry(entry)
                            file.inputStream().use { it.copyTo(zos) }
                            zos.closeEntry()
                        }
                    }
                }
            }

            // Also copy to public Downloads/GodHand_Saves/ for easy access on PC / emulators
            try {
                val publicDownloads = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS)
                val savesDir = File(publicDownloads, "GodHand_Saves")
                if (!savesDir.exists()) savesDir.mkdirs()

                // Copy backup zip
                val publicZip = File(savesDir, zipFile.name)
                zipFile.copyTo(publicZip, overwrite = true)

                // Also copy the active raw Mcd001.ps2 directly for instant PCSX2 / NetherSX2 interop!
                val primaryMc = mcFiles.firstOrNull { it.name.equals("Mcd001.ps2", ignoreCase = true) }
                    ?: mcFiles.firstOrNull()
                if (primaryMc != null) {
                    val publicMcd = File(savesDir, "Mcd001.ps2")
                    primaryMc.copyTo(publicMcd, overwrite = true)
                    val publicTimestampedMcd = File(savesDir, "Mcd001_backup_$timestamp.ps2")
                    primaryMc.copyTo(publicTimestampedMcd, overwrite = true)
                }
            } catch (_: Exception) {}

            return Pair(true, zipFile.absolutePath)
        } catch (e: Exception) {
            return Pair(false, "Failed to export save: ${e.message}")
        }
    }

    fun shareSaveZip(context: Context, zipFile: File) {
        try {
            val contentUri: Uri = FileProvider.getUriForFile(
                context,
                "${context.packageName}.fileprovider",
                zipFile
            )
            val shareIntent = Intent(Intent.ACTION_SEND).apply {
                type = "application/zip"
                putExtra(Intent.EXTRA_STREAM, contentUri)
                putExtra(Intent.EXTRA_SUBJECT, "God Hand PS2 Save Backup")
                putExtra(Intent.EXTRA_TEXT, "God Hand PS2 static recomp save backup archive.")
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
            }
            val chooser = Intent.createChooser(shareIntent, "Share or Save Backup Archive").apply {
                addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
            }
            context.startActivity(chooser)
        } catch (_: Exception) {}
    }

    private fun queryDisplayName(context: Context, uri: Uri): String {
        var queryName: String? = null
        try {
            context.contentResolver.query(uri, null, null, null, null)?.use { cursor ->
                if (cursor.moveToFirst()) {
                    val nameIdx = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME)
                    if (nameIdx >= 0) queryName = cursor.getString(nameIdx)
                }
            }
        } catch (_: Exception) {}
        return queryName ?: uri.lastPathSegment ?: ""
    }

    private fun isSafeRelPath(path: String): Boolean {
        if (path.isEmpty() || path.contains('\u0000')) return false
        val normalized = path.replace('\\', '/')
        if (normalized.startsWith("/")) return false
        val parts = normalized.split('/')
        return parts.none { it == ".." || it == "." || it.isEmpty() }
    }

    private fun normalizeSaveFolderPath(entryPath: String): String? {
        val parts = entryPath.replace('\\', '/').trim('/').split('/').filter { it.isNotEmpty() }
        if (parts.isEmpty() || parts.any { it == ".." }) return null
        // Look for an explicit God Hand save folder segment at any nesting depth
        val idx = parts.indexOfFirst { seg ->
            SAVE_FOLDER_PREFIXES.any { seg.startsWith(it, ignoreCase = true) }
        }
        if (idx >= 0 && idx + 1 < parts.size) {
            return parts.subList(idx, parts.size).joinToString("/")
        }
        // Fallback: preserve last two segments if path looks like <folder>/<file>
        return if (parts.size >= 2) {
            parts.subList(parts.size - 2, parts.size).joinToString("/")
        } else {
            null
        }
    }

    fun getSaveStatesDir(context: Context): File {
        val dir = context.getExternalFilesDir("savestates") ?: File(context.filesDir, "savestates")
        if (!dir.exists()) dir.mkdirs()
        return dir
    }

    fun listSaveStates(context: Context): List<File> {
        val dir = getSaveStatesDir(context)
        return dir.listFiles { f ->
            f.isFile && (f.name.endsWith(".state", ignoreCase = true) || f.name.endsWith(".ghstate", ignoreCase = true))
        }?.sortedBy { it.name } ?: emptyList()
    }

    fun exportQuickSavesToZip(context: Context): Pair<Boolean, String> {
        val states = listSaveStates(context)
        if (states.isEmpty()) {
            return Pair(false, "No quick save states found to export.")
        }
        val timestamp = SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(Date())
        val backupDir = getBackupDirectory(context)
        val zipFile = File(backupDir, "GodHand_QuickSaves_$timestamp.zip")
        try {
            ZipOutputStream(BufferedOutputStream(FileOutputStream(zipFile))).use { zos ->
                for (st in states) {
                    val entry = ZipEntry(st.name)
                    entry.time = st.lastModified()
                    zos.putNextEntry(entry)
                    st.inputStream().buffered(64 * 1024).use { it.copyTo(zos) }
                    zos.closeEntry()
                }
            }
            try {
                val publicDownloads = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS)
                val savesDir = File(publicDownloads, "GodHand_Saves")
                if (!savesDir.exists()) savesDir.mkdirs()
                zipFile.copyTo(File(savesDir, zipFile.name), overwrite = true)
            } catch (_: Exception) {}
            Log.i(TAG, "Exported ${states.size} quick save(s) to ${zipFile.absolutePath}")
            return Pair(true, zipFile.absolutePath)
        } catch (e: Exception) {
            return Pair(false, "Failed to export quick saves: ${e.message}")
        }
    }

    fun importQuickSavesFromUri(context: Context, uri: Uri, targetSlot: Int): Pair<Boolean, String> {
        val statesDir = getSaveStatesDir(context)
        val fileName = queryDisplayName(context, uri)
        try {
            // Direct single .state file import
            if (fileName.endsWith(".state", ignoreCase = true) || fileName.endsWith(".ghstate", ignoreCase = true)) {
                val slotMatch = Regex("state_slot_([1-5])\\.state$", RegexOption.IGNORE_CASE).find(fileName)
                val destName = if (slotMatch != null) {
                    "state_slot_${slotMatch.groupValues[1]}.state"
                } else {
                    "state_slot_${targetSlot.coerceIn(1, 5)}.state"
                }
                val destFile = File(statesDir, destName)
                val tmpFile = File(statesDir, ".tmp_${destName}_${System.nanoTime()}")
                var bytes = 0L
                context.contentResolver.openInputStream(uri)?.use { input ->
                    FileOutputStream(tmpFile).use { output ->
                        bytes = input.copyTo(output, 64 * 1024)
                    }
                } ?: return Pair(false, "Could not open selected quick save file.")
                if (bytes <= 0L) {
                    tmpFile.delete()
                    return Pair(false, "Selected quick save file is empty.")
                }
                if (destFile.exists()) destFile.delete()
                tmpFile.renameTo(destFile)
                Log.i(TAG, "Imported quick save $destName ($bytes bytes)")
                return Pair(true, "Imported quick save to $destName (${bytes / (1024 * 1024)} MB)!")
            }

            // ZIP archive containing one or more state_slot_*.state files
            var count = 0
            context.contentResolver.openInputStream(uri)?.use { input ->
                ZipInputStream(BufferedInputStream(input)).use { zis ->
                    var entry = zis.nextEntry
                    while (entry != null) {
                        if (!entry.isDirectory) {
                            val baseName = entry.name.replace('\\', '/').substringAfterLast('/')
                            if (baseName.endsWith(".state", ignoreCase = true) && !baseName.contains("..")) {
                                val slotMatch = Regex("state_slot_([1-5])\\.state$", RegexOption.IGNORE_CASE).find(baseName)
                                val destName = if (slotMatch != null) {
                                    "state_slot_${slotMatch.groupValues[1]}.state"
                                } else {
                                    "state_slot_${targetSlot.coerceIn(1, 5)}.state"
                                }
                                val destFile = File(statesDir, destName)
                                val tmpFile = File(statesDir, ".tmp_${destName}_${System.nanoTime()}")
                                val copied = FileOutputStream(tmpFile).use { out -> zis.copyTo(out, 64 * 1024) }
                                if (copied > 0L) {
                                    if (destFile.exists()) destFile.delete()
                                    tmpFile.renameTo(destFile)
                                    count++
                                    Log.i(TAG, "Extracted quick save $destName ($copied bytes)")
                                } else {
                                    tmpFile.delete()
                                }
                            }
                        }
                        zis.closeEntry()
                        entry = zis.nextEntry
                    }
                }
            } ?: return Pair(false, "Could not open selected quick save archive.")

            return if (count > 0) {
                Pair(true, "Successfully imported $count quick save state(s)!")
            } else {
                Pair(false, "No valid .state quick save files found in selection.")
            }
        } catch (e: Exception) {
            return Pair(false, "Quick save import failed: ${e.message}")
        }
    }

    fun clearQuickSaves(context: Context): Pair<Boolean, String> {
        val states = listSaveStates(context)
        var deleted = 0
        for (st in states) {
            if (st.delete()) deleted++
        }
        Log.i(TAG, "Cleared $deleted quick save state(s)")
        return if (deleted > 0) {
            Pair(true, "Cleared $deleted quick save state(s).")
        } else {
            Pair(true, "No quick save states to clear.")
        }
    }

    fun clearCurrentSave(context: Context): Pair<Boolean, String> {
        var removedCount = 0
        val targets = listOf(
            File(context.filesDir, "godhand_cache"),
            File(context.filesDir, "godhand_cache/mc0")
        )
        for (root in targets) {
            if (!root.exists() || !root.isDirectory) continue
            root.listFiles()?.forEach { f ->
                if (f.isDirectory && (
                        SAVE_FOLDER_PREFIXES.any { f.name.startsWith(it, ignoreCase = true) } ||
                            File(f, "icon.sys").exists()
                        )
                ) {
                    if (f.deleteRecursively()) removedCount++
                }
            }
        }
        // Also remove any stale raw .ps2 copies inside app internal roots so nothing masks a fresh save
        for (mcRoot in listOf(context.filesDir, File(context.filesDir, "godhand_cache"))) {
            mcRoot.listFiles()?.forEach { f ->
                if (f.isFile && f.name.endsWith(".ps2", ignoreCase = true)) {
                    if (f.delete()) removedCount++
                }
            }
        }
        Log.i(TAG, "Cleared current save data ($removedCount item(s))")
        return if (removedCount > 0) {
            Pair(true, "Cleared current PS2 save data ($removedCount item(s)).")
        } else {
            Pair(true, "No active PS2 save data to clear.")
        }
    }

    fun importSaveFromZip(context: Context, uri: Uri): Pair<Boolean, String> {
        val primaryDir = File(context.filesDir, "godhand_cache")
        if (!primaryDir.exists()) primaryDir.mkdirs()

        val fileName = queryDisplayName(context, uri)

        // 1. Direct raw .ps2 memory card image -> parse filesystem and extract files into godhand_cache/<folder>/
        if (fileName.endsWith(".ps2", ignoreCase = true)) {
            val tmpPs2 = File(context.cacheDir, "import_tmp_${System.nanoTime()}.ps2")
            try {
                context.contentResolver.openInputStream(uri)?.use { input ->
                    FileOutputStream(tmpPs2).use { output -> input.copyTo(output, 64 * 1024) }
                } ?: return Pair(false, "Could not open selected memory card file stream.")

                val res = Ps2MemoryCardParser.extractPs2Card(tmpPs2, primaryDir)
                return Pair(res.ok, res.message)
            } catch (e: Exception) {
                return Pair(false, "Memory card import failed: ${e.message}")
            } finally {
                tmpPs2.delete()
            }
        }

        // 2. Direct single-save .psu container
        if (fileName.endsWith(".psu", ignoreCase = true)) {
            try {
                val bytes = context.contentResolver.openInputStream(uri)?.use { it.readBytes() }
                    ?: return Pair(false, "Could not open selected .psu save file.")
                val res = Ps2MemoryCardParser.extractPsu(bytes, primaryDir)
                return Pair(res.ok, res.message)
            } catch (e: Exception) {
                return Pair(false, "PSU import failed: ${e.message}")
            }
        }

        // 3. ZIP archive (supports nested save folders, embedded .ps2 cards, and embedded .psu files)
        val extractedFolders = LinkedHashSet<String>()
        var extractedCount = 0
        var lastError: String? = null
        val pendingByRelPath = LinkedHashMap<String, ByteArray>()

        try {
            context.contentResolver.openInputStream(uri)?.use { input ->
                ZipInputStream(BufferedInputStream(input)).use { zis ->
                    var entry = zis.nextEntry
                    while (entry != null) {
                        if (!entry.isDirectory) {
                            val name = entry.name.replace('\\', '/').trimStart('/')
                            if (name.contains("..")) {
                                Log.w(TAG, "Skipped unsafe zip entry: $name")
                                zis.closeEntry()
                                entry = zis.nextEntry
                                continue
                            }

                            if (name.endsWith(".ps2", ignoreCase = true)) {
                                val tmpPs2 = File(context.cacheDir, "zip_mcd_${System.nanoTime()}.ps2")
                                try {
                                    FileOutputStream(tmpPs2).use { zis.copyTo(it, 64 * 1024) }
                                    val res = Ps2MemoryCardParser.extractPs2Card(tmpPs2, primaryDir)
                                    if (res.ok) {
                                        extractedFolders.addAll(res.folderNames)
                                        extractedCount += res.fileCount
                                    } else {
                                        lastError = res.message
                                    }
                                } finally {
                                    tmpPs2.delete()
                                }
                            } else if (name.endsWith(".psu", ignoreCase = true)) {
                                val bos = ByteArrayOutputStream()
                                zis.copyTo(bos)
                                val res = Ps2MemoryCardParser.extractPsu(bos.toByteArray(), primaryDir)
                                if (res.ok) {
                                    extractedFolders.addAll(res.folderNames)
                                    extractedCount += res.fileCount
                                } else {
                                    lastError = res.message
                                }
                            } else {
                                val bos = ByteArrayOutputStream()
                                zis.copyTo(bos)
                                pendingByRelPath[name] = bos.toByteArray()
                            }
                        }
                        zis.closeEntry()
                        entry = zis.nextEntry
                    }
                }
            } ?: return Pair(false, "Could not open selected save file stream.")

            // Identify loose folder saves (handles memcards/mc0/BASLUS-21503/..., godhand_cache/..., etc.)
            if (pendingByRelPath.isNotEmpty()) {
                val iconParents = pendingByRelPath.keys
                    .filter { it.substringAfterLast('/').equals("icon.sys", ignoreCase = true) }
                    .mapNotNull { it.substringBeforeLast('/', "").takeIf { p -> p.isNotEmpty() } }
                    .toSet()

                val groupedByFolder = LinkedHashMap<String, LinkedHashMap<String, ByteArray>>()
                for ((rawPath, bytes) in pendingByRelPath) {
                    val normalized = normalizeSaveFolderPath(rawPath)
                    val matchedIconParent = iconParents.firstOrNull { parent ->
                        rawPath.startsWith("$parent/", ignoreCase = true)
                    }
                    val relPath = when {
                        normalized != null && SAVE_FOLDER_PREFIXES.any { normalized.startsWith(it, ignoreCase = true) } -> normalized
                        matchedIconParent != null -> {
                            val folderName = matchedIconParent.substringAfterLast('/')
                            val fileOnly = rawPath.substring(matchedIconParent.length + 1)
                            "$folderName/$fileOnly"
                        }
                        else -> null
                    } ?: continue

                    if (!isSafeRelPath(relPath)) continue
                    val folder = relPath.substringBefore('/')
                    val file = relPath.substringAfter('/')
                    groupedByFolder.getOrPut(folder) { LinkedHashMap() }[file] = bytes
                }

                for ((folder, files) in groupedByFolder) {
                    val destDir = File(primaryDir, folder)
                    val tmpDir = File(primaryDir, ".tmp_${folder}_${System.nanoTime()}")
                    if (tmpDir.exists()) tmpDir.deleteRecursively()
                    tmpDir.mkdirs()
                    try {
                        for ((rel, data) in files) {
                            val outFile = File(tmpDir, rel)
                            outFile.parentFile?.mkdirs()
                            FileOutputStream(outFile).use { it.write(data) }
                        }
                        if (destDir.exists()) destDir.deleteRecursively()
                        if (!tmpDir.renameTo(destDir)) {
                            destDir.mkdirs()
                            tmpDir.walkTopDown().forEach { src ->
                                if (src.isFile) {
                                    val dst = File(destDir, src.relativeTo(tmpDir).path)
                                    dst.parentFile?.mkdirs()
                                    src.copyTo(dst, overwrite = true)
                                }
                            }
                            tmpDir.deleteRecursively()
                        }
                        extractedFolders.add(folder)
                        extractedCount += files.size
                        Log.i(TAG, "Extracted ZIP folder $folder (${files.size} files) -> ${destDir.absolutePath}")
                    } catch (t: Throwable) {
                        tmpDir.deleteRecursively()
                        throw t
                    }
                }
            }

            return if (extractedCount > 0) {
                val folderLabel = extractedFolders.joinToString(", ").ifEmpty { "save data" }
                Pair(true, "Imported $folderLabel ($extractedCount file(s)) to godhand_cache!")
            } else {
                Pair(false, lastError ?: "Selected file contained no valid God Hand save (.ps2, .psu, or BASLUS-21503 folder).")
            }
        } catch (e: Exception) {
            return Pair(false, "Import failed: ${e.message}")
        }
    }

    fun restoreBackup(context: Context, backupZip: File): Pair<Boolean, String> {
        return importSaveFromZip(context, Uri.fromFile(backupZip))
    }
}
