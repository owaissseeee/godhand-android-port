// app/src/main/kotlin/com/owaissseeee/godhand/MainActivity.kt
package com.owaissseeee.godhand

import android.app.Dialog
import android.content.Intent
import android.graphics.BitmapFactory
import android.graphics.Color
import android.graphics.drawable.ColorDrawable
import android.net.Uri
import android.provider.DocumentsContract
import android.provider.MediaStore
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.view.View
import android.view.Window
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.widget.Button
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.TextView
import android.widget.Toast
import androidx.activity.ComponentActivity
import androidx.activity.result.contract.ActivityResultContracts
import androidx.lifecycle.lifecycleScope
import com.owaissseeee.godhand.databinding.ActivityMainBinding
import com.owaissseeee.godhand.ui.SettingsDialog
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File

class MainActivity : ComponentActivity() {

    private lateinit var binding: ActivityMainBinding
    private lateinit var processor: IsoCacheProcessor
    private lateinit var settings: SettingsRepository

    private var isoPromptDialog: Dialog? = null
    private var progressDialog: Dialog? = null
    private var progressDialogBar: ProgressBar? = null
    private var progressDialogLabel: TextView? = null
    private var isProcessingIso = false
    private var activeSettingsDialog: SettingsDialog? = null

    private val pickIsoLauncher = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri: Uri? ->
        if (uri != null) {
            isProcessingIso = true
            try {
                contentResolver.takePersistableUriPermission(
                    uri,
                    android.content.Intent.FLAG_GRANT_READ_URI_PERMISSION
                )
            } catch (_: Exception) {}
            isoPromptDialog?.dismiss()
            isoPromptDialog = null
            startCachingPipeline(uri, isDirectory = false)
        } else {
            isProcessingIso = false
            // User cancelled picker; re-prompt if cache still not ready
            if (!processor.isCacheReady()) {
                showIsoPromptDialog()
            }
        }
    }

    private val importSaveLauncher = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri: Uri? ->
        if (uri != null) {
            Toast.makeText(this, "Importing save data...", Toast.LENGTH_SHORT).show()
            Thread {
                val (_, message) = SaveManager.importSaveFromZip(this, uri)
                runOnUiThread {
                    Toast.makeText(this, message, Toast.LENGTH_LONG).show()
                    activeSettingsDialog?.refreshActiveTab()
                }
            }.start()
        }
    }

    private val importQuickSaveLauncher = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri: Uri? ->
        if (uri != null) {
            val slot = settings.activeSaveStateSlot
            Toast.makeText(this, "Importing quick save state...", Toast.LENGTH_SHORT).show()
            Thread {
                val (_, message) = SaveManager.importQuickSavesFromUri(this, uri, slot)
                runOnUiThread {
                    Toast.makeText(this, message, Toast.LENGTH_LONG).show()
                    activeSettingsDialog?.refreshActiveTab()
                }
            }.start()
        }
    }

    private val textureFolderPickerLauncher = registerForActivityResult(ActivityResultContracts.OpenDocumentTree()) { uri: Uri? ->
        if (uri != null) {
            try {
                contentResolver.takePersistableUriPermission(
                    uri,
                    Intent.FLAG_GRANT_READ_URI_PERMISSION
                )
            } catch (_: Exception) {}
            val path = resolveRealPathFromUri(uri)
            if (path != null) {
                settings.customTexturePath = path
                settings.customTexturesEnabled = true
                Toast.makeText(this, "HD Texture Folder: $path", Toast.LENGTH_LONG).show()
                runOnUiThread {
                    activeSettingsDialog?.refreshActiveTab()
                }

                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && !Environment.isExternalStorageManager()) {
                    Toast.makeText(this, "Please grant All Files Access to load custom textures directly", Toast.LENGTH_LONG).show()
                    try {
                        val intent = Intent(android.provider.Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION).apply {
                            data = Uri.parse("package:$packageName")
                        }
                        startActivity(intent)
                    } catch (_: Exception) {
                        try {
                            startActivity(Intent(android.provider.Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION))
                        } catch (_: Exception) {}
                    }
                }
            } else {
                Toast.makeText(this, "Could not auto-resolve path. Please use 'EDIT PATH' to enter path directly.", Toast.LENGTH_LONG).show()
            }
        }
    }

    private fun resolveRealPathFromUri(uri: Uri): String? {
        try {
            val uriStr = uri.toString()
            var decodedUri = uriStr
            for (i in 0 until 3) {
                val next = Uri.decode(decodedUri)
                if (next == decodedUri) break
                decodedUri = next
            }

            // 1. Direct file scheme
            if (uri.scheme == "file") {
                val p = uri.path
                if (!p.isNullOrBlank()) return p
            }

            // 2. Extract Document ID or Tree Document ID
            var docId: String? = null
            try {
                if (DocumentsContract.isTreeUri(uri)) {
                    docId = DocumentsContract.getTreeDocumentId(uri)
                }
            } catch (_: Throwable) {}
            if (docId == null) {
                try {
                    docId = DocumentsContract.getDocumentId(uri)
                } catch (_: Throwable) {}
            }
            if (docId == null) {
                docId = uri.lastPathSegment
            }

            var cleanId = docId ?: ""
            for (i in 0 until 3) {
                val next = Uri.decode(cleanId)
                if (next == cleanId) break
                cleanId = next
            }

            // Strip common tree/document prefixes repeatedly
            val prefixes = listOf("/tree/", "tree/", "/document/", "document/")
            var changed = true
            while (changed) {
                changed = false
                for (p in prefixes) {
                    if (cleanId.startsWith(p)) {
                        cleanId = cleanId.substring(p.length)
                        changed = true
                    }
                }
            }

            // 3. Check raw: prefix
            if (cleanId.contains("raw:")) {
                val rawPath = cleanId.substringAfter("raw:")
                if (rawPath.isNotBlank()) return rawPath
            }
            if (decodedUri.contains("raw:")) {
                val rawPath = decodedUri.substringAfter("raw:").substringBefore('?').substringBefore('&')
                if (rawPath.isNotBlank()) return rawPath
            }

            // 4. Check primary: prefix
            val primaryTarget = when {
                cleanId.contains("primary:") -> cleanId.substringAfter("primary:")
                decodedUri.contains("primary:") -> decodedUri.substringAfter("primary:")
                else -> null
            }
            if (primaryTarget != null) {
                val rel = primaryTarget.substringBefore('?').substringBefore('&').trimStart('/')
                val extDir = Environment.getExternalStorageDirectory().absolutePath
                return if (rel.isEmpty()) extDir else File(extDir, rel).absolutePath
            }

            // 5. Check direct /storage/ or /sdcard/
            if (decodedUri.contains("/storage/")) {
                return "/storage/" + decodedUri.substringAfter("/storage/").substringBefore('?').substringBefore('&')
            }
            if (decodedUri.contains("/sdcard/")) {
                return "/storage/emulated/0/" + decodedUri.substringAfter("/sdcard/").substringBefore('?').substringBefore('&').trimStart('/')
            }
            if (cleanId.startsWith("/storage/")) {
                return cleanId
            }
            if (cleanId.startsWith("/sdcard/")) {
                return "/storage/emulated/0/" + cleanId.substring("/sdcard/".length)
            }

            // 6. Base downloads checks
            val downloadDir = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS)
            val extStorageDir = Environment.getExternalStorageDirectory()

            if (cleanId.equals("download", ignoreCase = true) || cleanId.equals("downloads", ignoreCase = true)) {
                return downloadDir.absolutePath
            }
            if (cleanId.matches(Regex("^(download|downloads)[:/].*", RegexOption.IGNORE_CASE))) {
                val rel = cleanId.replaceFirst(Regex("^(download|downloads)[:/]", RegexOption.IGNORE_CASE), "").trimStart('/')
                val candidate = File(downloadDir, rel)
                if (candidate.exists()) return candidate.absolutePath
                return candidate.absolutePath
            }

            // Helper to recursively find a directory by name (up to maxDepth)
            fun findDirectoryByName(root: File, targetName: String, maxDepth: Int): File? {
                if (!root.exists() || !root.isDirectory || maxDepth <= 0) return null
                val direct = File(root, targetName)
                if (direct.exists() && direct.isDirectory) return direct
                val list = root.listFiles() ?: return null
                for (item in list) {
                    if (item.isDirectory) {
                        if (item.name.equals(targetName, ignoreCase = true)) return item
                        val subMatch = findDirectoryByName(item, targetName, maxDepth - 1)
                        if (subMatch != null) return subMatch
                    }
                }
                return null
            }

            // 7. Query DocumentsProvider for display name and data column using tree document URI
            var displayName: String? = null
            var dataFromDoc: String? = null
            try {
                val docUri = if (DocumentsContract.isTreeUri(uri)) {
                    val treeId = DocumentsContract.getTreeDocumentId(uri)
                    DocumentsContract.buildDocumentUriUsingTree(uri, treeId)
                } else uri
                contentResolver.query(docUri, null, null, null, null)?.use { cursor ->
                    if (cursor.moveToFirst()) {
                        val nameCol = cursor.getColumnIndex(DocumentsContract.Document.COLUMN_DISPLAY_NAME)
                        if (nameCol != -1) displayName = cursor.getString(nameCol)
                        val dataCol = cursor.getColumnIndex("_data")
                        if (dataCol != -1) dataFromDoc = cursor.getString(dataCol)
                    }
                }
            } catch (_: Throwable) {}

            if (!dataFromDoc.isNullOrBlank()) {
                val file = File(dataFromDoc)
                if (file.exists()) return file.absolutePath
            }

            // 8. Query MediaStore for numeric ID / msf: ID
            val msfIdStr = when {
                cleanId.startsWith("msf:") -> cleanId.substring(4)
                cleanId.all { it.isDigit() } -> cleanId
                else -> null
            }
            val numericId = msfIdStr?.toLongOrNull()
            if (numericId != null) {
                val urisToQuery = mutableListOf<Uri>()
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                    urisToQuery.add(android.content.ContentUris.withAppendedId(MediaStore.Downloads.EXTERNAL_CONTENT_URI, numericId))
                }
                urisToQuery.add(android.content.ContentUris.withAppendedId(MediaStore.Files.getContentUri("external"), numericId))

                for (queryUri in urisToQuery) {
                    try {
                        contentResolver.query(
                            queryUri,
                            arrayOf(MediaStore.MediaColumns.DATA, MediaStore.MediaColumns.DISPLAY_NAME),
                            null,
                            null,
                            null
                        )?.use { cursor ->
                            if (cursor.moveToFirst()) {
                                val dIdx = cursor.getColumnIndex(MediaStore.MediaColumns.DATA)
                                if (dIdx != -1) {
                                    val p = cursor.getString(dIdx)
                                    if (!p.isNullOrBlank()) {
                                        val f = File(p)
                                        if (f.exists()) return f.absolutePath
                                    }
                                }
                                if (displayName.isNullOrBlank()) {
                                    val nIdx = cursor.getColumnIndex(MediaStore.MediaColumns.DISPLAY_NAME)
                                    if (nIdx != -1) displayName = cursor.getString(nIdx)
                                }
                            }
                        }
                    } catch (_: Throwable) {}
                }
            }

            // 9. Match directory by displayName across Download and external storage
            val targetName = displayName ?: cleanId.substringAfterLast(':').substringAfterLast('/').trim()
            if (targetName.isNotBlank() && targetName != "tree" && targetName != "document") {
                // Check Download root directly
                val directInDownloads = File(downloadDir, targetName)
                if (directInDownloads.exists()) return directInDownloads.absolutePath

                // Check external storage root directly
                val directInExt = File(extStorageDir, targetName)
                if (directInExt.exists()) return directInExt.absolutePath

                // Check Documents directly
                val docDir = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOCUMENTS)
                val directInDocs = File(docDir, targetName)
                if (directInDocs.exists()) return directInDocs.absolutePath

                // Recursive search in Download (up to 4 levels)
                val recursiveInDownloads = findDirectoryByName(downloadDir, targetName, 4)
                if (recursiveInDownloads != null) return recursiveInDownloads.absolutePath

                // Recursive search in external storage root (up to 3 levels)
                val recursiveInExt = findDirectoryByName(extStorageDir, targetName, 3)
                if (recursiveInExt != null) return recursiveInExt.absolutePath
            }

            // 10. Secondary external storage UUID check
            val colonIdx = cleanId.indexOf(':')
            if (colonIdx > 0) {
                val vol = cleanId.substring(0, colonIdx)
                val rel = cleanId.substring(colonIdx + 1).trimStart('/')
                if (vol.matches(Regex("^[0-9A-Za-z]{4}-[0-9A-Za-z]{4}$"))) {
                    return "/storage/$vol/$rel"
                }
                val candidate = File("/storage/$vol/$rel")
                if (candidate.exists()) {
                    return candidate.absolutePath
                }
            }

            val path = uri.path?.let { Uri.decode(it) }
            if (path != null) {
                val treeIdx = path.indexOf("/document/raw:")
                if (treeIdx != -1) {
                    return path.substring(treeIdx + "/document/raw:".length)
                }
                val file = File(path)
                if (file.exists()) {
                    return file.absolutePath
                }
            }
        } catch (_: Throwable) {}
        return null
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            window.attributes = window.attributes.apply {
                layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
            }
        }
        binding = ActivityMainBinding.inflate(layoutInflater)
        setContentView(binding.root)
        hideSystemUI()

        settings = SettingsRepository(this)
        processor = IsoCacheProcessor(this)
        processor.ensureResourcesCopied()
        NativeBridge.setGameCacheDirectory(processor.cacheDir.absolutePath)
        GodHandCrashHelper.install(this, "main")
        GodHandCrashHelper.syncOsExitReasons(this)

        loadCustomArtworkIfAvailable()
        setupMenuButtons()
        updateBottomBadge()

        // As soon as app opens: check if ISO is added yet
        if (!processor.isCacheReady()) {
            showIsoPromptDialog()
        } else if (!isShaderCacheReady()) {
            startShaderPrecompilation()
        }
    }

    override fun onResume() {
        super.onResume()
        hideSystemUI()
        settings.reload()
        if (GodHandCrashHelper.syncOsExitReasons(this)) {
            Toast.makeText(this, "Game crashed/exited unexpectedly — see Settings > Logs", Toast.LENGTH_LONG).show()
        }
        loadCustomArtworkIfAvailable()
        val ready = processor.isCacheReady() && isShaderCacheReady()
        binding.btnMenuPlay.isEnabled = true
        if (!ready && !processor.isCacheReady() && !isProcessingIso) {
            if (isoPromptDialog == null || !isoPromptDialog!!.isShowing) {
                showIsoPromptDialog()
            }
        }
    }

    override fun onDestroy() {
        // Clear persistent session & crash logs only when the whole APK closes,
        // NOT when GameActivity (:game) finishes or crashes.
        if (isFinishing && !isChangingConfigurations) {
            GodHandCrashHelper.clearAllLogs(this)
        }
        super.onDestroy()
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) {
            hideSystemUI()
        }
    }

    @Suppress("DEPRECATION")
    private fun hideSystemUI() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window.setDecorFitsSystemWindows(false)
            window.insetsController?.let { controller ->
                controller.hide(WindowInsets.Type.statusBars() or WindowInsets.Type.navigationBars())
                controller.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            }
        } else {
            window.decorView.systemUiVisibility = (
                View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                    or View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                    or View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                    or View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                    or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                    or View.SYSTEM_UI_FLAG_FULLSCREEN
            )
        }
    }

    /**
     * Checks if custom background or custom title images exist in assets, app's files, storage,
     * or drawable resources. Allows the user to drop in custom artwork easily!
     */
    private fun loadCustomArtworkIfAvailable() {
        try {
            // 1. Custom Background Picture Check
            // A) Check assets/main_bg.png first!
            var bgLoaded = false
            try {
                assets.open("main_bg.png").use { stream ->
                    val opts = BitmapFactory.Options().apply { inPreferredConfig = android.graphics.Bitmap.Config.RGB_565 }
                    val bmp = BitmapFactory.decodeStream(stream, null, opts)
                    if (bmp != null) {
                        binding.mainBackgroundImage.setImageBitmap(bmp)
                        bgLoaded = true
                    }
                }
            } catch (_: Exception) {}

            if (!bgLoaded) {
                // B) Check resource drawables
                val customBgResId = resources.getIdentifier("custom_main_bg", "drawable", packageName)
                val fallbackBgResId = if (customBgResId != 0) customBgResId else resources.getIdentifier("main_bg", "drawable", packageName)
                if (fallbackBgResId != 0) {
                    binding.mainBackgroundImage.setImageResource(fallbackBgResId)
                } else {
                    // C) Check storage file candidates
                    val customBgCandidates = listOf(
                        File(getExternalFilesDir(null), "main_bg.png"),
                        File(getExternalFilesDir(null), "main_bg.jpg"),
                        File(getExternalFilesDir(null), "god_hand_bg.png"),
                        File(filesDir, "main_bg.png"),
                        File(Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS), "GodHand/main_bg.png"),
                        File(Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS), "GodHand/main_bg.jpg")
                    )
                    val customBgFile = customBgCandidates.firstOrNull { it.exists() && it.length() > 0 }
                    if (customBgFile != null) {
                        val bmp = BitmapFactory.decodeFile(customBgFile.absolutePath)
                        if (bmp != null) {
                            binding.mainBackgroundImage.setImageBitmap(bmp)
                        }
                    }
                }
            }

            // 2. Custom Title Picture Check
            // A) Check assets/title_logo.png first!
            var logoLoaded = false
            try {
                assets.open("title_logo.png").use { stream ->
                    val bmp = BitmapFactory.decodeStream(stream)
                    if (bmp != null) {
                        binding.godHandTitleLogo.setImageBitmap(bmp)
                        binding.godHandTitleLogo.visibility = View.VISIBLE
                        binding.godHandTitleText.visibility = View.GONE
                        binding.godHandSubtitleText.visibility = View.VISIBLE
                        binding.godHandSubtitleText.text = "Android port"
                        logoLoaded = true
                    }
                }
            } catch (_: Exception) {}

            if (!logoLoaded) {
                // B) Check resource drawables first (god_hand_logo.png or title_logo.png in res/drawable)
                val customLogoResId = resources.getIdentifier("god_hand_logo", "drawable", packageName)
                val titleLogoResId = if (customLogoResId != 0) customLogoResId else resources.getIdentifier("title_logo", "drawable", packageName)
                if (titleLogoResId != 0) {
                    binding.godHandTitleLogo.setImageResource(titleLogoResId)
                    binding.godHandTitleLogo.visibility = View.VISIBLE
                    binding.godHandTitleText.visibility = View.GONE
                    binding.godHandSubtitleText.visibility = View.VISIBLE
                } else {
                    // C) Check storage file candidates
                    val customTitleCandidates = listOf(
                        File(getExternalFilesDir(null), "title_logo.png"),
                        File(getExternalFilesDir(null), "god_hand_logo.png"),
                        File(getExternalFilesDir(null), "title_logo.webp"),
                        File(filesDir, "title_logo.png"),
                        File(filesDir, "god_hand_logo.png"),
                        File(Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS), "GodHand/title_logo.png"),
                        File(Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS), "GodHand/god_hand_logo.png")
                    )
                    val customTitleFile = customTitleCandidates.firstOrNull { it.exists() && it.length() > 0 }
                    if (customTitleFile != null) {
                        val bmp = BitmapFactory.decodeFile(customTitleFile.absolutePath)
                        if (bmp != null) {
                            binding.godHandTitleLogo.setImageBitmap(bmp)
                            binding.godHandTitleLogo.visibility = View.VISIBLE
                            binding.godHandTitleText.visibility = View.GONE
                            binding.godHandSubtitleText.visibility = View.VISIBLE
                        }
                    } else {
                        binding.godHandTitleLogo.visibility = View.GONE
                        binding.godHandTitleText.visibility = View.VISIBLE
                        binding.godHandSubtitleText.visibility = View.VISIBLE
                    }
                }
            }
        } catch (_: Exception) {
            // Fallback to default XML vector & typography gracefully
        }
    }

    private fun setupMenuButtons() {
        com.owaissseeee.godhand.ui.UiTokens.attachPressScale(binding.btnMenuPlay)
        com.owaissseeee.godhand.ui.UiTokens.attachPressScale(binding.btnMenuSettings)
        com.owaissseeee.godhand.ui.UiTokens.attachPressScale(binding.btnMenuQuit)

        // 1. Play
        binding.btnMenuPlay.setOnClickListener {
            if (isProcessingIso) return@setOnClickListener
            if (processor.isCacheReady() && isShaderCacheReady()) {
                bootGameActivity()
            } else if (processor.isCacheReady() && !isShaderCacheReady()) {
                startShaderPrecompilation(autoBootOnSuccess = true)
            } else {
                showIsoPromptDialog()
            }
        }

        // 2. SETTINGS BUTTON (Opens 5-Tab Dialog: Graphics, Controls, Sound, Saves, Logs)
        binding.btnMenuSettings.setOnClickListener {
            settings.reload()
            activeSettingsDialog = SettingsDialog(
                context = this,
                settings = settings,
                isMidGame = false,
                onImportSaveRequested = {
                    importSaveLauncher.launch(arrayOf("*/*"))
                },
                onImportQuickSaveRequested = {
                    importQuickSaveLauncher.launch(arrayOf("*/*"))
                },
                onPickTextureFolderRequested = {
                    textureFolderPickerLauncher.launch(null)
                },
                onSettingsChanged = {
                    // Applied immediately
                }
            ).apply {
                setOnDismissListener { activeSettingsDialog = null }
                show()
            }
        }

        // 3. QUIT BUTTON
        binding.btnMenuQuit.setOnClickListener {
            finishAffinity()
        }
    }

    private fun bootGameActivity() {
        val intent = Intent(this@MainActivity, GameActivity::class.java).apply {
            putExtra("rendererIdx", settings.rendererIdx)
            putExtra("resolutionIdx", settings.resolutionIdx)
            putExtra("aspectIdx", settings.aspectIdx)
            putExtra("hudLayoutIdx", settings.hudLayoutIdx)
            putExtra("fpsIdx", settings.fpsIdx)
            putExtra("frameskipIdx", settings.frameskipIdx)
            putExtra("ultraPotatoMode", settings.ultraPotatoMode)
        }
        startActivity(intent)
    }

    /**
     * God Hand styled modal pop-up prompting user to select an ISO if not added yet.
     */
    private fun showIsoPromptDialog() {
        if (isFinishing || isDestroyed) return
        if (isProcessingIso || processor.isCacheReady()) {
            isoPromptDialog?.dismiss()
            isoPromptDialog = null
            return
        }
        if (isoPromptDialog?.isShowing == true) return

        isoPromptDialog = Dialog(this).apply {
            requestWindowFeature(Window.FEATURE_NO_TITLE)
            window?.setBackgroundDrawable(ColorDrawable(Color.TRANSPARENT))
            setCancelable(false)

            val root = LinearLayout(this@MainActivity).apply {
                orientation = LinearLayout.VERTICAL
                setBackgroundResource(R.drawable.dialog_god_hand_bg)
                setPadding(26.dpToPx(), 22.dpToPx(), 26.dpToPx(), 20.dpToPx())
                layoutParams = LinearLayout.LayoutParams(
                    (resources.displayMetrics.widthPixels * 0.72f).toInt().coerceAtMost(500.dpToPx()),
                    LinearLayout.LayoutParams.WRAP_CONTENT
                )
            }

            val title = TextView(this@MainActivity).apply {
                text = "Select God Hand ISO"
                textSize = 18f
                setTextColor(com.owaissseeee.godhand.ui.UiTokens.INK)
                typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
            }

            val desc = TextView(this@MainActivity).apply {
                text = "No game image was found yet. Choose your God Hand (USA) .iso file to prepare game data."
                textSize = 13.5f
                setTextColor(com.owaissseeee.godhand.ui.UiTokens.INK_MUTED)
                setPadding(0, 8.dpToPx(), 0, 20.dpToPx())
            }

            val btnSelect = Button(this@MainActivity).apply {
                text = "Choose .iso file"
                textSize = 14f
                stateListAnimator = null
                com.owaissseeee.godhand.ui.UiTokens.stylePrimaryButton(this, this@MainActivity)
                setOnClickListener {
                    isProcessingIso = true
                    isoPromptDialog?.dismiss()
                    isoPromptDialog = null
                    pickIsoLauncher.launch(arrayOf("*/*"))
                }
            }

            val btnQuit = Button(this@MainActivity).apply {
                text = "Quit"
                textSize = 13.5f
                stateListAnimator = null
                com.owaissseeee.godhand.ui.UiTokens.styleSecondaryButton(this, this@MainActivity, textColor = com.owaissseeee.godhand.ui.UiTokens.INK_MUTED)
                setOnClickListener {
                    dismiss()
                    finishAffinity()
                }
            }

            root.addView(title)
            root.addView(desc)
            root.addView(btnSelect, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 46.dpToPx()
            ))
            root.addView(btnQuit, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 42.dpToPx()
            ).apply { setMargins(0, 8.dpToPx(), 0, 0) })

            setOnDismissListener {
                isoPromptDialog = null
            }

            setContentView(root)
            show()
            com.owaissseeee.godhand.ui.UiTokens.animateDialogOpen(root)
        }
    }

    private fun showProgressDialog(titleText: String) {
        if (progressDialog?.isShowing == true) {
            progressDialogLabel?.text = titleText
            return
        }

        progressDialog = Dialog(this).apply {
            requestWindowFeature(Window.FEATURE_NO_TITLE)
            window?.setBackgroundDrawable(ColorDrawable(Color.TRANSPARENT))
            setCancelable(false)

            val root = LinearLayout(this@MainActivity).apply {
                orientation = LinearLayout.VERTICAL
                setBackgroundResource(R.drawable.dialog_god_hand_bg)
                setPadding(26.dpToPx(), 22.dpToPx(), 26.dpToPx(), 22.dpToPx())
                layoutParams = LinearLayout.LayoutParams(
                    (resources.displayMetrics.widthPixels * 0.72f).toInt().coerceAtMost(500.dpToPx()),
                    LinearLayout.LayoutParams.WRAP_CONTENT
                )
            }

            val title = TextView(this@MainActivity).apply {
                text = "Preparing God Hand"
                textSize = 17f
                setTextColor(com.owaissseeee.godhand.ui.UiTokens.INK)
                typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
            }

            progressDialogLabel = TextView(this@MainActivity).apply {
                text = titleText
                textSize = 13f
                setTextColor(com.owaissseeee.godhand.ui.UiTokens.INK_MUTED)
                setPadding(0, 8.dpToPx(), 0, 16.dpToPx())
            }

            progressDialogBar = ProgressBar(this@MainActivity, null, android.R.attr.progressBarStyleHorizontal).apply {
                isIndeterminate = false
                max = 100
                progress = 0
                progressTintList = android.content.res.ColorStateList.valueOf(com.owaissseeee.godhand.ui.UiTokens.BRASS)
                progressBackgroundTintList = android.content.res.ColorStateList.valueOf(0xFF3A3129.toInt())
            }

            root.addView(title)
            root.addView(progressDialogLabel)
            root.addView(progressDialogBar)

            setContentView(root)
            show()
            com.owaissseeee.godhand.ui.UiTokens.animateDialogOpen(root)
        }
    }

    private fun startCachingPipeline(uri: Uri, isDirectory: Boolean) {
        isProcessingIso = true
        isoPromptDialog?.dismiss()
        isoPromptDialog = null
        showProgressDialog("Extracting God Hand ISO data...")
        lifecycleScope.launch {
            val success = processor.processAndOptimizeGameSource(uri, isDirectory) { prog ->
                runOnUiThread {
                    progressDialogBar?.progress = prog.percent
                    progressDialogLabel?.text = "${prog.stageTitle} (${prog.percent}%)"
                }
            }
            if (success) {
                startShaderPrecompilation()
            } else {
                isProcessingIso = false
                progressDialog?.dismiss()
                Toast.makeText(this@MainActivity, "Failed to parse ISO. Please select a valid God Hand PS2 ISO.", Toast.LENGTH_LONG).show()
                showIsoPromptDialog()
            }
        }
    }

    private fun effectiveWarmResIdx(): Int {
        return if (!settings.ultraPotatoMode && settings.resolutionIdx == 0) 1 else settings.resolutionIdx
    }

    private fun expectedWarmSignature(): String {
        return "v4|res=${effectiveWarmResIdx()}|up=${if (settings.ultraPotatoMode) 1 else 0}"
    }

    private fun startShaderPrecompilation(autoBootOnSuccess: Boolean = false) {
        if (settings.rendererIdx == 1) {
            isProcessingIso = false
            progressDialog?.dismiss()
            if (autoBootOnSuccess) bootGameActivity()
            return
        }
        isProcessingIso = true
        val targetResIdx = effectiveWarmResIdx()
        val targetUltraPotato = settings.ultraPotatoMode
        val targetSig = expectedWarmSignature()
        showProgressDialog("Precompiling Vulkan Shaders...")
        lifecycleScope.launch {
            val resDir = File(processor.cacheDir, "resources")
            val cacheDir = File(processor.cacheDir, "shadercache_pcsx2")
            val warmed = withContext(Dispatchers.IO) {
                if (!cacheDir.exists()) cacheDir.mkdirs()
                processor.ensureResourcesCopied()
                val markerFile = File(cacheDir, ".shader_precompiled_v2")
                val ok = NativeBridge.warmVulkanShaders(
                    resDir.absolutePath,
                    cacheDir.absolutePath,
                    targetResIdx,
                    targetUltraPotato,
                    object : NativeBridge.ProgressListener {
                        override fun onNativeProgress(percent: Int, stage: String, log: String) {
                            runOnUiThread {
                                progressDialogBar?.progress = percent
                                progressDialogLabel?.text = "$log ($percent%)"
                            }
                        }
                    }
                )
                if (ok) {
                    val markerFile = File(cacheDir, ".shader_precompiled_v2")
                    try {
                        markerFile.writeText(targetSig)
                    } catch (_: Exception) {}
                }
                ok
            }

            if (warmed) {
                progressDialogBar?.progress = 100
                progressDialogLabel?.text = "All Vulkan Pipelines Ready (100%)"
                delay(150)
                progressDialog?.dismiss()
                isProcessingIso = false
                if (autoBootOnSuccess) {
                    bootGameActivity()
                } else {
                    Toast.makeText(this@MainActivity, "God Hand Ready! Hit PLAY to enter the ring.", Toast.LENGTH_SHORT).show()
                }
            } else {
                progressDialog?.dismiss()
                isProcessingIso = false
                Toast.makeText(this@MainActivity, "Vulkan shader warm-up unavailable; compiling at launch.", Toast.LENGTH_SHORT).show()
                if (autoBootOnSuccess) {
                    bootGameActivity()
                }
            }
        }
    }

    private fun isShaderCacheReady(): Boolean {
        if (settings.rendererIdx == 1) return true
        val cacheDir = File(processor.cacheDir, "shadercache_pcsx2")
        val markerFile = File(cacheDir, ".shader_precompiled_v2")
        val warmFile = File(cacheDir, "ghr_warm_vulkan.bin")
        if (!markerFile.exists() || !warmFile.exists() || warmFile.length() <= 16L) return false
        return try {
            markerFile.readText().trim() == expectedWarmSignature()
        } catch (_: Exception) {
            false
        }
    }

    private fun updateBottomBadge() {
        val soc = if (Build.VERSION.SDK_INT >= 31) "${Build.SOC_MANUFACTURER} ${Build.SOC_MODEL}".trim() else Build.HARDWARE
        val renderer = if (settings.rendererIdx == 1) "OpenGL ES" else "Vulkan"
        binding.tvBottomBadge.text = "v2.3 · Made by owaissseeee · $soc · $renderer"
    }

    private fun Int.dpToPx(): Int {
        return (this * resources.displayMetrics.density).toInt()
    }
}
