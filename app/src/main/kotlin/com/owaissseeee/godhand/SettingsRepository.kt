package com.owaissseeee.godhand

import android.content.Context
import android.content.SharedPreferences
import org.json.JSONObject

class SettingsRepository(context: Context) {
    private val prefs: SharedPreferences = context.getSharedPreferences("godhand_settings", Context.MODE_PRIVATE)
    private val syncFile = java.io.File(context.filesDir, "godhand_settings_sync.json")

    init {
        reload()
    }

    fun saveAllToJsonFile() {
        try {
            val obj = JSONObject()
            val all = prefs.all
            for ((key, value) in all) {
                obj.put(key, value)
            }
            syncFile.writeText(obj.toString())
        } catch (_: Throwable) {}
    }

    private fun isFloatKey(k: String): Boolean {
        return k.startsWith("audio_volume") || k == "touch_opacity" || k == "touch_controls_opacity" || k.startsWith("touch_pos_")
    }

    private fun isIntKey(k: String): Boolean {
        return k.endsWith("_idx") || k.endsWith("_idx_v2") || k.endsWith("_idx_v3") || k.endsWith("_idx_v4") || k.endsWith("_idx_v5") ||
               k.endsWith("_idx_v6") || k.endsWith("_idx_v7") ||
               k.endsWith("_mode") || k.endsWith("_slot") || k.endsWith("_multiplier") || k.endsWith("_lock") || k.endsWith("_costume") ||
               k == "cheat_speed_modifier" || k == "cheat_gene_costume" || k == "cheat_olivia_costume" ||
               k == "cheat_play_as_character" || k == "vibration_strength" ||
               k == "dev_max_queued_jobs" || k == "dev_max_queued_gif_kb" ||
               k == "cas_sharpness"
    }

    private fun getSafeFloat(key: String, def: Float): Float {
        return try {
            prefs.getFloat(key, def)
        } catch (_: Exception) {
            try {
                (prefs.all[key] as? Number)?.toFloat() ?: def
            } catch (_: Throwable) {
                def
            }
        }
    }

    private fun getSafeInt(key: String, def: Int): Int {
        return try {
            prefs.getInt(key, def)
        } catch (_: Exception) {
            try {
                (prefs.all[key] as? Number)?.toInt() ?: def
            } catch (_: Throwable) {
                def
            }
        }
    }

    fun reload() {
        try {
            if (syncFile.exists()) {
                val obj = JSONObject(syncFile.readText())
                val editor = prefs.edit()
                val keys = obj.keys()
                while (keys.hasNext()) {
                    val k = keys.next()
                    val v = obj.get(k)
                    if (isFloatKey(k)) {
                        val num = (v as? Number)?.toFloat() ?: 1.0f
                        editor.putFloat(k, num)
                    } else if (isIntKey(k)) {
                        val num = (v as? Number)?.toInt() ?: 0
                        editor.putInt(k, num)
                    } else {
                        when (v) {
                            is Boolean -> editor.putBoolean(k, v)
                            is Int -> editor.putInt(k, v)
                            is Long -> editor.putLong(k, v)
                            is Double -> editor.putFloat(k, v.toFloat())
                            is Float -> editor.putFloat(k, v)
                            is String -> editor.putString(k, v)
                        }
                    }
                }
                editor.commit()
            }
        } catch (_: Throwable) {}
    }

    private fun putInt(key: String, value: Int) {
        prefs.edit().putInt(key, value).commit()
        saveAllToJsonFile()
    }

    private fun putBoolean(key: String, value: Boolean) {
        prefs.edit().putBoolean(key, value).commit()
        saveAllToJsonFile()
    }

    private fun putFloat(key: String, value: Float) {
        prefs.edit().putFloat(key, value).commit()
        saveAllToJsonFile()
    }

    private fun putString(key: String, value: String) {
        prefs.edit().putString(key, value).commit()
        saveAllToJsonFile()
    }

