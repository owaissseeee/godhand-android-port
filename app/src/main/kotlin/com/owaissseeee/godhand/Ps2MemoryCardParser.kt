package com.owaissseeee.godhand

import android.util.Log
import java.io.File
import java.io.FileOutputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * Pure-Kotlin parser for standard 8 MB PS2 memory card images (.ps2, with or without ECC)
 * and EMS single-save containers (.psu). Extracts individual save files directly into the
 * directory layout used by the native HLE memory card backend (godhand_cache/<FOLDER>/).
 */
object Ps2MemoryCardParser {
    private const val TAG = "Ps2McParser"
    private const val SUPERBLOCK_MAGIC = "Sony PS2 Memory Card Format "
    private const val RAW_CARD_SIZE_NO_ECC = 8 * 1024 * 1024           // 8,388,608 bytes (16384 * 512)
    private const val RAW_CARD_SIZE_WITH_ECC = 16384 * 528             // 8,650,752 bytes (16384 * 528)
    private const val MAX_ENTRY_BYTES = 8 * 1024 * 1024                // Hard safety cap per file
    private const val MAX_DIR_ENTRIES = 1024

    private const val DF_READ = 0x0001
    private const val DF_FILE = 0x0010
    private const val DF_DIR = 0x0020
    private const val DF_EXISTS = 0x8000

    private const val FAT_ALLOC_BIT = 0x80000000.toInt()
    private const val FAT_FREE = 0x7FFFFFFF
    private const val FAT_EOF = 0xFFFFFFFF.toInt()

    private val GOD_HAND_PREFIXES = listOf(
        "BASLUS-21503", "BISLPM-66303", "BESLES-54460"
    )

    data class ExtractResult(
        val ok: Boolean,
        val message: String,
        val folderNames: List<String> = emptyList(),
        val fileCount: Int = 0,
        val totalBytes: Long = 0L
    )

    private class CardImage(private val data: ByteArray, private val hasEcc: Boolean) {
        val rawPageLen: Int = if (hasEcc) 528 else 512
        val pageLen: Int
        val pagesPerCluster: Int
        val clusterSize: Int
        val allocOffset: Int
        val allocEnd: Int
        val rootDirCluster: Int
        val ifcList: IntArray
        val fatEntriesPerCluster: Int

        init {
            val sb = readPage(0)
            val buf = ByteBuffer.wrap(sb).order(ByteOrder.LITTLE_ENDIAN)
            pageLen = buf.getShort(0x28).toInt() and 0xFFFF
            pagesPerCluster = buf.getShort(0x2A).toInt() and 0xFFFF
            if (pageLen != 512 || pagesPerCluster <= 0 || pagesPerCluster > 16) {
                throw IllegalArgumentException("Unsupported PS2 MC geometry (pageLen=$pageLen, ppc=$pagesPerCluster)")
            }
            clusterSize = pageLen * pagesPerCluster
            allocOffset = buf.getInt(0x34)
            allocEnd = buf.getInt(0x38)
            rootDirCluster = buf.getInt(0x3C)
            fatEntriesPerCluster = clusterSize / 4
            ifcList = IntArray(32) { i -> buf.getInt(0x50 + i * 4) }
        }

        fun readPage(pageIndex: Int): ByteArray {
            val offset = pageIndex.toLong() * rawPageLen
            if (offset < 0 || offset + pageLen > data.size) {
                throw IllegalArgumentException("Page out of bounds: $pageIndex")
            }
            return data.copyOfRange(offset.toInt(), offset.toInt() + pageLen)
        }

        fun readCluster(physCluster: Int): ByteArray {
            val out = ByteArray(clusterSize)
            val basePage = physCluster * pagesPerCluster
            for (p in 0 until pagesPerCluster) {
                val page = readPage(basePage + p)
                System.arraycopy(page, 0, out, p * pageLen, pageLen)
            }
            return out
        }

        fun readAllocCluster(relCluster: Int): ByteArray {
            val phys = allocOffset + relCluster
            if (relCluster < 0 || phys <= 0) {
                throw IllegalArgumentException("Invalid alloc cluster: $relCluster")
            }
            return readCluster(phys)
        }

