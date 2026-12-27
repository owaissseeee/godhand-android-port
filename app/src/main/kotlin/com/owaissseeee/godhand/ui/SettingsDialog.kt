// app/src/main/kotlin/com/owaissseeee/godhand/ui/SettingsDialog.kt
package com.owaissseeee.godhand.ui

import android.app.Dialog
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.graphics.Color
import android.graphics.drawable.ColorDrawable
import android.graphics.drawable.GradientDrawable
import android.net.Uri
import android.os.Build
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.view.Window
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.widget.*
import com.owaissseeee.godhand.NativeBridge
import com.owaissseeee.godhand.R
import com.owaissseeee.godhand.SaveManager
import com.owaissseeee.godhand.SettingsRepository
import java.io.BufferedReader
import java.io.File
import java.io.InputStreamReader
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

class SettingsDialog(
    context: Context,
    private val settings: SettingsRepository,
    private val isMidGame: Boolean = false,
    private val onEditControlsRequested: (() -> Unit)? = null,
    private val onImportSaveRequested: (() -> Unit)? = null,
    private val onImportQuickSaveRequested: (() -> Unit)? = null,
    private val onPickTextureFolderRequested: (() -> Unit)? = null,
    private val onSaveStateRequested: ((slot: Int) -> Unit)? = null,
    private val onLoadStateRequested: ((slot: Int) -> Unit)? = null,
    private val onSettingsChanged: (() -> Unit)? = null
) : Dialog(context, R.style.Theme_GodHandFullscreenDialog) {

    private var activeTab = 0 // 0: Graphics, 1: Controls, 2: Sound, 3: Saves, 4: Cheats, 5: Logs
    private var lastDeepProfileZip: File? = null
    private val tabButtons = mutableListOf<Button>()
    private lateinit var contentContainer: LinearLayout
    private lateinit var tabTitleTv: TextView
    private lateinit var tabSubtitleTv: TextView

    data class CheatToggleItem(
        val title: String,
        val subtitle: String,
        val isChecked: Boolean,
        val onToggle: (Boolean) -> Unit
    )

    init {
        requestWindowFeature(Window.FEATURE_NO_TITLE)
        window?.setBackgroundDrawable(ColorDrawable(UiTokens.BG))
        window?.setLayout(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT)

        // Root Edge-to-Edge Fullscreen Split-View Layout
        val root = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            setBackgroundColor(UiTokens.BG)
            layoutParams = ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        }

        // ==========================================
        // LEFT SIDEBAR (God Hand Leather Navigation Rail)
        // ==========================================
        val sidebar = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(UiTokens.SIDEBAR)
            setPadding(14.dpToPx(), 18.dpToPx(), 14.dpToPx(), 16.dpToPx())
        }

        // 1. Sidebar Brand Header
        val brandLayout = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(8.dpToPx(), 2.dpToPx(), 8.dpToPx(), 16.dpToPx())
        }
        val appTitle = TextView(context).apply {
            text = if (isMidGame) "PAUSED" else "SETTINGS"
            textSize = 18f
            setTextColor(UiTokens.INK)
            typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
            letterSpacing = 0.04f
        }
        val portCredit = TextView(context).apply {
            text = "God Hand · Made by owaissseeee"
            textSize = 10.5f
            setTextColor(UiTokens.INK_SUBTLE)
            setPadding(0, 2.dpToPx(), 0, 0)
        }
        brandLayout.addView(appTitle)
        brandLayout.addView(portCredit)
        sidebar.addView(brandLayout)

        // 2. Vertical Navigation Tabs
        val tabsList = listOf(
            "GRAPHICS",
            "CONTROLS",
            "SOUND",
            "SAVES",
            "CHEATS",
            "LOGS",
            "DEVELOPER"
        )
        val tabsContainer = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
        }
        for (i in tabsList.indices) {
            val btnTab = Button(context).apply {
                text = tabsList[i]
                textSize = 12.5f
                isAllCaps = true
                stateListAnimator = null
                textAlignment = View.TEXT_ALIGNMENT_VIEW_START
                gravity = Gravity.CENTER_VERTICAL or Gravity.START
                setPadding(12.dpToPx(), 0, 10.dpToPx(), 0)
                letterSpacing = 0.04f
                UiTokens.attachPressScale(this, 0.98f)
                setOnClickListener { selectTab(i) }
            }
            tabButtons.add(btnTab)
            tabsContainer.addView(btnTab, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 38.dpToPx()
            ).apply { setMargins(0, 0, 0, 4.dpToPx()) })
        }
        val tabsScrollView = ScrollView(context).apply {
            isVerticalScrollBarEnabled = false
            overScrollMode = View.OVER_SCROLL_IF_CONTENT_SCROLLS
            addView(tabsContainer, ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT
            ))
        }
        sidebar.addView(tabsScrollView, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f
        ))

        val btnCredits = Button(context).apply {
            text = "CREDITS"
            textSize = 12.5f
            stateListAnimator = null
            UiTokens.styleSecondaryButton(this, context, textColor = UiTokens.INK_MUTED)
            isAllCaps = true
            letterSpacing = 0.04f
            setOnClickListener {
                try {
                    val intent = Intent(Intent.ACTION_VIEW, Uri.parse("https://github.com/owaissseeee/godhand-android-port")).apply {
                        addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                    }
                    context.startActivity(intent)
                } catch (_: Exception) {
                    Toast.makeText(context, "github.com/owaissseeee/godhand-android-port", Toast.LENGTH_LONG).show()
                }
            }
        }
        sidebar.addView(btnCredits, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, 38.dpToPx()
        ).apply { setMargins(0, 8.dpToPx(), 0, 0) })

        if (isMidGame) {
            val btnResume = Button(context).apply {
                text = "RESUME"
                textSize = 13f
                stateListAnimator = null
                typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
                UiTokens.styleSecondaryButton(this, context)
                isAllCaps = true
                letterSpacing = 0.04f
                setOnClickListener {
                    dismiss()
                    onSettingsChanged?.invoke()
                }
            }
            sidebar.addView(btnResume, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 40.dpToPx()
            ).apply { setMargins(0, 6.dpToPx(), 0, 0) })
        }

        root.addView(sidebar, LinearLayout.LayoutParams(
            192.dpToPx(), LinearLayout.LayoutParams.MATCH_PARENT
        ))

        // Hairline vertical divider separating sidebar & content
        val sideDivider = View(context).apply {
            setBackgroundColor(UiTokens.DIVIDER)
        }
        root.addView(sideDivider, LinearLayout.LayoutParams(
            1.dpToPx(), LinearLayout.LayoutParams.MATCH_PARENT
        ))

        // ==========================================
        // RIGHT MAIN CONTENT AREA (Full Screen)
        // ==========================================
        val rightPane = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(UiTokens.BG)
            setPadding(24.dpToPx(), 18.dpToPx(), 24.dpToPx(), 14.dpToPx())
        }

        // Right Pane Header
        val headerLayout = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(0, 0, 0, 10.dpToPx())
        }

        val titleRow = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }

        val titleContainer = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
        }
        tabTitleTv = TextView(context).apply {
            text = "GRAPHICS"
            textSize = 18f
            setTextColor(UiTokens.INK)
            typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
            letterSpacing = 0.04f
        }
        tabSubtitleTv = TextView(context).apply {
            text = "Renderer, resolution, frame rate, and image tuning"
            textSize = 12f
            setTextColor(UiTokens.INK_MUTED)
            setPadding(0, 2.dpToPx(), 0, 0)
        }
        titleContainer.addView(tabTitleTv)
        titleContainer.addView(tabSubtitleTv)

        val btnCloseCross = ImageButton(context).apply {
            setImageResource(R.drawable.ic_close_clean)
            scaleType = ImageView.ScaleType.CENTER_INSIDE
            contentDescription = "Close"
            background = UiTokens.rippleButtonBg(context, UiTokens.SURFACE, 0x26F2E6CE, stroke = UiTokens.STROKE, radiusDp = 20f)
            setPadding(9.dpToPx(), 9.dpToPx(), 9.dpToPx(), 9.dpToPx())
            isClickable = true
            isFocusable = true
            UiTokens.attachPressScale(this, 0.94f)
            setOnClickListener {
                dismiss()
                onSettingsChanged?.invoke()
            }
        }

        titleRow.addView(titleContainer, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        titleRow.addView(btnCloseCross, LinearLayout.LayoutParams(38.dpToPx(), 38.dpToPx()).apply {
            setMargins(10.dpToPx(), 0, 0, 0)
        })

        headerLayout.addView(titleRow, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT
        ))

        val divider = View(context).apply {
            setBackgroundColor(UiTokens.DIVIDER)
        }
        headerLayout.addView(divider, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, 1.dpToPx()
        ).apply { setMargins(0, 12.dpToPx(), 0, 0) })

        rightPane.addView(headerLayout)

        // Scrollable Content
        val scrollContent = ScrollView(context).apply {
            isVerticalScrollBarEnabled = true
        }
        contentContainer = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(0, 4.dpToPx(), 4.dpToPx(), 16.dpToPx())
        }
        scrollContent.addView(contentContainer)
        rightPane.addView(scrollContent, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f
        ))

        root.addView(rightPane, LinearLayout.LayoutParams(
            0, LinearLayout.LayoutParams.MATCH_PARENT, 1f
        ))

        setContentView(root)
        selectTab(0)
        UiTokens.animateDialogOpen(root)
    }

    @Suppress("DEPRECATION")
    private fun applyFullscreenWindow() {
        val w = window ?: return
        w.setLayout(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            w.attributes = w.attributes.apply {
                layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
            }
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            w.setDecorFitsSystemWindows(false)
            w.insetsController?.let { controller ->
                controller.hide(WindowInsets.Type.statusBars() or WindowInsets.Type.navigationBars())
                controller.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            }
        } else {
            w.decorView.systemUiVisibility = (
                View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                    or View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                    or View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                    or View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                    or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                    or View.SYSTEM_UI_FLAG_FULLSCREEN
            )
        }
    }

    override fun onStart() {
        super.onStart()
        applyFullscreenWindow()
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) {
            applyFullscreenWindow()
        }
    }

    fun refreshActiveTab() {
        buildTabContent()
    }

    private fun showCheatsWarningDialog(onConfirmed: () -> Unit) {
        val warnDialog = Dialog(context).apply {
            requestWindowFeature(Window.FEATURE_NO_TITLE)
            window?.setBackgroundDrawable(ColorDrawable(Color.TRANSPARENT))
        }
        val root = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundResource(R.drawable.dialog_god_hand_bg)
            setPadding(32.dpToPx(), 26.dpToPx(), 32.dpToPx(), 26.dpToPx())
            layoutParams = LinearLayout.LayoutParams(
                (context.resources.displayMetrics.widthPixels * 0.58f).toInt().coerceAtMost(520.dpToPx()),
                LinearLayout.LayoutParams.WRAP_CONTENT
            )
        }
        val title = TextView(context).apply {
            text = "Enable cheats?"
            textSize = 18f
            setTextColor(UiTokens.DANGER)
            typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
        }
        val msg = TextView(context).apply {
            text = "Memory modifiers change combat balance and game progression. Continue to the cheats menu?"
            textSize = 13.5f
            setTextColor(UiTokens.INK_MUTED)
            setPadding(0, 8.dpToPx(), 0, 20.dpToPx())
        }
        val row = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
        }
        val btnCancel = Button(context).apply {
            text = "Go back"
            textSize = 13.5f
            stateListAnimator = null
            UiTokens.styleSecondaryButton(this, context)
            setOnClickListener {
                warnDialog.dismiss()
            }
        }
        val btnProceed = Button(context).apply {
            text = "Show cheats"
            textSize = 13.5f
            stateListAnimator = null
            UiTokens.stylePrimaryButton(this, context)
            setOnClickListener {
                settings.hasSeenCheatsWarning = true
                warnDialog.dismiss()
                onConfirmed()
            }
        }
        val btnH = 44.dpToPx()
        row.addView(btnCancel, LinearLayout.LayoutParams(0, btnH, 1f).apply { setMargins(0, 0, 8.dpToPx(), 0) })
        row.addView(btnProceed, LinearLayout.LayoutParams(0, btnH, 1f).apply { setMargins(8.dpToPx(), 0, 0, 0) })

        root.addView(title)
        root.addView(msg)
        root.addView(row)
        warnDialog.setContentView(root)
        warnDialog.show()
        UiTokens.animateDialogOpen(root)
    }

    private fun selectTab(idx: Int) {
        if (idx == 4 && !settings.hasSeenCheatsWarning) {
            showCheatsWarningDialog {
                selectTab(4)
            }
            return
        }
        activeTab = idx
        for (i in tabButtons.indices) {
            val b = tabButtons[i]
            if (i == activeTab) {
                b.background = UiTokens.rippleButtonBg(context, UiTokens.BRASS_SOFT, 0x26D89B34, radiusDp = 4f)
                b.setTextColor(UiTokens.BRASS)
                b.typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
            } else {
                b.background = UiTokens.rippleButtonBg(context, Color.TRANSPARENT, 0x1AF2E6CE, radiusDp = 4f)
                b.setTextColor(UiTokens.INK_MUTED)
                b.typeface = android.graphics.Typeface.create("sans-serif", android.graphics.Typeface.NORMAL)
            }
        }

        when (activeTab) {
            0 -> {
                tabTitleTv.text = "GRAPHICS"
                tabSubtitleTv.text = "Renderer, internal resolution, aspect ratio, frame rate, and image tuning"
            }
            1 -> {
                tabTitleTv.text = "CONTROLS"
                tabSubtitleTv.text = "Gamepad routing, sticks, haptics, and on-screen button layout"
            }
            2 -> {
                tabTitleTv.text = "SOUND"
                tabSubtitleTv.text = "Channel volumes, audio latency, and output scheduling"
            }
            3 -> {
                tabTitleTv.text = "SAVES"
                tabSubtitleTv.text = "Quick save states, memory card backups, export, and import"
            }
            4 -> {
                tabTitleTv.text = "CHEATS"
                tabSubtitleTv.text = "Live memory modifiers and USA uncensor patch"
            }
            5 -> {
                tabTitleTv.text = "LOGS"
                tabSubtitleTv.text = "Engine diagnostics, frame-drop records, and GS dumps"
            }
            6 -> {
                tabTitleTv.text = "DEVELOPER"
                tabSubtitleTv.text = "Deep profiler export and async VIF queue tuning"
            }
        }

        buildTabContent()
        UiTokens.animateTabContentIn(contentContainer)
    }

    private fun buildTabContent() {
        contentContainer.removeAllViews()
        when (activeTab) {
            0 -> buildGraphicsTab()
            1 -> buildControlsTab()
            2 -> buildSoundTab()
            3 -> buildSavesTab()
            4 -> buildCheatsTab()
            5 -> buildLogsTab()
            6 -> buildDeveloperTab()
        }
    }

    // ==========================================
    // 0. GRAPHICS TAB
    // ==========================================
    private fun buildGraphicsTab() {
        addSectionHeader("GPU RENDERING ENGINE")

        addSpinnerRow(
            if (isMidGame) "Graphics Renderer (Set in Main Menu)" else "Graphics Renderer",
            listOf(
                "Vulkan (PCSX2-GS - High Performance Default)",
                "OpenGL ES (Safe Compatibility - Qualcomm & Mali)"
            ),
            settings.rendererIdx,
            enabled = !isMidGame
        ) { pos ->
            settings.rendererIdx = pos
        }

        val resOptions = if (settings.ultraPotatoMode) {
            listOf(
                "0.5x (Super Ultra Low - 256x224 Potato Mode)",
                "0.75x (Performance Boost - Mali / Adreno Mid-Range)",
                "1.0x (Native PS2 512x448 - Authentic Console Default)",
                "2.0x (1024x896 2x HD - Flagship Balanced)",
                "3.0x (1536x1344 3x FHD+)",
                "4.0x (2048x1792 4x QHD)"
            )
        } else {
            listOf(
                "0.75x (Performance Boost - Mali / Adreno Mid-Range)",
                "1.0x (Native PS2 512x448 - Authentic Console Default)",
                "2.0x (1024x896 2x HD - Flagship Balanced)",
                "3.0x (1536x1344 3x FHD+)",
                "4.0x (2048x1792 4x QHD)"
            )
        }
        val resOffset = if (settings.ultraPotatoMode) 0 else 1
        if (!settings.ultraPotatoMode && settings.resolutionIdx == 0) {
            settings.resolutionIdx = 1
        }
        val selectedResPos = (settings.resolutionIdx - resOffset).coerceIn(0, resOptions.size - 1)

        addSpinnerRow(
            "Internal Resolution",
            resOptions,
            selectedResPos
        ) { pos ->
            val actualIdx = pos + resOffset
            settings.resolutionIdx = actualIdx
            if (isMidGame) {
                NativeBridge.setResolutionScale(actualIdx)
            }
        }

        addSpinnerRow(
            if (isMidGame) "Aspect Ratio (Set in Main Menu)" else "Aspect Ratio",
            listOf("16:9 Widescreen (Native FOV)", "4:3 Original (Pillarboxed)", "Full Screen (Device Aspect - Edge-to-Edge - Default)"),
            settings.aspectIdx,
            enabled = !isMidGame
        ) { pos ->
            settings.aspectIdx = pos
            if (isMidGame) {
                NativeBridge.setAspectRatio(pos)
            }
        }

        addSpinnerRow(
            "Target Frame Rate",
            listOf("30 FPS (Authentic PS2)", "60 FPS (Smooth 60 Hz)"),
            settings.fpsIdx
        ) { pos ->
            settings.fpsIdx = pos
            if (isMidGame) {
                NativeBridge.setFpsMode(pos)
            }
        }

        addSpinnerRow(
            "Frameskip Engine",
            listOf(
                "Off (Full 1:1 Rendering - Default)",
                "Skip 1 Frame (Mild Potato Boost)"
            ),
            settings.frameskipIdx
        ) { pos ->
            settings.frameskipIdx = pos
            if (isMidGame) {
                NativeBridge.setFrameskipMode(pos)
            }
        }

        addSwitchRow(
            "Thermal Auto-Resolution",
            "Automatically steps down Internal Resolution only when Android reports heavy thermal throttling (Android 11+). Never alters 30/60 FPS pacing. (Default: OFF)",
            settings.thermalAutoResolution
        ) { enabled ->
            settings.thermalAutoResolution = enabled
            if (!enabled && isMidGame) {
                val safeRes = if (!settings.ultraPotatoMode && settings.resolutionIdx == 0) 1 else settings.resolutionIdx
                NativeBridge.setResolutionScale(safeRes)
            }
        }

        addSwitchRow(
            "Ultra Potato Mode (Max FPS)",
            "CPU-focused Max FPS mode: unlocks the 0.5x resolution option above, skips shadows, cloth physics, heavy emitter particles, and audio reverb, uses nearest filtering, and trims texture cache. (Default: OFF)",
            settings.ultraPotatoMode
        ) { enabled ->
            settings.ultraPotatoMode = enabled
            if (!enabled && settings.resolutionIdx == 0) {
                settings.resolutionIdx = 1
                if (isMidGame) {
                    NativeBridge.setResolutionScale(1)
                }
            }
            if (isMidGame) {
                NativeBridge.setUltraPotatoMode(enabled)
            }
            buildTabContent()
        }

        addSectionHeader("IMAGE QUALITY & FILTERS")

        addSpinnerRow(
            "AMD CAS Sharpening",
            listOf(
                "Off",
                "Sharpen Only (Default - Crisp & Fast)",
                "Upscale + Sharpen"
            ),
            settings.casModeIdx
        ) { pos ->
            settings.casModeIdx = pos
            if (isMidGame) {
                NativeBridge.setGraphicsOption("cas", pos.toString())
            }
        }

        addSpinnerRow(
            "CAS Sharpness",
            listOf("20%", "40% (Default)", "60%", "80%", "100%"),
            ((settings.casSharpness - 20) / 20).coerceIn(0, 4)
        ) { pos ->
            val pct = (pos + 1) * 20
            settings.casSharpness = pct
            if (isMidGame) {
                NativeBridge.setGraphicsOption("cas_sharpness", pct.toString())
            }
        }

        addSwitchRow(
            "Anti-Aliasing (FXAA)",
            "Softens jagged edges at low GPU cost. Off by default for maximum FPS.",
            settings.fxaaEnabled
        ) { enabled ->
            settings.fxaaEnabled = enabled
            if (isMidGame) {
                NativeBridge.setGraphicsOption("fxaa", if (enabled) "1" else "0")
            }
            if (enabled && settings.casModeIdx != 0 && settings.resolutionIdx >= 2) {
                Toast.makeText(
                    context,
                    "Warning: FXAA + CAS both active at high resolution adds 2 fullscreen passes and extra heat.",
                    Toast.LENGTH_LONG
                ).show()
            }
            buildTabContent()
        }

        if (settings.fxaaEnabled && settings.casModeIdx != 0 && settings.resolutionIdx >= 2) {
            val warnTv = TextView(context).apply {
                text = "FXAA and CAS are both active at 2x or higher (2 extra fullscreen passes per frame). Disable one if the phone heats up."
                textSize = 11f
                setTextColor(UiTokens.WARN)
                setPadding(12.dpToPx(), 4.dpToPx(), 12.dpToPx(), 8.dpToPx())
            }
            contentContainer.addView(warnTv)
        }

        addSpinnerRow(
            "Texture Filtering",
            listOf("Nearest (Crisp / Fast)", "Bilinear (Forced Smooth)", "PS2 Default (Recommended)"),
            settings.textureFilteringIdx
        ) { pos ->
            settings.textureFilteringIdx = pos
            if (isMidGame) {
                NativeBridge.setGraphicsOption("anisotropy", "0")
                NativeBridge.setGraphicsOption("texture_filtering", pos.toString())
            }
        }

        addSpinnerRow(
            "Blending Accuracy",
            listOf("Minimum (Fast Default)", "Basic (Better Bloom & Shadows)"),
            settings.blendingIdx
        ) { pos ->
            settings.blendingIdx = pos
            if (isMidGame) {
                NativeBridge.setGraphicsOption("blending", pos.toString())
            }
        }

        addSwitchRow(
            "Character Detail (High-Poly LOD)",
            "Prevents characters from dropping to low-poly LOD meshes at distance. Default ON for Mid-Range & High-End.",
            settings.characterDetailEnabled
        ) { enabled ->
            settings.characterDetailEnabled = enabled
            if (isMidGame) {
                NativeBridge.setCharacterDetailEnabled(enabled)
            }
        }

        addSpinnerRow(
            "Smoke & Dust Filter",
            listOf(
                "Full (Default on Mid/High-End)",
                "Reduced (50% Smoke & No Heat-Haze)",
                "Off (Default on Potato - Max Combat FPS)"
            ),
            settings.smokeFilterIdx
        ) { pos ->
            settings.smokeFilterIdx = pos
            if (isMidGame) {
                NativeBridge.setSmokeFilterMode(pos)
            }
        }

        addSectionHeader("HD CUSTOM TEXTURE INJECTION")

        addSwitchRow(
            "Enable HD Custom Textures",
            "Loads replacement textures at runtime (PCSX2 format: DDS & PNG). Zero performance overhead when not replacing.",
            settings.customTexturesEnabled
        ) { enabled ->
            settings.customTexturesEnabled = enabled
            if (enabled && settings.customTexturePath.isNotBlank()) {
                NativeBridge.setCustomTextureDirectory(settings.customTexturePath)
            } else {
                NativeBridge.setCustomTextureDirectory("")
            }
            buildTabContent()
        }

        if (settings.customTexturesEnabled) {
            val pathCard = LinearLayout(context).apply {
                orientation = LinearLayout.VERTICAL
                background = UiTokens.cardDrawable(context)
                setPadding(14.dpToPx(), 10.dpToPx(), 14.dpToPx(), 10.dpToPx())
            }
            val tvPathHeader = TextView(context).apply {
                text = "Texture pack directory"
                textSize = 11.5f
                typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
                setTextColor(UiTokens.BRASS)
            }
            val tvPath = TextView(context).apply {
                text = settings.customTexturePath
                textSize = 11f
                setTextColor(UiTokens.INK_MUTED)
                setPadding(0, 3.dpToPx(), 0, 10.dpToPx())
                setOnClickListener {
                    showEditCustomTexturePathDialog()
                }
            }
            pathCard.addView(tvPathHeader)
            pathCard.addView(tvPath)

            val btnRow = LinearLayout(context).apply {
                orientation = LinearLayout.HORIZONTAL
            }
            val btnPick = Button(context).apply {
                text = "Browse"
                textSize = 12f
                stateListAnimator = null
                UiTokens.stylePrimaryButton(this, context)
                setOnClickListener {
                    if (android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.R && !android.os.Environment.isExternalStorageManager()) {
                        android.widget.Toast.makeText(context, "Please grant All Files Access so textures can be loaded", android.widget.Toast.LENGTH_LONG).show()
                        try {
                            val intent = android.content.Intent(android.provider.Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION).apply {
                                data = android.net.Uri.parse("package:${context.packageName}")
                            }
                            context.startActivity(intent)
                        } catch (_: Exception) {
                            try {
                                context.startActivity(android.content.Intent(android.provider.Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION))
                            } catch (_: Exception) {}
                        }
                    }
                    onPickTextureFolderRequested?.invoke()
                }
            }
            val btnEdit = Button(context).apply {
                text = "Edit path"
                textSize = 12f
                stateListAnimator = null
                UiTokens.styleSecondaryButton(this, context)
                setOnClickListener {
                    showEditCustomTexturePathDialog()
                }
            }
            val btnReset = Button(context).apply {
                text = "Reset"
                textSize = 12f
                stateListAnimator = null
                UiTokens.styleSecondaryButton(this, context, textColor = UiTokens.INK_MUTED)
                setOnClickListener {
                    settings.customTexturePath = "/storage/emulated/0/Download/GodHand_Textures/SLUS-21503"
                    NativeBridge.setCustomTextureDirectory(settings.customTexturePath)
                    buildTabContent()
                }
            }
            btnRow.addView(btnPick, LinearLayout.LayoutParams(0, 38.dpToPx(), 1.1f).apply { setMargins(0, 0, 5.dpToPx(), 0) })
            btnRow.addView(btnEdit, LinearLayout.LayoutParams(0, 38.dpToPx(), 1.1f).apply { setMargins(5.dpToPx(), 0, 5.dpToPx(), 0) })
            btnRow.addView(btnReset, LinearLayout.LayoutParams(0, 38.dpToPx(), 0.9f))
            pathCard.addView(btnRow)

            contentContainer.addView(pathCard, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { setMargins(0, 0, 0, 7.dpToPx()) })
        }
    }

    private fun showEditCustomTexturePathDialog() {
        val input = android.widget.EditText(context).apply {
            setText(settings.customTexturePath)
            setTextColor(UiTokens.INK)
            setHintTextColor(UiTokens.INK_SUBTLE)
            hint = "/storage/emulated/0/.../SLUS-21503"
            textSize = 12.5f
            background = UiTokens.cardDrawable(context)
            setPadding(12.dpToPx(), 10.dpToPx(), 12.dpToPx(), 10.dpToPx())
            setSingleLine(true)
        }
        val container = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(16.dpToPx(), 8.dpToPx(), 16.dpToPx(), 8.dpToPx())
            addView(input)
        }

        android.app.AlertDialog.Builder(context)
            .setTitle("Edit HD texture path")
            .setMessage("Enter the absolute folder path containing your replacement textures:")
            .setView(container)
            .setPositiveButton("SAVE") { _, _ ->
                var newPath = input.text.toString().trim()
                if (newPath.isNotBlank()) {
                    if (newPath.startsWith("/sdcard/")) {
                        newPath = "/storage/emulated/0/" + newPath.substring("/sdcard/".length)
                    }
                    settings.customTexturePath = newPath
                    settings.customTexturesEnabled = true
                    NativeBridge.setCustomTextureDirectory(newPath)
                    android.widget.Toast.makeText(context, "HD Texture Path Set: $newPath", android.widget.Toast.LENGTH_SHORT).show()
                    buildTabContent()
                }
            }
            .setNegativeButton("CANCEL", null)
            .show()
    }

    // ==========================================
    // 1. CONTROLS TAB
    // ==========================================
    private fun buildControlsTab() {
        addSectionHeader("CONTROLLER & INPUT ROUTING")

        addSpinnerRow(
            "Controller Mode",
            listOf("Auto-Detect (Touch + Gamepad)", "Touchscreen Only", "Physical Gamepad Only"),
            settings.controllerMode
        ) { pos ->
            settings.controllerMode = pos
        }

        addSwitchRow(
            "Auto-Hide Touch Controls",
            "Hides on-screen virtual buttons when a Bluetooth/USB controller is connected.",
            settings.autoHideTouchOnGamepad
        ) { checked ->
            settings.autoHideTouchOnGamepad = checked
        }

        addSwitchRow(
            "Direct Menu Touch",
            "Direct touch & native finger-scrolling for all original PS2 menus (Title, Pause, Techniques, Shop, etc.).",
            settings.menuDirectTouchEnabled
        ) { checked ->
            settings.menuDirectTouchEnabled = checked
            com.owaissseeee.godhand.NativeBridge.setMenuTouchEnabled(checked)
            onSettingsChanged?.invoke()
        }

        addSwitchRow(
            "Show Menu Debug Boxes",
            "Display visual hitboxes and state tracking overlay for PS2 menu direct touch navigation.",
            settings.showMenuDebugBoxes
        ) { checked ->
            settings.showMenuDebugBoxes = checked
            onSettingsChanged?.invoke()
        }

        addSwitchRow(
            "Sticky Left Stick (Walk/Run)",
            "Left analog stick holds direction when released near the outer edge.",
            settings.leftStickSticky
        ) { checked ->
            settings.leftStickSticky = checked
        }

        addSwitchRow(
            "Sticky Right Stick (Dodge/Weave)",
            "Right stick springs smoothly to center after quick dodge gestures.",
            settings.rightStickSticky
        ) { checked ->
            settings.rightStickSticky = checked
        }

        addSpinnerRow(
            "Dodge Input Style",
            listOf("Right Analog Stick (Default)", "Screen Swipe Gestures", "Dedicated Dodge D-Pad Buttons"),
            settings.dodgeMode
        ) { pos ->
            settings.dodgeMode = pos
        }

        addSliderRow(
            "On-Screen Controls Opacity",
            (settings.touchControlsOpacity * 100).toInt(),
            min = 10,
            max = 100,
            unit = "%"
        ) { pct ->
            settings.touchControlsOpacity = pct / 100.0f
        }

        addSpinnerRow(
            "FPS & Performance HUD",
            listOf("Compact (FPS & Frame Time)", "Detailed Debug (Frame Times Graph + Pacing)", "Hidden (Clean Screen)"),
            settings.fpsOverlayMode
        ) { pos ->
            settings.fpsOverlayMode = pos
        }

        addSectionHeader("VIBRATIONS")

        val vibSubOptionsContainer = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            visibility = if (settings.vibrationEnabled) View.VISIBLE else View.GONE
        }

        addSwitchRow(
            "Enable Vibrations",
            "Master toggle for all vibration and haptic feedback.",
            settings.vibrationEnabled
        ) { checked ->
            settings.vibrationEnabled = checked
            vibSubOptionsContainer.visibility = if (checked) View.VISIBLE else View.GONE
            onSettingsChanged?.invoke()
        }

        contentContainer.addView(vibSubOptionsContainer, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT
        ))

        addSwitchRow(
            "Touch Vibrations",
            "Very soft pulse when pressing menu debug boxes or UI buttons (gameplay buttons & sliding stay silent).",
            settings.touchVibrationEnabled,
            targetContainer = vibSubOptionsContainer
        ) { checked ->
            settings.touchVibrationEnabled = checked
            onSettingsChanged?.invoke()
        }

        addSwitchRow(
            "In-Game Vibration",
            "Gentle mobile-tuned rumble synced to PS2 combat & world events.",
            settings.inGameVibrationEnabled,
            targetContainer = vibSubOptionsContainer
        ) { checked ->
            settings.inGameVibrationEnabled = checked
            onSettingsChanged?.invoke()
        }

        addSliderRow(
            "Vibration Strength",
            settings.vibrationStrength,
            min = 10,
            max = 100,
            unit = "%",
            targetContainer = vibSubOptionsContainer
        ) { pct ->
            settings.vibrationStrength = pct
            onSettingsChanged?.invoke()
        }

        if (isMidGame && onEditControlsRequested != null) {
            val btnEdit = Button(context).apply {
                text = "Reposition on-screen buttons"
                textSize = 13f
                stateListAnimator = null
                typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
                UiTokens.stylePrimaryButton(this, context)
                setOnClickListener {
                    onEditControlsRequested.invoke()
                    dismiss()
                }
            }
            contentContainer.addView(btnEdit, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 44.dpToPx()
            ).apply { setMargins(0, 12.dpToPx(), 0, 0) })
        }
    }

    // ==========================================
    // 2. SOUND TAB
    // ==========================================
    private fun buildSoundTab() {
        addSectionHeader("SEPARATED AUDIO CHANNELS & MASTER VOLUME")

        addSliderRow(
            "Master Volume",
            (settings.masterVolume * 100).toInt(),
            min = 0,
            max = 100,
            unit = "%"
        ) { pct ->
            val vol = pct / 100.0f
            settings.masterVolume = vol
            settings.audioVolume = vol
            if (isMidGame) {
                NativeBridge.setAudioChannelVolumes(vol, settings.bgmVolume, settings.sfxVolume, settings.voiceVolume)
            }
        }

        addSliderRow(
            "BGM & Music Volume",
            (settings.bgmVolume * 100).toInt(),
            min = 0,
            max = 100,
            unit = "%"
        ) { pct ->
            val vol = pct / 100.0f
            settings.bgmVolume = vol
            if (isMidGame) {
                NativeBridge.setAudioChannelVolumes(settings.masterVolume, settings.bgmVolume, settings.sfxVolume, settings.voiceVolume)
            }
        }

        addSliderRow(
            "Sound Effects (SFX) Volume",
            (settings.sfxVolume * 100).toInt(),
            min = 0,
            max = 100,
            unit = "%"
        ) { pct ->
            val vol = pct / 100.0f
            settings.sfxVolume = vol
            if (isMidGame) {
                NativeBridge.setAudioChannelVolumes(settings.masterVolume, settings.bgmVolume, settings.sfxVolume, settings.voiceVolume)
            }
        }

        addSliderRow(
            "Character Voice Volume",
            (settings.voiceVolume * 100).toInt(),
            min = 0,
            max = 100,
            unit = "%"
        ) { pct ->
            val vol = pct / 100.0f
            settings.voiceVolume = vol
            if (isMidGame) {
                NativeBridge.setAudioChannelVolumes(settings.masterVolume, settings.bgmVolume, settings.sfxVolume, settings.voiceVolume)
            }
        }

        addSectionHeader("AUDIO LATENCY & SPU2 SCHEDULING")

        addSpinnerRow(
            "Audio Scheduling",
            listOf(
                "Real-time (Lowest Latency - High-End Chips)",
                "Balanced (Zero Crackle - Recommended)",
                "Safe Headroom Buffer (Helio G35 / Low-End Potato Cores)"
            ),
            settings.audioSchedulingIdx
        ) { pos ->
            settings.audioSchedulingIdx = pos
            if (isMidGame) {
                NativeBridge.setAudioConfig(pos, settings.audioBufferSizeIdx)
            }
        }

        addSpinnerRow(
            "Audio Stream Buffer Size",
            listOf(
                "1024 frames (~21.3 ms)",
                "2048 frames (~42.6 ms - Glitch-Free Default)",
                "4096 frames (~85.3 ms - Maximum Underrun Protection)"
            ),
            settings.audioBufferSizeIdx
        ) { pos ->
            settings.audioBufferSizeIdx = pos
            if (isMidGame) {
                NativeBridge.setAudioConfig(settings.audioSchedulingIdx, pos)
            }
        }
    }

    // ==========================================
    // 3. SAVES TAB
    // ==========================================
    private fun buildSavesTab() {
        addSectionHeader("INSTANT SAVE STATES (ZERO PERFORMANCE LOSS)")

        val stateDir = (context.getExternalFilesDir("savestates") ?: File(context.filesDir, "savestates")).absolutePath
        val activeSlot = settings.activeSaveStateSlot

        // Slot Selector Buttons (1 to 5)
        val slotButtonsRow = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, 4.dpToPx(), 0, 6.dpToPx())
        }

        for (slot in 1..5) {
            val btnSlot = Button(context).apply {
                text = "Slot $slot"
                textSize = 12f
                isAllCaps = false
                stateListAnimator = null
                typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
                val isSelected = (slot == activeSlot)
                background = UiTokens.rippleButtonBg(
                    context,
                    if (isSelected) UiTokens.BRASS_SOFT else UiTokens.SURFACE,
                    0x26D89B34,
                    stroke = if (isSelected) UiTokens.BRASS else UiTokens.DIVIDER,
                    strokeWidthDp = 1,
                    radiusDp = 4f
                )
                setTextColor(if (isSelected) UiTokens.BRASS else UiTokens.INK_MUTED)
                UiTokens.attachPressScale(this, 0.96f)
                setOnClickListener {
                    settings.activeSaveStateSlot = slot
                    buildTabContent()
                }
            }
            slotButtonsRow.addView(btnSlot, LinearLayout.LayoutParams(0, 38.dpToPx(), 1f).apply {
                setMargins(if (slot > 1) 5.dpToPx() else 0, 0, 0, 0)
            })
        }
        contentContainer.addView(slotButtonsRow)

        // Slot Info Card
        val slotInfoRaw = NativeBridge.getStateInfo(activeSlot, stateDir)
        val stateCard = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            background = UiTokens.cardDrawable(context)
            setPadding(14.dpToPx(), 12.dpToPx(), 14.dpToPx(), 12.dpToPx())
        }
        val tvStateTitle = TextView(context).apply {
            text = if (!slotInfoRaw.isNullOrEmpty()) "Slot $activeSlot saved" else "Slot $activeSlot empty"
            textSize = 13f
            typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
            setTextColor(if (!slotInfoRaw.isNullOrEmpty()) UiTokens.OK else UiTokens.INK_MUTED)
        }
        val tvStateDetails = TextView(context).apply {
            if (!slotInfoRaw.isNullOrEmpty()) {
                val parts = slotInfoRaw.split("|")
                val timestamp = parts.getOrNull(0)?.toLongOrNull() ?: 0L
                val stage = parts.getOrNull(1) ?: "Stage 1-1"
                val hp = parts.getOrNull(2) ?: "100"
                val dateStr = SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.getDefault()).format(Date(timestamp))
                text = "$stage  ·  HP $hp%  ·  $dateStr\nstate_slot_$activeSlot.state (~36 MB)"
            } else {
                text = "No quick save in Slot $activeSlot yet. Save below or press Select + L1 in-game."
            }
            textSize = 11.5f
            setTextColor(UiTokens.INK_MUTED)
            setPadding(0, 4.dpToPx(), 0, 0)
        }
        stateCard.addView(tvStateTitle)
        stateCard.addView(tvStateDetails)
        contentContainer.addView(stateCard)

        // Save & Load Buttons
        val stateActionsRow = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, 8.dpToPx(), 0, 10.dpToPx())
        }
        val btnSaveState = Button(context).apply {
            text = "Save to slot $activeSlot"
            textSize = 12.5f
            stateListAnimator = null
            typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
            UiTokens.stylePrimaryButton(this, context)
            setOnClickListener {
                tvStateTitle.text = "Saving slot $activeSlot..."
                tvStateDetails.text = "Capturing RDRAM, VRAM, and EE hardware state..."
                onSaveStateRequested?.invoke(activeSlot)
                postDelayed({
                    if (activeTab == 3) {
                        buildTabContent()
                    }
                }, 250)
            }
        }
        val btnLoadState = Button(context).apply {
            text = "Load slot $activeSlot"
            textSize = 12.5f
            stateListAnimator = null
            typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
            UiTokens.styleSecondaryButton(this, context, textColor = UiTokens.BRASS, stroke = UiTokens.BRASS_STROKE)
            isEnabled = !slotInfoRaw.isNullOrEmpty()
            alpha = if (isEnabled) 1.0f else 0.45f
            setOnClickListener {
                onLoadStateRequested?.invoke(activeSlot)
            }
        }
        stateActionsRow.addView(btnSaveState, LinearLayout.LayoutParams(0, 42.dpToPx(), 1f).apply { setMargins(0, 0, 6.dpToPx(), 0) })
        stateActionsRow.addView(btnLoadState, LinearLayout.LayoutParams(0, 42.dpToPx(), 1f).apply { setMargins(6.dpToPx(), 0, 0, 0) })
        contentContainer.addView(stateActionsRow)

        // Quick Save Export / Import / Clear Row
        val stateManageRow = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, 0, 0, 10.dpToPx())
        }
        val btnExportQuick = Button(context).apply {
            text = "EXPORT STATES"
            textSize = 10.5f
            typeface = android.graphics.Typeface.DEFAULT_BOLD
            setBackgroundResource(R.drawable.btn_god_hand_secondary)
            setTextColor(0xFFFFFFFF.toInt())
            setOnClickListener {
                Toast.makeText(context, "Exporting quick save states...", Toast.LENGTH_SHORT).show()
                Thread {
                    val (ok, result) = SaveManager.exportQuickSavesToZip(context)
                    post {
                        if (ok) {
                            val file = File(result)
                            Toast.makeText(context, "Exported: ${file.name}\nCopied to Downloads/GodHand_Saves!", Toast.LENGTH_LONG).show()
                            SaveManager.shareSaveZip(context, file)
                            if (activeTab == 3) buildTabContent()
                        } else {
                            Toast.makeText(context, result, Toast.LENGTH_LONG).show()
                        }
                    }
                }.start()
            }
        }
        val btnImportQuick = Button(context).apply {
            text = "IMPORT STATE"
            textSize = 10.5f
            typeface = android.graphics.Typeface.DEFAULT_BOLD
            setBackgroundResource(R.drawable.btn_god_hand_secondary)
            setTextColor(0xFFFDE047.toInt())
            setOnClickListener {
                if (onImportQuickSaveRequested != null) {
                    onImportQuickSaveRequested.invoke()
                } else {
                    Toast.makeText(context, "Quick save import is unavailable here.", Toast.LENGTH_SHORT).show()
                }
            }
        }
        val btnClearQuick = Button(context).apply {
            text = "CLEAR STATES"
            textSize = 10.5f
            typeface = android.graphics.Typeface.DEFAULT_BOLD
            setBackgroundResource(R.drawable.btn_god_hand_secondary)
            setTextColor(0xFFF87171.toInt())
            setOnClickListener {
                android.app.AlertDialog.Builder(context)
                    .setTitle("Clear Quick Saves & Loads?")
                    .setMessage("This will delete all saved quick state slots (state_slot_1..5.state). Your PS2 memory card save will not be touched.")
                    .setPositiveButton("Clear All") { _, _ ->
                        val (_, msg) = SaveManager.clearQuickSaves(context)
                        Toast.makeText(context, msg, Toast.LENGTH_SHORT).show()
                        buildTabContent()
                    }
                    .setNegativeButton("Cancel", null)
                    .show()
            }
        }
        stateManageRow.addView(btnExportQuick, LinearLayout.LayoutParams(0, 38.dpToPx(), 1f).apply { setMargins(0, 0, 3.dpToPx(), 0) })
        stateManageRow.addView(btnImportQuick, LinearLayout.LayoutParams(0, 38.dpToPx(), 1f).apply { setMargins(3.dpToPx(), 0, 3.dpToPx(), 0) })
        stateManageRow.addView(btnClearQuick, LinearLayout.LayoutParams(0, 38.dpToPx(), 1f).apply { setMargins(3.dpToPx(), 0, 0, 0) })
        contentContainer.addView(stateManageRow)

        addSectionHeader("PS2 MEMORY CARD STATUS")

        val saveInfo = SaveManager.getActiveSaveInfo(context)
        val statusCard = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundResource(R.drawable.card_god_hand)
            setPadding(16.dpToPx(), 12.dpToPx(), 16.dpToPx(), 12.dpToPx())
        }

        val tvStatus = TextView(context).apply {
            text = if (saveInfo != null) "Active save detected" else "No save data found yet"
            textSize = 13f
            typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
            setTextColor(if (saveInfo != null) UiTokens.OK else UiTokens.BRASS)
        }
        val tvDetails = TextView(context).apply {
            text = if (saveInfo != null) {
                val dateStr = SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.getDefault()).format(Date(saveInfo.lastModified))
                val sizeKb = (saveInfo.totalBytes / 1024.0).toInt()
                val typeLabel = if (saveInfo.isRawMemoryCard) "Raw 8MB memory card (.ps2)" else "Folder save"
                "${saveInfo.folderName} ($typeLabel)\n$sizeKb KB  ·  ${saveInfo.fileCount} file(s)  ·  Modified $dateStr"
            } else {
                "No God Hand save detected (Mcd001.ps2). Save at any in-game save point."
            }
            textSize = 11.5f
            setTextColor(UiTokens.INK_MUTED)
            setPadding(0, 4.dpToPx(), 0, 0)
        }
        statusCard.addView(tvStatus)
        statusCard.addView(tvDetails)
        contentContainer.addView(statusCard)

        addSectionHeader("Save actions")

        val btnRow = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, 4.dpToPx(), 0, 10.dpToPx())
        }

        val btnExport = Button(context).apply {
            text = "Export save"
            textSize = 12.5f
            stateListAnimator = null
            typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
            UiTokens.stylePrimaryButton(this, context)
            setOnClickListener {
                val (ok, result) = SaveManager.exportSaveToZip(context)
                if (ok) {
                    val file = File(result)
                    Toast.makeText(context, "Exported: ${file.name}\nCopied to Downloads/GodHand_Saves", Toast.LENGTH_LONG).show()
                    SaveManager.shareSaveZip(context, file)
                    buildTabContent()
                } else {
                    Toast.makeText(context, result, Toast.LENGTH_LONG).show()
                }
            }
        }

        val btnImport = Button(context).apply {
            text = "Import save"
            textSize = 12.5f
            stateListAnimator = null
            typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
            UiTokens.styleSecondaryButton(this, context, textColor = UiTokens.BRASS, stroke = UiTokens.BRASS_STROKE)
            setOnClickListener {
                if (onImportSaveRequested != null) {
                    onImportSaveRequested.invoke()
                } else {
                    Toast.makeText(context, "Save import is available via the Main Menu settings.", Toast.LENGTH_SHORT).show()
                }
            }
        }

        btnRow.addView(btnExport, LinearLayout.LayoutParams(0, 42.dpToPx(), 1f).apply { setMargins(0, 0, 5.dpToPx(), 0) })
        btnRow.addView(btnImport, LinearLayout.LayoutParams(0, 42.dpToPx(), 1f).apply { setMargins(5.dpToPx(), 0, 0, 0) })
        contentContainer.addView(btnRow)

        val btnClearCurrentSave = Button(context).apply {
            text = "Clear current save"
            textSize = 12f
            stateListAnimator = null
            typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.NORMAL)
            UiTokens.styleDangerButton(this, context)
            setOnClickListener {
                android.app.AlertDialog.Builder(context)
                    .setTitle("Clear current PS2 save?")
                    .setMessage("This will permanently delete the active God Hand save folder and any stray .ps2 files in app storage. Back up first with Export save if needed.")
                    .setPositiveButton("Clear save") { _, _ ->
                        val (_, msg) = SaveManager.clearCurrentSave(context)
                        Toast.makeText(context, msg, Toast.LENGTH_LONG).show()
                        buildTabContent()
                    }
                    .setNegativeButton("Cancel", null)
                    .show()
            }
        }
        contentContainer.addView(
            btnClearCurrentSave,
            LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 40.dpToPx()).apply {
                setMargins(0, 0, 0, 10.dpToPx())
            }
        )

        addSectionHeader("Local save snapshots")
        val backups = SaveManager.listLocalBackups(context)
        if (backups.isEmpty()) {
            val emptyTv = TextView(context).apply {
                text = "No backup archives yet. Export a save to create a local snapshot."
                textSize = 11.5f
                setTextColor(UiTokens.INK_SUBTLE)
                setPadding(2.dpToPx(), 4.dpToPx(), 0, 8.dpToPx())
            }
            contentContainer.addView(emptyTv)
        } else {
            for (bk in backups) {
                val itemRow = LinearLayout(context).apply {
                    orientation = LinearLayout.HORIZONTAL
                    gravity = Gravity.CENTER_VERTICAL
                    background = UiTokens.cardDrawable(context)
                    setPadding(14.dpToPx(), 10.dpToPx(), 10.dpToPx(), 10.dpToPx())
                }
                val infoCol = LinearLayout(context).apply {
                    orientation = LinearLayout.VERTICAL
                }
                val nameTv = TextView(context).apply {
                    text = bk.name
                    textSize = 12f
                    typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
                    setTextColor(UiTokens.INK)
                }
                val dateStr = SimpleDateFormat("yyyy-MM-dd HH:mm", Locale.getDefault()).format(Date(bk.lastModified()))
                val sizeStr = "${bk.length() / 1024} KB"
                val subTv = TextView(context).apply {
                    text = "$dateStr  ·  $sizeStr"
                    textSize = 10.5f
                    setTextColor(UiTokens.INK_MUTED)
                }
                infoCol.addView(nameTv)
                infoCol.addView(subTv)

                val btnRestore = Button(context).apply {
                    text = "Restore"
                    textSize = 11f
                    stateListAnimator = null
                    UiTokens.styleSecondaryButton(this, context, textColor = UiTokens.BRASS, stroke = UiTokens.BRASS_STROKE)
                    setOnClickListener {
                        val (ok, msg) = SaveManager.restoreBackup(context, bk)
                        Toast.makeText(context, msg, Toast.LENGTH_SHORT).show()
                        if (ok) buildTabContent()
                    }
                }

                val btnShare = Button(context).apply {
                    text = "Share"
                    textSize = 11f
                    stateListAnimator = null
                    UiTokens.styleSecondaryButton(this, context, textColor = UiTokens.INK_MUTED)
                    setOnClickListener {
                        SaveManager.shareSaveZip(context, bk)
                    }
                }

                itemRow.addView(infoCol, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
                itemRow.addView(btnRestore, LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, 34.dpToPx()).apply { setMargins(4.dpToPx(), 0, 4.dpToPx(), 0) })
                itemRow.addView(btnShare, LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, 34.dpToPx()))
                contentContainer.addView(itemRow, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT).apply { setMargins(0, 0, 0, 6.dpToPx()) })
            }
        }
    }

    // ==========================================
    // 4. CHEATS & MODS TAB (NEW)
    // ==========================================
    private fun buildCheatsTab() {
        // Section 1: Health & Protection
        addSectionHeader("HEALTH & PROTECTION")
        addCheatsGrid(listOf(
            CheatToggleItem(
                title = "Infinite Health",
                subtitle = "Locks HP strictly to current or Max HP without ever overflowing",
                isChecked = settings.cheatInfiniteHealth
            ) { checked ->
                settings.cheatInfiniteHealth = checked
                NativeBridge.setCheatBool("inf_health", checked)
            },
            CheatToggleItem(
                title = "Invulnerability",
                subtitle = "Unleashed God Hand evasion: attacks whiff cleanly & enemies cannot grab",
                isChecked = settings.cheatInvincibility
            ) { checked ->
                settings.cheatInvincibility = checked
                NativeBridge.setCheatBool("invincibility", checked)
            },
            CheatToggleItem(
                title = "Max Health Capacity",
                subtitle = "Sets permanent max capacity to full VitalMax (360) without gauge overflow",
                isChecked = settings.cheatMaxHealthCapacity
            ) { checked ->
                settings.cheatMaxHealthCapacity = checked
                NativeBridge.setCheatBool("max_hp_cap", checked)
            }
        ))

        // Section 2: Resources & Currency
        addSectionHeader("RESOURCES & CURRENCY")
        addCheatsGrid(listOf(
            CheatToggleItem(
                title = "Infinite Gold",
                subtitle = "Locks currency to 999,999 Gold for shop purchases & techniques",
                isChecked = settings.cheatInfiniteGold
            ) { checked ->
                settings.cheatInfiniteGold = checked
                NativeBridge.setCheatBool("inf_gold", checked)
            },
            CheatToggleItem(
                title = "Infinite Roulette Orbs",
                subtitle = "Keeps all active Roulette Orbs (up to current/6 max) permanently filled",
                isChecked = settings.cheatInfiniteOrbs
            ) { checked ->
                settings.cheatInfiniteOrbs = checked
                NativeBridge.setCheatBool("inf_orbs", checked)
            },
            CheatToggleItem(
                title = "Max Roulette Orbs",
                subtitle = "Expands Roulette capacity to full 6 Orbs cleanly",
                isChecked = settings.cheatMaxRouletteOrbs
            ) { checked ->
                settings.cheatMaxRouletteOrbs = checked
                NativeBridge.setCheatBool("max_roulette_orbs", checked)
            }
        ))

        // Section 3: Combat, Techniques & Meters
        addSectionHeader("COMBAT, TECHNIQUES & METERS")
        addCheatsGrid(listOf(
            CheatToggleItem(
                title = "Infinite Tension Gauge",
                subtitle = "God Hand meter remains completely full; infinite Unleash",
                isChecked = settings.cheatInfiniteTension
            ) { checked ->
                settings.cheatInfiniteTension = checked
                NativeBridge.setCheatBool("inf_tension", checked)
            },
            CheatToggleItem(
                title = "Enable Double God Hand",
                subtitle = "Dwinash custom ASM mod: Activates two glowing God Hands",
                isChecked = settings.cheatDoubleGodHand
            ) { checked ->
                settings.cheatDoubleGodHand = checked
                NativeBridge.setCheatBool("double_god_hand", checked)
            },
            CheatToggleItem(
                title = "All Techniques & Roulette",
                subtitle = "Code Master: Unlocks all moves in Technique Menu + All Roulette Moves",
                isChecked = settings.cheatAllTechniques
            ) { checked ->
                settings.cheatAllTechniques = checked
                NativeBridge.setCheatBool("all_techniques", checked)
            },
            CheatToggleItem(
                title = "Always Run Forward",
                subtitle = "Starts running directly from forward tilt without dash entry",
                isChecked = settings.cheatAlwaysRun
            ) { checked ->
                settings.cheatAlwaysRun = checked
                NativeBridge.setCheatBool("always_run", checked)
            },
            CheatToggleItem(
                title = "Azel Dodge (Fast Quick-Step)",
                subtitle = "Gives Gene Azel's fast long-distance dodge (auto-active when Play As Azel)",
                isChecked = settings.cheatAzelDodge
            ) { checked ->
                settings.cheatAzelDodge = checked
                NativeBridge.setCheatBool("azel_dodge", checked)
            },
            CheatToggleItem(
                title = "Freeze Roulette Timer",
                subtitle = "Locks the Roulette wheel countdown at infinite time when enabled",
                isChecked = settings.cheatFreezeRoulette
            ) { checked ->
                settings.cheatFreezeRoulette = checked
                NativeBridge.setCheatBool("freeze_roulette", checked)
            },
            CheatToggleItem(
                title = "Uncensor Patch (USA)",
                subtitle = "Restores Dead Pan roulette, Chihuahua Curry & uncensored disc textures",
                isChecked = settings.cheatUncensorPatch
            ) { checked ->
                settings.cheatUncensorPatch = checked
                NativeBridge.setCheatBool("uncensor_patch", checked)
            }
        ))

        addSpinnerRow(
            "Player Attack Damage Multiplier",
            listOf(
                "1x (Standard Game Damage)",
                "2x (Double Attack Power)",
                "999 (One-Hit Kill - Max Technique Power)"
            ),
            settings.cheatDamageMultiplier
        ) { pos ->
            settings.cheatDamageMultiplier = pos
            NativeBridge.setCheatInt("damage_multiplier", pos)
        }

        addSpinnerRow(
            "Difficulty Level Meter Lock",
            listOf("Normal (Dynamic Adaptive)", "Lock to Level DIE (Maximum Challenge)", "Lock to Level 1 (Casual/Easy)"),
            settings.cheatDifficultyLock
        ) { pos ->
            settings.cheatDifficultyLock = pos
            NativeBridge.setCheatInt("difficulty_lock", pos)
        }

        // Section 4: Cosmetics, Casino & Unlockables
        addSectionHeader("Cosmetics, casino & unlocks")

        addSpinnerRow(
            "Play As (Die & retry or checkpoint / cutscene to apply)",
            listOf(
                "Gene (Default Hero)",
                "Azel (Rival Devil Hand - Model, Combat, Voice & Cutscenes)"
            ),
            settings.cheatPlayAsCharacter
        ) { pos ->
            settings.cheatPlayAsCharacter = pos
            NativeBridge.setCheatInt("play_as_character", pos)
        }

        addSpinnerRow(
            "Gene Costume (Die & retry or checkpoint to apply)",
            listOf(
                "Default (Normal Leather Coat)",
                "Devil Hand (Demon Outfit)",
                "Karate Gi (White Martial Arts)",
                "Carnival / Samba Outfit"
            ),
            settings.cheatGeneCostume
        ) { pos ->
            settings.cheatGeneCostume = pos
            NativeBridge.setCheatInt("gene_costume", pos)
        }

        addSpinnerRow(
            "Olivia Costume Modifier",
            listOf("Default (Normal Western)", "Bunny Girl Outfit"),
            settings.cheatOliviaCostume
        ) { pos ->
            settings.cheatOliviaCostume = pos
            NativeBridge.setCheatInt("olivia_costume", pos)
        }

        addCheatsGrid(listOf(
            CheatToggleItem(
                title = "Casino Gift Tickets (x99)",
                subtitle = "Instantly grants 99 Casino Slots Gift Box Tickets",
                isChecked = settings.cheatCasinoTickets
            ) { checked ->
                settings.cheatCasinoTickets = checked
                NativeBridge.setCheatBool("casino_tickets", checked)
            },
            CheatToggleItem(
                title = "Casino Slots Always Win",
                subtitle = "Guarantees winning jackpot payouts on casino slot spins",
                isChecked = settings.cheatCasinoAlwaysWin
            ) { checked ->
                settings.cheatCasinoAlwaysWin = checked
                NativeBridge.setCheatBool("casino_always_win", checked)
            },
            CheatToggleItem(
                title = "Unlock Complete Jukebox",
                subtitle = "Unlocks full jukebox disc playlist + Secret A, C, D shop tracks",
                isChecked = settings.cheatUnlockJukebox
            ) { checked ->
                settings.cheatUnlockJukebox = checked
                NativeBridge.setCheatBool("unlock_jukebox", checked)
            }
        ))
    }

    // ==========================================
    // 5. LOGS TAB
    // ==========================================
    private fun buildLogsTab() {
        addSectionHeader("FREEZE DETECTOR & ENGINE LOGS")

        // Switch to toggle spike logging (Zero overhead when turned off, default ON)
        var spikeLoggingOn = settings.perfSpikeLoggingEnabled
        addSwitchRow(
            "Automatic Freeze & Frame Drop Logger",
            "Zero-overhead telemetry. Captures hardware state on engine freezes (>=100ms) or stutter.",
            spikeLoggingOn
        ) { enabled ->
            spikeLoggingOn = enabled
            settings.perfSpikeLoggingEnabled = enabled
            NativeBridge.setSpikeLoggingEnabled(enabled)
            val msg = if (enabled) "Freeze & Spike detector ENABLED" else "Spike detector DISABLED (0 overhead)"
            Toast.makeText(context, msg, Toast.LENGTH_SHORT).show()
        }

        val logView = TextView(context).apply {
            setTextColor(0xFFA89682.toInt())
            textSize = 9.5f
            typeface = android.graphics.Typeface.MONOSPACE
            setBackgroundColor(0xFF100A06.toInt())
            setPadding(12.dpToPx(), 12.dpToPx(), 12.dpToPx(), 12.dpToPx())
        }

        val controlRow = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, 4.dpToPx(), 0, 6.dpToPx())
        }

        fun fetchSessionLogs() {
            com.owaissseeee.godhand.GodHandCrashHelper.syncOsExitReasons(context)
            val crashLog = try { NativeBridge.getCrashLog() } catch (_: Throwable) { null }
            val spikeLog = try { NativeBridge.getSessionSpikeLog() } catch (_: Throwable) { null }

            val sb = StringBuilder()
            if (!crashLog.isNullOrBlank()) {
                sb.append("[CRASH & ABNORMAL EXIT LOG]\n")
                sb.append(crashLog.trim()).append("\n\n")
            }
            sb.append("[SESSION FREEZE & SPIKE LOG - PERSISTENT]\n")
            if (spikeLog.isNullOrBlank()) {
                sb.append("No performance spikes or engine freezes recorded in this APK session.")
            } else {
                sb.append(spikeLog.trim())
            }
            logView.text = sb.toString()
        }

        val btnRefresh = Button(context).apply {
            text = "Refresh"
            textSize = 11.5f
            stateListAnimator = null
            UiTokens.styleSecondaryButton(this, context, textColor = UiTokens.BRASS, stroke = UiTokens.BRASS_STROKE)
            setOnClickListener { fetchSessionLogs() }
        }
        val btnCopy = Button(context).apply {
            text = "Copy"
            textSize = 11.5f
            stateListAnimator = null
            UiTokens.styleSecondaryButton(this, context)
            setOnClickListener {
                val clip = ClipData.newPlainText("GodHandLogs", logView.text)
                (context.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager).setPrimaryClip(clip)
                Toast.makeText(context, "Logs copied to clipboard", Toast.LENGTH_SHORT).show()
            }
        }
        val btnClear = Button(context).apply {
            text = "Clear"
            textSize = 11.5f
            stateListAnimator = null
            UiTokens.styleSecondaryButton(this, context, textColor = UiTokens.INK_MUTED)
            setOnClickListener {
                com.owaissseeee.godhand.GodHandCrashHelper.clearAllLogs(context)
                logView.text = "[SESSION & CRASH LOGS CLEARED]"
                Toast.makeText(context, "Logs cleared", Toast.LENGTH_SHORT).show()
            }
        }
        val btnSysLogcat = Button(context).apply {
            text = "OS logcat"
            textSize = 11.5f
            stateListAnimator = null
            UiTokens.styleSecondaryButton(this, context)
            setOnClickListener {
                logView.text = "Reading OS logcat in background..."
                Thread {
                    try {
                        val process = Runtime.getRuntime().exec("logcat -d")
                        val reader = BufferedReader(InputStreamReader(process.inputStream))
                        val sb = StringBuilder()
                        var line: String?
                        val tags = listOf("pcsx2", "GodHand", "ps2", "vulkan", "recomp", "DEBUG", "AndroidRuntime", "fatal")
                        while (reader.readLine().also { line = it } != null) {
                            val l = line ?: continue
                            if (tags.any { l.contains(it, ignoreCase = true) }) {
                                sb.append(l).append("\n")
                            }
                        }
                        process.waitFor()
                        val result = if (sb.isEmpty()) "[OS LOGCAT] No recent engine messages." else sb.toString()
                        logView.post { logView.text = result }
                    } catch (e: Exception) {
                        logView.post { logView.text = "[OS LOGCAT] Error: ${e.message}" }
                    }
                }.start()
            }
        }

        controlRow.addView(btnRefresh, LinearLayout.LayoutParams(0, 36.dpToPx(), 1f).apply { setMargins(0, 0, 4.dpToPx(), 0) })
        controlRow.addView(btnCopy, LinearLayout.LayoutParams(0, 36.dpToPx(), 1f).apply { setMargins(4.dpToPx(), 0, 4.dpToPx(), 0) })
        controlRow.addView(btnClear, LinearLayout.LayoutParams(0, 36.dpToPx(), 1f).apply { setMargins(4.dpToPx(), 0, 4.dpToPx(), 0) })
        controlRow.addView(btnSysLogcat, LinearLayout.LayoutParams(0, 36.dpToPx(), 1f).apply { setMargins(4.dpToPx(), 0, 0, 0) })
        contentContainer.addView(controlRow)

        val btnGsDump = Button(context).apply {
            text = "Capture GS dump (.gs)"
            textSize = 12f
            stateListAnimator = null
            typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
            UiTokens.stylePrimaryButton(this, context)
            setOnClickListener {
                Toast.makeText(context, "Capturing GS Dump on next frame...", Toast.LENGTH_SHORT).show()
                Thread {
                    val exportDir = try {
                        val d = File("/storage/emulated/0/Download/GodHand_GSDumps")
                        if (!d.exists()) d.mkdirs()
                        if (d.exists() && d.canWrite()) d else context.getExternalFilesDir("GSDumps") ?: context.filesDir
                    } catch (e: Exception) {
                        context.getExternalFilesDir("GSDumps") ?: context.filesDir
                    }
                    val dumpPath = NativeBridge.captureGsDump(exportDir.absolutePath)
                    post {
                        if (dumpPath.isNotBlank() && !dumpPath.startsWith("ERROR")) {
                            val clip = ClipData.newPlainText("GSDumpPath", dumpPath)
                            (context.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager).setPrimaryClip(clip)
                            Toast.makeText(context, "GS dump saved: $dumpPath (path copied)", Toast.LENGTH_LONG).show()
                            logView.text = "[GS DUMP CAPTURED SUCCESS]\nFile: $dumpPath\nTransfer this file to PC and open in PCSX2 Debugger.\n\n" + logView.text
                        } else {
                            Toast.makeText(context, "GS Dump: $dumpPath", Toast.LENGTH_LONG).show()
                        }
                    }
                }.start()
            }
        }
        contentContainer.addView(btnGsDump, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, 40.dpToPx()
        ).apply { setMargins(0, 6.dpToPx(), 0, 5.dpToPx()) })

        val btnLogsDeepExport = Button(context).apply {
            text = "Export deep profile (.zip)"
            textSize = 12f
            stateListAnimator = null
            typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
            UiTokens.styleSecondaryButton(this, context, textColor = UiTokens.BRASS, stroke = UiTokens.BRASS_STROKE)
            setOnClickListener {
                Toast.makeText(context, "Building Deep Profile ZIP...", Toast.LENGTH_SHORT).show()
                isEnabled = false
                Thread {
                    val res = com.owaissseeee.godhand.DeepProfilerExporter.export(context, settings)
                    logView.post {
                        isEnabled = true
                        if (res.ok && res.zipFile != null) {
                            lastDeepProfileZip = res.zipFile
                            logView.text = "[DEEP PROFILE EXPORTED]\n${res.message}\n(Path copied to clipboard — share via Developer -> Share ZIP)\n\n" + logView.text
                            Toast.makeText(context, res.message, Toast.LENGTH_LONG).show()
                            com.owaissseeee.godhand.DeepProfilerExporter.shareZip(context, res.zipFile)
                        } else {
                            logView.text = "[DEEP PROFILE EXPORT FAILED]\n${res.message}\n\n" + logView.text
                            Toast.makeText(context, res.message, Toast.LENGTH_LONG).show()
                        }
                    }
                }.start()
            }
        }
        contentContainer.addView(btnLogsDeepExport, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, 40.dpToPx()
        ).apply { setMargins(0, 2.dpToPx(), 0, 8.dpToPx()) })

        val logScroll = ScrollView(context).apply {
            isNestedScrollingEnabled = true
            setOnTouchListener { v, _ ->
                v.parent?.requestDisallowInterceptTouchEvent(true)
                false
            }
        }
        val hScroll = HorizontalScrollView(context).apply {
            addView(logView)
        }
        logScroll.addView(hScroll)
        contentContainer.addView(logScroll, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, 260.dpToPx()
        ))

        fetchSessionLogs() // Instantaneous! 0 ms!
    }

    // ==========================================
    // 6. DEVELOPER TAB
    // ==========================================
    private fun buildDeveloperTab() {
        addSectionHeader("DEEP PROFILER (0% COST WHEN OFF)")

        val profStatusTv = TextView(context).apply {
            textSize = 10.5f
            typeface = android.graphics.Typeface.MONOSPACE
            setTextColor(0xFFFDE68A.toInt())
            setBackgroundColor(0xFF100A06.toInt())
            setPadding(10.dpToPx(), 8.dpToPx(), 10.dpToPx(), 8.dpToPx())
        }
        fun refreshProfSummary() {
            val txt = try { NativeBridge.getDeepProfilerSummary() } catch (_: Throwable) { null }
            profStatusTv.text = txt ?: if (settings.deepProfilerEnabled) {
                "Profiler: ON (waiting for frames...)"
            } else {
                "Profiler: OFF (0% overhead — no thread, no GPU timestamps, no table wrap)"
            }
        }
        refreshProfSummary()
        contentContainer.addView(profStatusTv, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply { setMargins(0, 2.dpToPx(), 0, 6.dpToPx()) })

        fun syncDeepProfState() {
            try {
                NativeBridge.setDeepProfilerMissingVuDir(
                    com.owaissseeee.godhand.DeepProfilerExporter.getMissingVuDumpDir(context).absolutePath
                )
                NativeBridge.setDeepProfilerEnabled(settings.deepProfilerEnabled, settings.deepProfilerFlags())
            } catch (_: Throwable) {}
            refreshProfSummary()
        }

        addSwitchRow(
            "Enable Deep Profiler",
            "Default OFF (zero overhead). Captures CPU/GPU/EE/VU1/GS/shaders/TBDR/DMA/IOP/audio, uncompiled funcs, and merged drop/freeze anomalies.",
            settings.deepProfilerEnabled
        ) { enabled ->
            settings.deepProfilerEnabled = enabled
            syncDeepProfState()
        }

        addSwitchRow(
            "Exact Dispatched Function Timing",
            "Wraps dispatch table dynamically while profiler is ON for exact calls, self/inclusive ms, max ms, and caller edges. Restored when OFF.",
            settings.deepProfilerExactFuncs
        ) { enabled ->
            settings.deepProfilerExactFuncs = enabled
            if (settings.deepProfilerEnabled) syncDeepProfState()
        }

        addSwitchRow(
            "Capture Missing VU1/VU0 Microprograms",
            "Saves raw ≤16 KB .bin files for uncompiled VU images into the exported ZIP for future AOT compilation.",
            settings.deepProfilerCaptureMissingVu1
        ) { enabled ->
            settings.deepProfilerCaptureMissingVu1 = enabled
            if (settings.deepProfilerEnabled) syncDeepProfState()
        }

        val profBtnRow = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, 6.dpToPx(), 0, 4.dpToPx())
        }
        val btnExportProf = Button(context).apply {
            text = "Export profile (.zip)"
            textSize = 11.5f
            stateListAnimator = null
            typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
            UiTokens.stylePrimaryButton(this, context)
        }
        val btnShareProf = Button(context).apply {
            text = "Share ZIP"
            textSize = 11.5f
            stateListAnimator = null
            UiTokens.styleSecondaryButton(this, context)
            isEnabled = (lastDeepProfileZip?.exists() == true)
            alpha = if (isEnabled) 1f else 0.45f
            setOnClickListener {
                val zf = lastDeepProfileZip
                if (zf == null || !com.owaissseeee.godhand.DeepProfilerExporter.shareZip(context, zf)) {
                    Toast.makeText(context, "Export a profile ZIP first.", Toast.LENGTH_SHORT).show()
                }
            }
        }
        btnExportProf.setOnClickListener {
            btnExportProf.isEnabled = false
            profStatusTv.text = "Exporting REPORT.md, JSON, CSV, missing items, logcat, and ZIP..."
            Thread {
                val res = com.owaissseeee.godhand.DeepProfilerExporter.export(context, settings)
                btnExportProf.post {
                    btnExportProf.isEnabled = true
                    if (res.ok && res.zipFile != null) {
                        lastDeepProfileZip = res.zipFile
                        btnShareProf.isEnabled = true
                        btnShareProf.alpha = 1f
                        profStatusTv.text = "Exported: ${res.message}\n(Path copied to clipboard)"
                        Toast.makeText(context, res.message, Toast.LENGTH_LONG).show()
                    } else {
                        profStatusTv.text = "Export failed: ${res.message}"
                        Toast.makeText(context, res.message, Toast.LENGTH_LONG).show()
                    }
                }
            }.start()
        }
        val btnProfRefresh = Button(context).apply {
            text = "Refresh"
            textSize = 11.5f
            stateListAnimator = null
            UiTokens.styleSecondaryButton(this, context, textColor = UiTokens.BRASS, stroke = UiTokens.BRASS_STROKE)
            setOnClickListener { refreshProfSummary() }
        }
        val btnProfReset = Button(context).apply {
            text = "Reset"
            textSize = 11.5f
            stateListAnimator = null
            UiTokens.styleSecondaryButton(this, context, textColor = UiTokens.INK_MUTED)
            setOnClickListener {
                try { NativeBridge.resetDeepProfiler() } catch (_: Throwable) {}
                refreshProfSummary()
                Toast.makeText(context, "Deep Profiler session reset", Toast.LENGTH_SHORT).show()
            }
        }
        profBtnRow.addView(btnExportProf, LinearLayout.LayoutParams(0, 38.dpToPx(), 1.5f).apply { setMargins(0, 0, 4.dpToPx(), 0) })
        profBtnRow.addView(btnShareProf, LinearLayout.LayoutParams(0, 38.dpToPx(), 1.0f).apply { setMargins(4.dpToPx(), 0, 4.dpToPx(), 0) })
        profBtnRow.addView(btnProfRefresh, LinearLayout.LayoutParams(0, 38.dpToPx(), 0.9f).apply { setMargins(4.dpToPx(), 0, 4.dpToPx(), 0) })
        profBtnRow.addView(btnProfReset, LinearLayout.LayoutParams(0, 38.dpToPx(), 0.8f).apply { setMargins(4.dpToPx(), 0, 0, 0) })
        contentContainer.addView(profBtnRow, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply { setMargins(0, 0, 0, 12.dpToPx()) })

        addSectionHeader("Async VIF / VU1 queue limits")

        val statusTv = TextView(context).apply {
            textSize = 11.5f
            setTextColor(UiTokens.INK_MUTED)
            setPadding(2.dpToPx(), 2.dpToPx(), 4.dpToPx(), 8.dpToPx())
        }
        fun refreshStatusText() {
            val depth = try { NativeBridge.getAsyncVifQueueDepth() } catch (_: Throwable) { 0 }
            val jobs = settings.devMaxQueuedJobs
            val gifMb = (settings.devMaxQueuedGifKb / 1024).coerceIn(1, 32)
            statusTv.text = "Live VU1 Queue: Q$depth  |  Active Limits: kMaxQueuedJobs=$jobs, kMaxQueuedGifBytes=${gifMb} MB (Defaults: 12 / 6 MB)"
        }
        refreshStatusText()
        contentContainer.addView(statusTv)

        addSliderRow(
            "kMaxQueuedJobs (Async VU1 Job Cap)",
            settings.devMaxQueuedJobs,
            min = 1,
            max = 128,
            unit = " jobs"
        ) { jobs ->
            settings.devMaxQueuedJobs = jobs
            NativeBridge.setAsyncVifQueueLimits(jobs, settings.devMaxQueuedGifKb * 1024)
            refreshStatusText()
        }

        val currentGifMb = (settings.devMaxQueuedGifKb / 1024).coerceIn(1, 32)
        addSliderRow(
            "kMaxQueuedGifBytes (GIF Staging Cap)",
            currentGifMb,
            min = 1,
            max = 32,
            unit = " MB"
        ) { mb ->
            val kb = mb * 1024
            settings.devMaxQueuedGifKb = kb
            NativeBridge.setAsyncVifQueueLimits(settings.devMaxQueuedJobs, kb * 1024)
            refreshStatusText()
        }

        val btnRow = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, 8.dpToPx(), 0, 4.dpToPx())
        }
        val btnReset = Button(context).apply {
            text = "Reset defaults (12 / 6 MB)"
            textSize = 12f
            stateListAnimator = null
            UiTokens.styleSecondaryButton(this, context, textColor = UiTokens.BRASS, stroke = UiTokens.BRASS_STROKE)
            setPadding(14.dpToPx(), 8.dpToPx(), 14.dpToPx(), 8.dpToPx())
            setOnClickListener {
                settings.devMaxQueuedJobs = 12
                settings.devMaxQueuedGifKb = 6144
                NativeBridge.setAsyncVifQueueLimits(12, 6144 * 1024)
                buildTabContent()
            }
        }
        val btnRefresh = Button(context).apply {
            text = "Refresh live queue"
            textSize = 12f
            stateListAnimator = null
            UiTokens.styleSecondaryButton(this, context)
            setPadding(14.dpToPx(), 8.dpToPx(), 14.dpToPx(), 8.dpToPx())
            setOnClickListener { refreshStatusText() }
        }
        btnRow.addView(btnReset, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply { marginEnd = 10.dpToPx() })
        btnRow.addView(btnRefresh, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT
        ))
        contentContainer.addView(btnRow)
    }

    // ==========================================
    // UI BUILDER HELPERS
    // ==========================================
    private fun addSectionHeader(title: String) {
        val tv = TextView(context).apply {
            text = title.uppercase(Locale.US)
            textSize = 11.5f
            setTextColor(UiTokens.BRASS)
            typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
            letterSpacing = 0.06f
            setPadding(2.dpToPx(), 16.dpToPx(), 0, 7.dpToPx())
        }
        contentContainer.addView(tv)
    }

    private fun addSpinnerRow(label: String, options: List<String>, currentIdx: Int, enabled: Boolean = true, onSelect: (Int) -> Unit) {
        val row = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(14.dpToPx(), 8.dpToPx(), 12.dpToPx(), 8.dpToPx())
            gravity = Gravity.CENTER_VERTICAL
            background = UiTokens.cardDrawable(context)
        }
        val tv = TextView(context).apply {
            text = label
            setTextColor(if (enabled) UiTokens.INK else UiTokens.INK_SUBTLE)
            textSize = 12.5f
            typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.NORMAL)
        }
        var isInitial = true
        val sp = Spinner(context).apply {
            val adapterImpl = object : ArrayAdapter<String>(context, android.R.layout.simple_spinner_item, options) {
                override fun getView(position: Int, convertView: View?, parent: ViewGroup): View {
                    val v = super.getView(position, convertView, parent) as TextView
                    v.setTextColor(if (enabled) UiTokens.INK else UiTokens.INK_SUBTLE)
                    v.textSize = 12.5f
                    v.setPadding(6.dpToPx(), 6.dpToPx(), 6.dpToPx(), 6.dpToPx())
                    return v
                }

                override fun getDropDownView(position: Int, convertView: View?, parent: ViewGroup): View {
                    val v = super.getDropDownView(position, convertView, parent) as TextView
                    v.setBackgroundColor(UiTokens.SURFACE)
                    v.setTextColor(UiTokens.INK)
                    v.textSize = 12.5f
                    v.setPadding(14.dpToPx(), 12.dpToPx(), 14.dpToPx(), 12.dpToPx())
                    return v
                }
            }
            adapter = adapterImpl
            setPopupBackgroundDrawable(ColorDrawable(UiTokens.SURFACE))
            setSelection(currentIdx.coerceIn(0, options.size - 1))
            isEnabled = enabled
            alpha = if (enabled) 1.0f else 0.5f
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                    if (isInitial) {
                        isInitial = false
                        return
                    }
                    if (enabled) onSelect(pos)
                }
                override fun onNothingSelected(p: AdapterView<*>?) {}
            }
        }
        row.addView(tv, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
        row.addView(sp, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1.35f))
        contentContainer.addView(row, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply { setMargins(0, 0, 0, 7.dpToPx()) })
    }

    private fun addSwitchRow(
        title: String,
        subtitle: String,
        isChecked: Boolean,
        targetContainer: LinearLayout = contentContainer,
        onToggle: (Boolean) -> Unit
    ) {
        val row = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(14.dpToPx(), 10.dpToPx(), 12.dpToPx(), 10.dpToPx())
            gravity = Gravity.CENTER_VERTICAL
            background = UiTokens.cardDrawable(context)
        }
        val col = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
        }
        val tvTitle = TextView(context).apply {
            text = title
            setTextColor(UiTokens.INK)
            textSize = 12.5f
            typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.NORMAL)
        }
        val tvSub = TextView(context).apply {
            text = subtitle
            setTextColor(UiTokens.INK_MUTED)
            textSize = 10.5f
            setPadding(0, 1.dpToPx(), 8.dpToPx(), 0)
        }
        col.addView(tvTitle)
        col.addView(tvSub)

        val sw = Switch(context).apply {
            this.isChecked = isChecked
            UiTokens.styleSwitch(this)
            setOnCheckedChangeListener { _, checked -> onToggle(checked) }
        }
        row.addView(col, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
        row.addView(sw, LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT))
        UiTokens.attachPressScale(row, 0.99f)
        row.setOnClickListener {
            sw.toggle()
        }

        targetContainer.addView(row, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply { setMargins(0, 0, 0, 7.dpToPx()) })
    }

    private fun addSliderRow(
        title: String,
        currentVal: Int,
        min: Int,
        max: Int,
        unit: String,
        targetContainer: LinearLayout = contentContainer,
        onChange: (Int) -> Unit
    ) {
        val card = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(14.dpToPx(), 10.dpToPx(), 14.dpToPx(), 10.dpToPx())
            background = UiTokens.cardDrawable(context)
        }
        val labelRow = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        val tvTitle = TextView(context).apply {
            text = title
            setTextColor(UiTokens.INK)
            textSize = 12.5f
            typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.NORMAL)
        }
        val tvVal = TextView(context).apply {
            text = "$currentVal$unit"
            setTextColor(UiTokens.BRASS)
            textSize = 12.5f
            typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
            gravity = Gravity.END
        }
        labelRow.addView(tvTitle, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
        labelRow.addView(tvVal, LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT))
        card.addView(labelRow)

        val seek = SeekBar(context).apply {
            this.max = max - min
            this.progress = currentVal - min
            UiTokens.styleSeekBar(this)
            setPadding(0, 8.dpToPx(), 0, 2.dpToPx())
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(sb: SeekBar?, progress: Int, fromUser: Boolean) {
                    val actual = progress + min
                    tvVal.text = "$actual$unit"
                    if (fromUser) onChange(actual)
                }
                override fun onStartTrackingTouch(sb: SeekBar?) {}
                override fun onStopTrackingTouch(sb: SeekBar?) {}
            })
        }
        card.addView(seek)
        targetContainer.addView(card, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply { setMargins(0, 0, 0, 7.dpToPx()) })
    }

    /**
     * Compact 2-column grid of cheat toggles for space-efficient console touch screens
     */
    private fun addCheatsGrid(items: List<CheatToggleItem>) {
        var i = 0
        while (i < items.size) {
            val row = LinearLayout(context).apply {
                orientation = LinearLayout.HORIZONTAL
                setPadding(0, 0, 0, 6.dpToPx())
            }

            val item1 = items[i]
            val card1 = createCheatCard(item1)
            row.addView(card1, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply {
                setMargins(0, 0, if (i + 1 < items.size) 4.dpToPx() else 0, 0)
            })

            if (i + 1 < items.size) {
                val item2 = items[i + 1]
                val card2 = createCheatCard(item2)
                row.addView(card2, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply {
                    setMargins(4.dpToPx(), 0, 0, 0)
                })
            } else {
                // Invisible placeholder to keep grid balanced
                val empty = View(context)
                row.addView(empty, LinearLayout.LayoutParams(0, 0, 1f).apply {
                    setMargins(4.dpToPx(), 0, 0, 0)
                })
            }

            contentContainer.addView(row)
            i += 2
        }
    }

    private fun createCheatCard(item: CheatToggleItem): View {
        val card = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(12.dpToPx(), 9.dpToPx(), 10.dpToPx(), 9.dpToPx())
            background = UiTokens.cardDrawable(context)
        }
        val col = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
        }
        val tvTitle = TextView(context).apply {
            text = item.title
            setTextColor(UiTokens.INK)
            textSize = 12f
            typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.NORMAL)
        }
        val tvSub = TextView(context).apply {
            text = item.subtitle
            setTextColor(UiTokens.INK_MUTED)
            textSize = 10f
            maxLines = 2
            setPadding(0, 1.dpToPx(), 6.dpToPx(), 0)
        }
        col.addView(tvTitle)
        col.addView(tvSub)

        val sw = Switch(context).apply {
            isChecked = item.isChecked
            UiTokens.styleSwitch(this)
            setOnCheckedChangeListener { _, checked -> item.onToggle(checked) }
        }

        card.addView(col, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
        card.addView(sw, LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT))
        UiTokens.attachPressScale(card, 0.99f)
        card.setOnClickListener {
            sw.toggle()
        }
        return card
    }

    private fun Int.dpToPx(): Int = (this * context.resources.displayMetrics.density).toInt()
    private fun Float.dpToPx(): Float = (this * context.resources.displayMetrics.density)
}