    companion object {
        val isCortexA53OrPotato: Boolean by lazy {
            try {
                val hw = android.os.Build.HARDWARE ?: ""
                val board = android.os.Build.BOARD ?: ""
                if (hw.contains("mt6765", ignoreCase = true) || board.contains("mt6765", ignoreCase = true) ||
                    hw.contains("mt6762", ignoreCase = true) || board.contains("mt6762", ignoreCase = true)) {
                    return@lazy true
                }
                val text = java.io.File("/proc/cpuinfo").readText()
                var hasAnyPart = false
                var hasBigOrPrimeCore = false
                val regex = Regex("""CPU part\s*:\s*(0x[0-9a-fA-F]+)""")
                for (m in regex.findAll(text)) {
                    val part = m.groupValues[1].removePrefix("0x").removePrefix("0X").toIntOrNull(16) ?: continue
                    hasAnyPart = true
                    // ARM Cortex-A7x/A7xx/X-series and Qualcomm Kryo Gold/Prime
                    val isBig = part in listOf(
                        0xd07, 0xd08, 0xd09, 0xd0a, 0xd0b, 0xd0d,
                        0xd40, 0xd41, 0xd42, 0xd43, 0xd44, 0xd48, 0xd49,
                        0xd4c, 0xd4d, 0xd4e, 0xd4f, 0xd81, 0xd82, 0xd85, 0xd87,
                        0x800, 0x802, 0x804, 0xc00
                    )
                    if (isBig) {
                        hasBigOrPrimeCore = true
                        break
                    }
                }
                if (hasAnyPart) !hasBigOrPrimeCore else false
            } catch (_: Throwable) { false }
        }

        val deviceTier: Int by lazy {
            try {
                NativeBridge.getDeviceTier().coerceIn(1, 3)
            } catch (_: Throwable) {
                if (isCortexA53OrPotato) 1 else 2
            }
        }
    }

    var rendererIdx: Int
        get() {
            if (!prefs.contains("renderer_idx_v4")) {
                val def = 0
                putInt("renderer_idx_v4", def)
                return def
            }
            return getSafeInt("renderer_idx_v4", 0).coerceIn(0, 2)
        }
        set(value) = putInt("renderer_idx_v4", value.coerceIn(0, 2))

    var resolutionIdx: Int
        get() {
            if (!prefs.contains("res_idx_v5")) {
                val tier = if (isCortexA53OrPotato) 1 else deviceTier
                val def = when {
                    tier <= 1 -> 1 // 0.75x for Potato / Low-End
                    tier == 2 -> 2 // 1.0x Native for Mid-Range
                    else -> 3      // 2.0x HD for Flagship
                }
                putInt("res_idx_v5", def)
                return def
            }
            return getSafeInt("res_idx_v5", 2).coerceIn(0, 5)
        }
        set(value) = putInt("res_idx_v5", value.coerceIn(0, 5))

    var aspectIdx: Int
        get() {
            if (!prefs.contains("aspect_idx_v3")) {
                val def = 2 // 2: Full Screen (Device Aspect - Edge-to-Edge - Default)
                putInt("aspect_idx_v3", def)
                return def
            }
            return getSafeInt("aspect_idx_v3", 2).coerceIn(0, 2)
        }
        set(value) = putInt("aspect_idx_v3", value.coerceIn(0, 2))

    var hudLayoutIdx: Int
        get() = getSafeInt("hud_layout_idx", 0).coerceIn(0, 1) // 0: 16:9 Widescreen (Default), 1: 4:3 Original
        set(value) = putInt("hud_layout_idx", value.coerceIn(0, 1))

    var fpsIdx: Int
        get() {
            if (!prefs.contains("fps_idx_v7")) {
                val tier = if (isCortexA53OrPotato) 1 else deviceTier
                val def = if (tier <= 1) 0 else 1 // 0: 30 FPS (Potato), 1: 60 FPS (Mid-Range & Flagship)
                putInt("fps_idx_v7", def)
                return def
            }
            return getSafeInt("fps_idx_v7", 0).coerceIn(0, 1)
        }
        set(value) = putInt("fps_idx_v7", value.coerceIn(0, 1))

    var frameskipIdx: Int
        get() = getSafeInt("frameskip_idx_v3", 0).coerceIn(0, 1) // 0: Off (Full 1:1 Rendering - Default), 1: Skip 1 Frame (Mild Potato Boost)
        set(value) = putInt("frameskip_idx_v3", value.coerceIn(0, 1))

    var ultraPotatoMode: Boolean
        get() = prefs.getBoolean("ultra_potato_enabled", false) // Default OFF: opt-in max-FPS mode
        set(value) = putBoolean("ultra_potato_enabled", value)

    var thermalAutoResolution: Boolean
        get() = prefs.getBoolean("thermal_auto_resolution", false) // Default OFF: only steps down internal resolution
        set(value) = putBoolean("thermal_auto_resolution", value)