        private fun readFatEntry(relCluster: Int): Int {
            val indirectIdx = relCluster / fatEntriesPerCluster
            val fatOffset = relCluster % fatEntriesPerCluster
            val ifcIdx = indirectIdx / fatEntriesPerCluster
            val ifcOffset = indirectIdx % fatEntriesPerCluster
            if (ifcIdx !in ifcList.indices) return FAT_EOF
            val ifcCluster = ifcList[ifcIdx]
            if (ifcCluster <= 0) return FAT_EOF
            val ifcBytes = readCluster(ifcCluster)
            val fatCluster = ByteBuffer.wrap(ifcBytes).order(ByteOrder.LITTLE_ENDIAN).getInt(ifcOffset * 4)
            if (fatCluster <= 0) return FAT_EOF
            val fatBytes = readCluster(fatCluster)
            return ByteBuffer.wrap(fatBytes).order(ByteOrder.LITTLE_ENDIAN).getInt(fatOffset * 4)
        }

        fun readChain(startCluster: Int, maxBytes: Long): ByteArray {
            val limit = maxBytes.coerceIn(0L, MAX_ENTRY_BYTES.toLong()).toInt()
            val out = ByteArray(limit)
            var written = 0
            var cur = startCluster
            val visited = HashSet<Int>()
            while (written < limit && cur >= 0 && cur != FAT_FREE && cur != FAT_EOF) {
                if (!visited.add(cur)) break // protect against corrupted FAT loops
                val cluster = readAllocCluster(cur)
                val copyLen = minOf(cluster.size, limit - written)
                System.arraycopy(cluster, 0, out, written, copyLen)
                written += copyLen
                if (written >= limit) break
                val next = readFatEntry(cur)
                if ((next and FAT_ALLOC_BIT) == 0) break
                cur = next and 0x7FFFFFFF
            }
            return if (written == out.size) out else out.copyOf(written)
        }

        data class DirEntry(
            val mode: Int,
            val length: Int,
            val cluster: Int,
            val name: String
        ) {
            val exists: Boolean get() = (mode and DF_EXISTS) != 0
            val isDir: Boolean get() = (mode and DF_DIR) != 0
            val isFile: Boolean get() = (mode and DF_FILE) != 0
        }