    // --- Image Quality & Filters ---
    var casModeIdx: Int
        get() {
            if (!prefs.contains("cas_mode_idx")) {
                val tier = if (isCortexA53OrPotato) 1 else deviceTier
                val def = if (tier <= 1) 0 else 1 // 0: Off on Potato/Low-End, 1: Sharpen Only on Mid-Range+
                putInt("cas_mode_idx", def)
                return def
            }
            return getSafeInt("cas_mode_idx", 1).coerceIn(0, 2)
        }
        set(value) = putInt("cas_mode_idx", value.coerceIn(0, 2))

    var casSharpness: Int
        get() = getSafeInt("cas_sharpness", 40).coerceIn(0, 100)
        set(value) = putInt("cas_sharpness", value.coerceIn(0, 100))

    var fxaaEnabled: Boolean
        get() = prefs.getBoolean("fxaa_enabled", false)
        set(value) = putBoolean("fxaa_enabled", value)

    var textureFilteringIdx: Int
        get() = getSafeInt("texture_filtering_idx", 2).coerceIn(0, 2) // 0=Nearest, 1=Bilinear Forced, 2=PS2 Default
        set(value) = putInt("texture_filtering_idx", value.coerceIn(0, 2))

    var blendingIdx: Int
        get() = getSafeInt("blending_idx", 0).coerceIn(0, 1) // 0=Minimum (Fast), 1=Basic (Better Bloom/Shadows)
        set(value) = putInt("blending_idx", value.coerceIn(0, 1))

    var characterDetailEnabled: Boolean
        get() {
            if (!prefs.contains("character_detail_enabled")) {
                val tier = if (isCortexA53OrPotato) 1 else deviceTier
                val def = tier >= 2
                putBoolean("character_detail_enabled", def)
                return def
            }
            return prefs.getBoolean("character_detail_enabled", true)
        }
        set(value) = putBoolean("character_detail_enabled", value)

    var smokeFilterIdx: Int
        get() {
            if (!prefs.contains("smoke_filter_idx")) {
                val tier = if (isCortexA53OrPotato) 1 else deviceTier
                val def = if (tier <= 1) 2 else 0 // Potato: Off (2), Mid-Range & High-End: Full (0)
                putInt("smoke_filter_idx", def)
                return def
            }
            return getSafeInt("smoke_filter_idx", 0).coerceIn(0, 2)
        }
        set(value) = putInt("smoke_filter_idx", value.coerceIn(0, 2))

    fun syncGraphicsOptionsToNative() {
        try {
            NativeBridge.setSmokeFilterMode(smokeFilterIdx)
            NativeBridge.setCharacterDetailEnabled(characterDetailEnabled)
            NativeBridge.setGraphicsOption("cas", casModeIdx.toString())
            NativeBridge.setGraphicsOption("cas_sharpness", casSharpness.toString())
            NativeBridge.setGraphicsOption("fxaa", if (fxaaEnabled) "1" else "0")
            NativeBridge.setGraphicsOption("anisotropy", "0")
            NativeBridge.setGraphicsOption("texture_filtering", textureFilteringIdx.toString())
            NativeBridge.setGraphicsOption("blending", blendingIdx.toString())
        } catch (_: Throwable) {}
    }

    // --- Audio Settings ---
    var audioSchedulingIdx: Int
        get() = getSafeInt("audio_scheduling_idx", 1).coerceIn(0, 2) // 0: Real-time, 1: Balanced, 2: Safe Buffer (Helio G35)
        set(value) = putInt("audio_scheduling_idx", value.coerceIn(0, 2))

    var audioBufferSizeIdx: Int
        get() = getSafeInt("audio_buffer_size_idx", 1).coerceIn(0, 2) // 0: 1024 frames, 1: 2048 frames, 2: 4096 frames
        set(value) = putInt("audio_buffer_size_idx", value.coerceIn(0, 2))

    var audioVolume: Float
        get() = getSafeFloat("audio_volume", 1.0f).coerceIn(0.0f, 1.0f)
        set(value) = putFloat("audio_volume", value.coerceIn(0.0f, 1.0f))

    var masterVolume: Float
        get() = getSafeFloat("audio_volume_master", 1.0f).coerceIn(0.0f, 1.0f)
        set(value) = putFloat("audio_volume_master", value.coerceIn(0.0f, 1.0f))

    var bgmVolume: Float
        get() = getSafeFloat("audio_volume_bgm", 1.0f).coerceIn(0.0f, 1.0f)
        set(value) = putFloat("audio_volume_bgm", value.coerceIn(0.0f, 1.0f))

    var sfxVolume: Float
        get() = getSafeFloat("audio_volume_sfx", 1.0f).coerceIn(0.0f, 1.0f)
        set(value) = putFloat("audio_volume_sfx", value.coerceIn(0.0f, 1.0f))

    var voiceVolume: Float
        get() = getSafeFloat("audio_volume_voice", 1.0f).coerceIn(0.0f, 1.0f)
        set(value) = putFloat("audio_volume_voice", value.coerceIn(0.0f, 1.0f))

    // --- HD Custom Textures ---
    var customTexturesEnabled: Boolean
        get() = prefs.getBoolean("custom_textures_enabled", false)
        set(value) = putBoolean("custom_textures_enabled", value)

    var customTexturePath: String
        get() {
            val p = prefs.getString("custom_texture_path", "/storage/emulated/0/Download/GodHand_Textures/SLUS-21503")
                ?: "/storage/emulated/0/Download/GodHand_Textures/SLUS-21503"
            return if (p.startsWith("/sdcard/")) "/storage/emulated/0/" + p.substring("/sdcard/".length) else p
        }
        set(value) {
            val p = if (value.startsWith("/sdcard/")) "/storage/emulated/0/" + value.substring("/sdcard/".length) else value
            putString("custom_texture_path", p)
        }

    // --- Roulette & Save States ---
    var rouletteTimerDouble: Boolean
        get() = prefs.getBoolean("roulette_timer_double", false)
        set(value) = putBoolean("roulette_timer_double", value)

    var activeSaveStateSlot: Int
        get() = getSafeInt("active_save_state_slot", 1).coerceIn(1, 5)
        set(value) = putInt("active_save_state_slot", value.coerceIn(1, 5))

    // --- Controls Settings ---
    var controllerMode: Int
        get() = getSafeInt("controller_mode", 0).coerceIn(0, 2) // 0: Auto-Detect, 1: Touch Only, 2: Gamepad Only
        set(value) = putInt("controller_mode", value.coerceIn(0, 2))

    var autoHideTouchOnGamepad: Boolean
        get() = prefs.getBoolean("auto_hide_touch_gamepad", true)
        set(value) = putBoolean("auto_hide_touch_gamepad", value)

    var menuDirectTouchEnabled: Boolean
        get() = prefs.getBoolean("menu_direct_touch_enabled", true)
        set(value) = putBoolean("menu_direct_touch_enabled", value)

    var showMenuDebugBoxes: Boolean
        get() = prefs.getBoolean("show_menu_debug_boxes", false)
        set(value) = putBoolean("show_menu_debug_boxes", value)

    var leftStickSticky: Boolean
        get() = prefs.getBoolean("left_stick_sticky", true)
        set(value) = putBoolean("left_stick_sticky", value)

    var rightStickSticky: Boolean
        get() = prefs.getBoolean("right_stick_sticky", true)
        set(value) = putBoolean("right_stick_sticky", value)

    var dodgeMode: Int
        get() = getSafeInt("dodge_mode", 0).coerceIn(0, 2) // 0: Right Stick, 1: Swipe Gestures, 2: Dodge Buttons
        set(value) = putInt("dodge_mode", value.coerceIn(0, 2))

    var touchControlsOpacity: Float
        get() = getSafeFloat("touch_controls_opacity", 0.50f).coerceIn(0.10f, 1.0f)
        set(value) = putFloat("touch_controls_opacity", value.coerceIn(0.10f, 1.0f))

    var fpsOverlayMode: Int
        get() = getSafeInt("fps_overlay_mode", 2).coerceIn(0, 2) // 0: Compact, 1: Detailed Debug, 2: Hidden (Default is OFF)
        set(value) = putInt("fps_overlay_mode", value.coerceIn(0, 2))

    var perfSpikeLoggingEnabled: Boolean
        get() = prefs.getBoolean("perf_spike_logging", false) // Default OFF: avoids spike string formatting overhead
        set(value) = putBoolean("perf_spike_logging", value)

    // --- Developer Options ---
    var devMaxQueuedJobs: Int
        get() = getSafeInt("dev_max_queued_jobs", 12).coerceIn(1, 128)
        set(value) = putInt("dev_max_queued_jobs", value.coerceIn(1, 128))