        fun readDirectory(startCluster: Int, entryCount: Int): List<DirEntry> {
            val clampedCount = entryCount.coerceIn(0, MAX_DIR_ENTRIES)
            val bytes = if (clampedCount > 0) {
                readChain(startCluster, clampedCount.toLong() * 512L)
            } else {
                // Unknown length (e.g., root fallback): follow full chain up to 64 KB
                readChain(startCluster, 64L * 1024L)
            }
            val list = ArrayList<DirEntry>()
            val totalSlots = bytes.size / 512
            val buf = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN)
            for (i in 0 until totalSlots) {
                val base = i * 512
                val mode = buf.getShort(base).toInt() and 0xFFFF
                val length = buf.getInt(base + 0x04)
                val cluster = buf.getInt(base + 0x10)
                val name = readCString(bytes, base + 0x40, 32)
                if (name.isEmpty()) continue
                val entry = DirEntry(mode, length, cluster, name)
                if (entry.exists) list.add(entry)
            }
            return list
        }
    }

    private fun readCString(buf: ByteArray, offset: Int, maxLen: Int): String {
        var end = offset
        val limit = minOf(buf.size, offset + maxLen)
        while (end < limit && buf[end].toInt() != 0) end++
        return String(buf, offset, end - offset, Charsets.ISO_8859_1).trim()
    }

    private fun isSafeName(name: String): Boolean {
        if (name.isEmpty() || name == "." || name == "..") return false
        if (name.contains('/') || name.contains('\\') || name.contains('\u0000')) return false
        if (name.contains("..")) return false
        return true
    }

    private fun isGodHandFolder(name: String): Boolean {
        return GOD_HAND_PREFIXES.any { name.startsWith(it, ignoreCase = true) }
    }

    private fun writeFolderAtomically(destRoot: File, folderName: String, files: Map<String, ByteArray>): Long {
        if (!isSafeName(folderName)) {
            throw IllegalArgumentException("Unsafe save folder name: $folderName")
        }
        if (!destRoot.exists()) destRoot.mkdirs()
        val finalDir = File(destRoot, folderName)
        val tmpDir = File(destRoot, ".tmp_${folderName}_${System.nanoTime()}")
        if (tmpDir.exists()) tmpDir.deleteRecursively()
        tmpDir.mkdirs()

        var bytesWritten = 0L
        try {
            for ((name, content) in files) {
                if (!isSafeName(name)) continue
                val outFile = File(tmpDir, name)
                FileOutputStream(outFile).use { it.write(content) }
                bytesWritten += content.size
            }
            if (finalDir.exists()) finalDir.deleteRecursively()
            if (!tmpDir.renameTo(finalDir)) {
                // Fallback copy if rename fails across FS quirks
                finalDir.mkdirs()
                tmpDir.listFiles()?.forEach { src ->
                    src.copyTo(File(finalDir, src.name), overwrite = true)
                }
                tmpDir.deleteRecursively()
            }
            return bytesWritten
        } catch (t: Throwable) {
            tmpDir.deleteRecursively()
            throw t
        }
    }

    fun isPs2MemoryCard(file: File): Boolean {
        if (!file.exists() || !file.isFile) return false
        val len = file.length()
        if (len != RAW_CARD_SIZE_NO_ECC.toLong() && len != RAW_CARD_SIZE_WITH_ECC.toLong() && len < 1024L * 1024L) {
            return false
        }
        return try {
            val header = ByteArray(SUPERBLOCK_MAGIC.length)
            file.inputStream().use { it.read(header) }
            String(header, Charsets.US_ASCII) == SUPERBLOCK_MAGIC
        } catch (_: Exception) {
            false
        }
    }

    fun extractPs2Card(mcFile: File, destRoot: File): ExtractResult {
        return try {
            val raw = mcFile.readBytes()
            if (raw.size < 512) {
                return ExtractResult(false, "Memory card file is too small (${raw.size} bytes).")
            }
            val magic = String(raw, 0, minOf(SUPERBLOCK_MAGIC.length, raw.size), Charsets.US_ASCII)
            if (magic != SUPERBLOCK_MAGIC) {
                return ExtractResult(false, "Not a valid PS2 memory card image (bad superblock magic).")
            }
            val hasEcc = when {
                raw.size == RAW_CARD_SIZE_WITH_ECC -> true
                raw.size == RAW_CARD_SIZE_NO_ECC -> false
                raw.size % 528 == 0 && raw.size % 512 != 0 -> true
                raw.size % 512 == 0 -> false
                else -> return ExtractResult(false, "Unsupported .ps2 memory card size (${raw.size} bytes).")
            }
            val card = CardImage(raw, hasEcc)
            // Root directory '.' entry gives exact root entry count
            val rootPeek = card.readDirectory(card.rootDirCluster, 2)
            val rootCount = rootPeek.firstOrNull { it.name == "." }?.length ?: 0
            val rootEntries = card.readDirectory(card.rootDirCluster, rootCount)
                .filter { it.isDir && isSafeName(it.name) }

            val matchingDirs = rootEntries.filter { isGodHandFolder(it.name) }
            val candidates = if (matchingDirs.isNotEmpty()) {
                matchingDirs
            } else {
                // Fallback: look for any directory containing icon.sys (in case of renamed folder)
                rootEntries.filter { dir ->
                    val sub = card.readDirectory(dir.cluster, dir.length)
                    sub.any { it.isFile && it.name.equals("icon.sys", ignoreCase = true) }
                }.also { found ->
                    if (found.isNotEmpty()) {
                        Log.w(TAG, "No BASLUS-21503 dir found; falling back to ${found.map { it.name }}")
                    }
                }
            }

            if (candidates.isEmpty()) {
                val names = rootEntries.joinToString(", ") { it.name }.ifEmpty { "none" }
                return ExtractResult(false, "No God Hand save found inside .ps2 card (dirs found: $names).")
            }

            val extractedFolders = ArrayList<String>()
            var totalFiles = 0
            var totalBytes = 0L

            for (dir in candidates) {
                val subEntries = card.readDirectory(dir.cluster, dir.length)
                val files = LinkedHashMap<String, ByteArray>()
                for (sub in subEntries) {
                    if (!sub.isFile || !isSafeName(sub.name)) continue
                    if (sub.length < 0 || sub.length > MAX_ENTRY_BYTES) continue
                    val content = card.readChain(sub.cluster, sub.length.toLong())
                    files[sub.name] = content
                }
                if (files.isEmpty()) continue
                val written = writeFolderAtomically(destRoot, dir.name, files)
                extractedFolders.add(dir.name)
                totalFiles += files.size
                totalBytes += written
                Log.i(TAG, "Extracted ${dir.name} (${files.size} files, $written bytes) -> ${File(destRoot, dir.name).absolutePath}")
            }

            if (extractedFolders.isEmpty()) {
                return ExtractResult(false, "God Hand save directory inside .ps2 card was empty.")
            }

            ExtractResult(
                ok = true,
                message = "Imported ${extractedFolders.joinToString(", ")} ($totalFiles file(s), ${totalBytes / 1024} KB) from .ps2 memory card!",
                folderNames = extractedFolders,
                fileCount = totalFiles,
                totalBytes = totalBytes
            )
        } catch (e: Exception) {
            Log.e(TAG, "Failed to parse .ps2 memory card", e)
            ExtractResult(false, "Failed to parse .ps2 memory card: ${e.message}")
        }
    }

    /**
     * Parses an EMS .psu single-save container.
     * Layout: sequence of 512-byte directory headers; files follow aligned to 1024 bytes.
     */
    fun extractPsu(psuData: ByteArray, destRoot: File): ExtractResult {
        return try {
            if (psuData.size < 512) {
                return ExtractResult(false, "Invalid .psu save file (too small).")
            }
            val buf = ByteBuffer.wrap(psuData).order(ByteOrder.LITTLE_ENDIAN)
            var pos = 0
            var folderName: String? = null
            val files = LinkedHashMap<String, ByteArray>()

            while (pos + 512 <= psuData.size) {
                val mode = buf.getShort(pos).toInt() and 0xFFFF
                val length = buf.getInt(pos + 0x04)
                val name = readCString(psuData, pos + 0x40, 32)
                pos += 512

                if (mode == 0 && name.isEmpty()) break
                if (name == "." || name == "..") continue

                if ((mode and DF_DIR) != 0) {
                    if (folderName == null && isSafeName(name)) {
                        folderName = name
                    }
                } else if ((mode and DF_FILE) != 0 || (mode and DF_READ) != 0) {
                    if (length < 0 || length > MAX_ENTRY_BYTES || pos + length > psuData.size) {
                        return ExtractResult(false, "Corrupt .psu entry '$name' (length=$length).")
                    }
                    if (isSafeName(name)) {
                        files[name] = psuData.copyOfRange(pos, pos + length)
                    }
                    val aligned = ((length + 1023) / 1024) * 1024
                    pos += aligned
                }
            }

            if (folderName == null || files.isEmpty()) {
                return ExtractResult(false, "No valid save files found inside .psu container.")
            }

            val written = writeFolderAtomically(destRoot, folderName, files)
            Log.i(TAG, "Extracted PSU $folderName (${files.size} files, $written bytes) -> ${File(destRoot, folderName).absolutePath}")
            ExtractResult(
                ok = true,
                message = "Imported $folderName (${files.size} file(s), ${written / 1024} KB) from .psu save!",
                folderNames = listOf(folderName),
                fileCount = files.size,
                totalBytes = written
            )
        } catch (e: Exception) {
            Log.e(TAG, "Failed to parse .psu file", e)
            ExtractResult(false, "Failed to parse .psu file: ${e.message}")
        }
    }
}