    var devMaxQueuedGifKb: Int
        get() = getSafeInt("dev_max_queued_gif_kb", 6144).coerceIn(512, 32768)
        set(value) = putInt("dev_max_queued_gif_kb", value.coerceIn(512, 32768))

    // Temporary A/B toggle for cutscene voice diagnostics (false = native audio HLE enabled, true = disabled on relaunch)
    var devDisableNativeAudioHle: Boolean
        get() = prefs.getBoolean("dev_disable_native_audio_hle", false)
        set(value) = putBoolean("dev_disable_native_audio_hle", value)

    // --- Deep Profiler (Default OFF — zero overhead when disabled) ---
    var deepProfilerEnabled: Boolean
        get() = prefs.getBoolean("deep_profiler_enabled", false)
        set(value) = putBoolean("deep_profiler_enabled", value)

    var deepProfilerExactFuncs: Boolean
        get() = prefs.getBoolean("deep_profiler_exact_funcs", true)
        set(value) = putBoolean("deep_profiler_exact_funcs", value)

    var deepProfilerCaptureMissingVu1: Boolean
        get() = prefs.getBoolean("deep_profiler_capture_vu1", true)
        set(value) = putBoolean("deep_profiler_capture_vu1", value)

    var deepProfilerAutoExportOnFreeze: Boolean
        get() = prefs.getBoolean("deep_profiler_auto_export_freeze", false)
        set(value) = putBoolean("deep_profiler_auto_export_freeze", value)

    fun deepProfilerFlags(): Int {
        var f = 0
        if (deepProfilerExactFuncs) f = f or (1 shl 0)
        if (deepProfilerCaptureMissingVu1) f = f or (1 shl 1)
        if (deepProfilerAutoExportOnFreeze) f = f or (1 shl 2)
        return f
    }

    // --- Vibration & Haptics ---
    var vibrationEnabled: Boolean
        get() = prefs.getBoolean("vibration_enabled", true)
        set(value) = putBoolean("vibration_enabled", value)

    var touchVibrationEnabled: Boolean
        get() = prefs.getBoolean("touch_vibration_enabled", true)
        set(value) = putBoolean("touch_vibration_enabled", value)

    var inGameVibrationEnabled: Boolean
        get() = prefs.getBoolean("ingame_vibration_enabled", true)
        set(value) = putBoolean("ingame_vibration_enabled", value)

    var vibrationStrength: Int
        get() = getSafeInt("vibration_strength", 60).coerceIn(10, 100)
        set(value) = putInt("vibration_strength", value.coerceIn(10, 100))

    // --- CHEAT ENGINE PREFERENCES ---
    // Health & Protection
    var cheatInfiniteHealth: Boolean
        get() = prefs.getBoolean("cheat_inf_health", false)
        set(value) = putBoolean("cheat_inf_health", value)

    var cheatInvincibility: Boolean
        get() = prefs.getBoolean("cheat_invincibility", false)
        set(value) = putBoolean("cheat_invincibility", value)

    var cheatMaxHealthCapacity: Boolean
        get() = prefs.getBoolean("cheat_max_hp_cap", false)
        set(value) = putBoolean("cheat_max_hp_cap", value)

    // Resources & Currency
    var cheatInfiniteGold: Boolean
        get() = prefs.getBoolean("cheat_inf_gold", false)
        set(value) = putBoolean("cheat_inf_gold", value)

    var cheatInfiniteOrbs: Boolean
        get() = prefs.getBoolean("cheat_inf_orbs", false)
        set(value) = putBoolean("cheat_inf_orbs", value)

    var cheatMaxRouletteOrbs: Boolean
        get() = prefs.getBoolean("cheat_max_roulette_orbs", false)
        set(value) = putBoolean("cheat_max_roulette_orbs", value)

    // Combat, Techniques & Meters
    var cheatInfiniteTension: Boolean
        get() = prefs.getBoolean("cheat_inf_tension", false)
        set(value) = putBoolean("cheat_inf_tension", value)

    var cheatMaxTension: Boolean
        get() = prefs.getBoolean("cheat_max_tension", false)
        set(value) = putBoolean("cheat_max_tension", value)

    var cheatDoubleGodHand: Boolean
        get() = prefs.getBoolean("cheat_double_god_hand", false)
        set(value) = putBoolean("cheat_double_god_hand", value)

    var cheatAllTechniques: Boolean
        get() = prefs.getBoolean("cheat_all_techniques", false)
        set(value) = putBoolean("cheat_all_techniques", value)

    var cheatAlwaysRun: Boolean
        get() = prefs.getBoolean("cheat_always_run", false)
        set(value) = putBoolean("cheat_always_run", value)

    var cheatDamageMultiplier: Int
        get() = getSafeInt("cheat_damage_multiplier", 0).coerceIn(0, 2) // 0: 1x (Normal), 1: 2x (Double), 2: 999 (Max)
        set(value) = putInt("cheat_damage_multiplier", value.coerceIn(0, 2))

    var cheatFreezeRoulette: Boolean
        get() = prefs.getBoolean("cheat_freeze_roulette", false)
        set(value) = putBoolean("cheat_freeze_roulette", value)

    var cheatDifficultyLock: Int
        get() = getSafeInt("cheat_difficulty_lock", 0).coerceIn(0, 2) // 0: Normal (Dynamic), 1: Level DIE, 2: Level 1
        set(value) = putInt("cheat_difficulty_lock", value.coerceIn(0, 2))

    var hasSeenCheatsWarning: Boolean
        get() = prefs.getBoolean("has_seen_cheats_warning", false)
        set(value) = putBoolean("has_seen_cheats_warning", value)

    // Cosmetics, Casino & Unlockables
    var cheatGeneCostume: Int
        get() = getSafeInt("cheat_gene_costume", 0).coerceIn(0, 3) // 0: Normal, 1: Devil Hand, 2: Karate Gi, 3: Carnival
        set(value) = putInt("cheat_gene_costume", value.coerceIn(0, 3))

    var cheatOliviaCostume: Int
        get() = getSafeInt("cheat_olivia_costume", 0).coerceIn(0, 1) // 0: Normal, 1: Bunny Girl
        set(value) = putInt("cheat_olivia_costume", value.coerceIn(0, 1))

    var cheatPlayAsCharacter: Int
        get() = getSafeInt("cheat_play_as_character", 0).coerceIn(0, 1) // 0: Gene, 1: Azel
        set(value) = putInt("cheat_play_as_character", value.coerceIn(0, 1))

    var cheatAzelDodge: Boolean
        get() = prefs.getBoolean("cheat_azel_dodge", false)
        set(value) = putBoolean("cheat_azel_dodge", value)

    var cheatCasinoTickets: Boolean
        get() = prefs.getBoolean("cheat_casino_tickets", false)
        set(value) = putBoolean("cheat_casino_tickets", value)

    var cheatCasinoAlwaysWin: Boolean
        get() = prefs.getBoolean("cheat_casino_always_win", false)
        set(value) = putBoolean("cheat_casino_always_win", value)

    var cheatUnlockJukebox: Boolean
        get() = prefs.getBoolean("cheat_unlock_jukebox", false)
        set(value) = putBoolean("cheat_unlock_jukebox", value)

    var cheatUncensorPatch: Boolean
        get() = prefs.getBoolean("cheat_uncensor_patch", false)
        set(value) = putBoolean("cheat_uncensor_patch", value)

    fun syncCheatsToNative() {
        try {
            NativeBridge.setCheatBool("inf_health", cheatInfiniteHealth)
            NativeBridge.setCheatBool("invincibility", cheatInvincibility)
            NativeBridge.setCheatBool("max_hp_cap", cheatMaxHealthCapacity)
            NativeBridge.setCheatBool("inf_gold", cheatInfiniteGold)
            NativeBridge.setCheatBool("inf_orbs", cheatInfiniteOrbs)
            NativeBridge.setCheatBool("max_roulette_orbs", cheatMaxRouletteOrbs)
            NativeBridge.setCheatBool("inf_tension", cheatInfiniteTension)
            NativeBridge.setCheatBool("max_tension", cheatMaxTension)
            NativeBridge.setCheatBool("double_god_hand", cheatDoubleGodHand)
            NativeBridge.setCheatBool("all_techniques", cheatAllTechniques)
            NativeBridge.setCheatBool("always_run", cheatAlwaysRun)
            NativeBridge.setCheatInt("damage_multiplier", cheatDamageMultiplier)
            NativeBridge.setCheatBool("freeze_roulette", cheatFreezeRoulette)
            NativeBridge.setCheatInt("difficulty_lock", cheatDifficultyLock)
            NativeBridge.setCheatInt("gene_costume", cheatGeneCostume)
            NativeBridge.setCheatInt("olivia_costume", cheatOliviaCostume)
            NativeBridge.setCheatInt("play_as_character", cheatPlayAsCharacter)
            NativeBridge.setCheatBool("azel_dodge", cheatAzelDodge)
            NativeBridge.setCheatBool("casino_tickets", cheatCasinoTickets)
            NativeBridge.setCheatBool("casino_always_win", cheatCasinoAlwaysWin)
            NativeBridge.setCheatBool("unlock_jukebox", cheatUnlockJukebox)
            NativeBridge.setCheatBool("uncensor_patch", cheatUncensorPatch)
        } catch (_: Throwable) {}
    }

    data class ButtonLayout(val normX: Float, val normY: Float, val scale: Float)

    fun getCustomButtonLayout(): Map<String, ButtonLayout> {
        val jsonStr = prefs.getString("custom_btn_layout", null) ?: return emptyMap()
        val result = mutableMapOf<String, ButtonLayout>()
        try {
            val obj = JSONObject(jsonStr)
            val keys = obj.keys()
            while (keys.hasNext()) {
                val key = keys.next()
                val btnObj = obj.getJSONObject(key)
                result[key] = ButtonLayout(
                    btnObj.optDouble("x", 0.0).toFloat(),
                    btnObj.optDouble("y", 0.0).toFloat(),
                    btnObj.optDouble("s", 1.0).toFloat()
                )
            }
        } catch (_: Throwable) {}
        return result
    }

    fun saveCustomButtonLayout(layout: Map<String, ButtonLayout>) {
        val obj = JSONObject()
        for ((key, btn) in layout) {
            val btnObj = JSONObject()
            btnObj.put("x", btn.normX.toDouble())
            btnObj.put("y", btn.normY.toDouble())
            btnObj.put("s", btn.scale.toDouble())
            obj.put(key, btnObj)
        }
        putString("custom_btn_layout", obj.toString())
    }

    fun resetCustomButtonLayout() {
        prefs.edit().remove("custom_btn_layout").commit()
        saveAllToJsonFile()
    }

    data class HitboxOverrideData(val screenId: Int, val subState: Int, val buttonId: Int, val x0: Float, val y0: Float, val x1: Float, val y1: Float)

    fun saveHitboxOverride(screenId: Int, subState: Int, buttonId: Int, x0: Float, y0: Float, x1: Float, y1: Float) {
        prefs.edit()
            .putString("hitbox_override_${screenId}_${subState}_${buttonId}", "$x0,$y0,$x1,$y1")
            .apply()
        saveAllToJsonFile()
    }

    fun removeHitboxOverride(screenId: Int, subState: Int, buttonId: Int) {
        prefs.edit().remove("hitbox_override_${screenId}_${subState}_${buttonId}").apply()
        saveAllToJsonFile()
    }

    fun clearHitboxOverrides() {
        val editor = prefs.edit()
        for (key in prefs.all.keys) {
            if (key.startsWith("hitbox_override_")) {
                editor.remove(key)
            }
        }
        editor.apply()
        saveAllToJsonFile()
    }

    fun getAllHitboxOverrides(): List<HitboxOverrideData> {
        val list = mutableListOf<HitboxOverrideData>()
        for ((key, value) in prefs.all) {
            if (key.startsWith("hitbox_override_") && value is String) {
                val parts = key.removePrefix("hitbox_override_").split("_")
                val (sId, subSt, bId) = when (parts.size) {
                    3 -> Triple(parts[0].toIntOrNull() ?: continue, parts[1].toIntOrNull() ?: continue, parts[2].toIntOrNull() ?: continue)
                    2 -> Triple(parts[0].toIntOrNull() ?: continue, 0, parts[1].toIntOrNull() ?: continue)
                    else -> continue
                }
                val coords = value.split(",")
                if (coords.size == 4) {
                    val x0 = coords[0].toFloatOrNull() ?: continue
                    val y0 = coords[1].toFloatOrNull() ?: continue
                    val x1 = coords[2].toFloatOrNull() ?: continue
                    val y1 = coords[3].toFloatOrNull() ?: continue
                    list.add(HitboxOverrideData(sId, subSt, bId, x0, y0, x1, y1))
                }
            }
        }
        return list
    }
}
