// pcsx2gs.dll: the C interface of include/pcsx2gs_api.h over PCSX2's GS (docs/GS_PCSX2.md, phase 2).
#include "pcsx2gs_api.h"
#include "pcsx2gs_host.h"

#include "Config.h"
#include "GS/GS.h"
#include "GS/Renderers/Common/GSRenderer.h"
#include "GS/Renderers/HW/GSTextureReplacements.h"
#include "GS/Renderers/HW/GSRendererHW.h"
#include "NativeRender.h"
#include "NativeScreen.h"
#include "NativeTextures.h"
#include "NativeFrame.h"
#include "GSDeepProfiler.h"
#include "GS/GSPerfMon.h"
#if defined(__ANDROID__)
#include "GS/Renderers/Vulkan/GSDeviceVK.h"
#include "GS/Renderers/Vulkan/VKShaderCache.h"
#include "GS/Renderers/OpenGL/GSDeviceOGL.h"
#include <android/log.h>
#include <dlfcn.h>
#else
#include "GS/Renderers/DX11/GSDevice11.h"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace pcsx2gs
{
    bool NativeDropPacket(const uint8_t *&data, uint32_t &qwc);
    extern int g_pixelProbeFrame;
    void PixelProbe(const char *what);
    std::atomic<int> g_crunchy{0};
    std::atomic<uint32_t> g_frame{0};
    std::atomic<bool> g_nativePicture{false};
    std::atomic<int> g_nativeMode{0};
    std::atomic<bool> g_nativeChecks{false};
    std::atomic<bool> g_nativeNoRt{true};
    std::atomic<bool> g_nativeQuads{false};
    std::atomic<bool> g_preciseDepth{false};
    std::atomic<bool> g_perspectiveShading{false};
    std::atomic<bool> g_drawDof{true};
}

extern Pcsx2Config EmuConfig;

namespace
{
    // The GS reads its privileged registers (PMODE, DISPFBn, CSR...) from this block, in the PS2 layout.
    alignas(16) u8 g_regs[0x2000] = {};
    bool g_open = false;
    WindowInfo g_window;
    float g_userScale = 1.0f;
    Pcsx2Config::GSOptions g_baselineOptions;
    std::atomic<int32_t> g_ultraPotatoEnabled{0};
    std::atomic<int32_t> g_pendingUltraPotato{-1};

    void ApplyUltraPotatoOverrides(Pcsx2Config::GSOptions &options)
    {
        options.TextureFiltering = BiFiltering::Nearest;
        options.LinearPresent = GSPostBilinearMode::Off;
        options.Dithering = 0;
        options.MaxAnisotropy = 0;
        options.TriFilter = TriFiltering::Off;
        options.CASMode = GSCASMode::Disabled;
        options.FXAA = false;
        options.TexturePreloading = TexturePreloadingLevel::Partial;
    }

    std::atomic<int32_t> g_pendingGraphicsUpdate{0};
    std::mutex g_pendingGraphicsMutex;
    std::vector<std::pair<std::string, std::string>> g_pendingGraphicsOptions;

    void ApplyQualityOption(Pcsx2Config::GSOptions &options, const std::string_view key, const std::string_view val)
    {
        const int value = std::atoi(std::string(val).c_str());
        if (key == "cas")
            options.CASMode = static_cast<GSCASMode>(std::clamp(value, 0, 2));
        else if (key == "cas_sharpness")
            options.CAS_Sharpness = static_cast<u8>(std::clamp(value, 0, 100));
        else if (key == "fxaa")
            options.FXAA = (value != 0);
        else if (key == "texture_filtering")
            options.TextureFiltering = static_cast<BiFiltering>(std::clamp(value, 0, 3));
        else if (key == "anisotropy")
        {
#if defined(__ANDROID__)
            (void)value;
            options.MaxAnisotropy = 0; // Software multi-tap aniso breaks UVs without mipmaps on mobile
#else
            options.MaxAnisotropy = static_cast<u8>(std::clamp(value, 0, 16));
#endif
        }
        else if (key == "blending")
            options.AccurateBlendingUnit = static_cast<AccBlendLevel>(std::clamp(value, 0, 5));
        else if (key == "skipdraw")
        {
            options.SkipDrawStart = value > 0 ? 1 : 0;
            options.SkipDrawEnd = std::max(0, value);
        }
    }

    // God Hand (SLUS-21503) official PCSX2 GameIndex.yaml configuration:
    // halfPixelOffset: 2 (Special: Depth of field effect aligned properly + Shifts buildings correctly)
    // nativeScaling: 2 (Aggressive: Fixes post effects)
    void ApplyGameFixes(Pcsx2Config::GSOptions &options)
    {
        options.ManualUserHacks = true; // Enforce manual user hacks so PCSX2 MaskUserHacks does not wipe SkipDraw or HalfPixelOffset
        // Mobile TBDR (Mali / Adreno / Xclipse / PowerVR) High-Performance Configuration:
        options.AccurateBlendingUnit = AccBlendLevel::Minimum; // Maximum hardware TBDR fillrate: disables slow shader sw_blending & pipeline barriers
        options.OverrideTextureBarriers = 1;                  // 1 = Enabled: keeps texture_barrier true, preventing expensive RT clone allocations & render pass breaks
        options.DisableFramebufferFetch = false;
        options.EnableAdrenoFramebufferFetch = true;
        options.PreloadFrameWithGSData = false;
        options.GPUPaletteConversion = false;
        options.UserHacks_DisablePartialInvalidation = true; // Prevent TBDR tile splits
        options.UserHacks_DisableSafeFeatures = true;        // Skip redundant slow clears
        options.UserHacks_AutoFlush = GSHWAutoFlushLevel::Disabled;
        options.UserHacks_DrawBuffering = false;
        options.HWAccurateAlphaTest = false;                   // AccurateDATE = Off: Restores 60 FPS on Mali/Adreno TBDR
        options.UserHacks_DisableDepthSupport = false;         // Keep depth buffer emulation intact to prevent fullscreen blur smearing
        options.UserHacks_TextureInsideRt = GSTextureInRtMode::Disabled;
        options.UserHacks_HalfPixelOffset = GSHalfPixelOffset::Special; // Special (2) as specified by PCSX2 GameIndex.yaml for God Hand texture alignment
        options.UserHacks_NativeScaling = GSNativeScaling::Aggressive;
        options.HWDownloadMode = GSHardwareDownloadMode::Disabled; // Disable hardware readbacks on mobile: eliminates CPU/GPU pipeline flushes
        options.Mipmap = false;
        options.HWMipmap = false;
        options.UseDebugDevice = false;
        options.UserHacks_MergePPSprite = false;               // RESTORES CHARACTER FACES & REMOVES LINE POPPING
        options.UserHacks_AlignSpriteX = false;
        options.GetSkipCountFunctionId = -1;
        options.SkipDuplicateFrames = false;
        options.TriFilter = TriFiltering::Off;
#if defined(__ANDROID__)
        // Disable motion-adaptive deinterlacing on Android: avoids double-height m_mad RT (~30 MB at 4x),
        // eliminates two extra fullscreen TBDR passes per frame, and prevents alternating scanline discard artifacts.
        options.InterlaceMode = GSInterlaceMode::Off;
        // On Android unified memory, Full preloading caches up to 1 GB of textures and drives RSS to OOM.
        // Partial still preloads <=512x512 / <=1024x256 textures cleanly while keeping RSS bounded.
        options.TexturePreloading = TexturePreloadingLevel::Partial;
#else
        options.TexturePreloading = TexturePreloadingLevel::Full;
#endif
        // Default AMD CAS Sharpen Only (40%) on Android for noticeably crisper textures at near-zero GPU cost.
        options.CASMode = GSCASMode::SharpenOnly;
        options.CAS_Sharpness = 40;
        // SkipDraw: kClassCFilterMain (0x002A0940) is already bypassed cleanly in function_hooks.cpp,
        // so default SkipDraw=0 keeps valid effects intact and stops NativeRender from bailing out.
        const char *skipDrawEnv = std::getenv("PS2X_SKIPDRAW");
        const int skipDrawVal = skipDrawEnv ? std::atoi(skipDrawEnv) : 0;
        options.SkipDrawStart = skipDrawVal > 0 ? 1 : 0;
        options.SkipDrawEnd = skipDrawVal;
        options.VsyncQueueSize = 2;

#if defined(__ANDROID__)
        // Mobile Mali GPU optimizations:
        // Use Unsynchronized download mode to prevent blocking GPU readbacks that crush FPS
        options.HWDownloadMode = GSHardwareDownloadMode::Disabled;
        options.HWSpinGPUForReadbacks = false;
        options.HWSpinCPUForReadbacks = false;
        options.DumpDirectTextures = false;
        options.DumpPaletteTextures = false;
        options.EnableVideoCapture = false;
        options.EnableAudioCapture = false;
#endif
    }

    // Pcsx2GsOpenParams::options: "key=value;key=value".
    void ApplyOptions(Pcsx2Config::GSOptions &options, const char *text)
    {
        if (!text)
            return;
        std::string_view rest(text);
        while (!rest.empty())
        {
            const size_t end = rest.find(';');
            const std::string_view item = rest.substr(0, end);
            rest = end == std::string_view::npos ? std::string_view() : rest.substr(end + 1);
            const size_t eq = item.find('=');
            if (eq == std::string_view::npos)
                continue;
            const std::string_view key = item.substr(0, eq);
            const std::string text = std::string(item.substr(eq + 1));
            const int value = std::atoi(text.c_str());
            if (key == "texture_dir")
            {
                // Replacement textures (PNG/DDS in <dir>/replacements), loaded as the game uses them.
                pcsx2gs::SetTextureFolder(text);
                options.LoadTextureReplacements = !text.empty();
                options.LoadTextureReplacementsAsync = true;
                continue;
            }
            const auto clampU8 = [](int v, int lo, int hi) { return static_cast<u8>(std::clamp(v, lo, hi)); };
            if (key == "fxaa")
                options.FXAA = value != 0;
            else if (key == "texture_filtering")
                options.TextureFiltering = static_cast<BiFiltering>(std::clamp(value, 0, 3));
            else if (key == "trilinear")
                options.TriFilter = static_cast<TriFiltering>(std::clamp(value, -1, 2));
            else if (key == "anisotropy")
            {
#if defined(__ANDROID__)
                (void)value;
                options.MaxAnisotropy = 0;
#else
                options.MaxAnisotropy = clampU8(value, 0, 16);
#endif
            }
            else if (key == "cas")
                options.CASMode = static_cast<GSCASMode>(std::clamp(value, 0, 2));
            else if (key == "cas_sharpness")
                options.CAS_Sharpness = clampU8(value, 0, 100);
            else if (key == "shadeboost")
                options.ShadeBoost = value != 0;
            else if (key == "brightness")
                options.ShadeBoost_Brightness = clampU8(value, 1, 100);
            else if (key == "contrast")
                options.ShadeBoost_Contrast = clampU8(value, 1, 100);
            else if (key == "saturation")
                options.ShadeBoost_Saturation = clampU8(value, 1, 100);
            else if (key == "gamma")
                options.ShadeBoost_Gamma = clampU8(value, 1, 100);
            else if (key == "tv_shader")
                options.TVShader = clampU8(value, 0, 7);
            else if (key == "present_filter")
                options.LinearPresent = static_cast<GSPostBilinearMode>(std::clamp(value, 0, 2));
            else if (key == "dithering")
                options.Dithering = clampU8(value, 0, 3);
            else if (key == "texture_precache")
                options.PrecacheTextureReplacements = value != 0;
            else if (key == "blending")
                options.AccurateBlendingUnit = static_cast<AccBlendLevel>(std::clamp(value, 0, 5));
            else if (key == "half_pixel_offset")
                options.UserHacks_HalfPixelOffset = static_cast<GSHalfPixelOffset>(std::clamp(value, 0, 5));
            else if (key == "hw_download")
                options.HWDownloadMode = static_cast<GSHardwareDownloadMode>(std::clamp(value, 0, 4));
            else if (key == "preload_frame")
                options.PreloadFrameWithGSData = value != 0;
            else if (key == "depth_support")
                options.UserHacks_DisableDepthSupport = (value == 0);
            else if (key == "auto_flush")
                options.UserHacks_AutoFlush = static_cast<GSHWAutoFlushLevel>(std::clamp(value, 0, 2));
            else if (key == "skipdraw")
            {
                options.SkipDrawStart = 1;
                options.SkipDrawEnd = std::max(0, value);
            }
        }
    }

    void SetScale(float scale);

    int Open(const Pcsx2GsOpenParams *params)
    {
        if (g_open || !params || !params->hwnd)
            return 0;
        g_window = {};
#if defined(__ANDROID__)
        g_window.type = WindowInfo::Type::Android;
        g_window.window_handle = params->hwnd;
        g_window.surface_width = std::max(1u, params->width);
        g_window.surface_height = std::max(1u, params->height);
#else
        g_window.type = WindowInfo::Type::Win32;
        g_window.window_handle = params->hwnd;
        g_window.surface_width = std::max(1u, params->width);
        g_window.surface_height = std::max(1u, params->height);
#endif
        pcsx2gs::SetRenderWindow(g_window);
        pcsx2gs::SetFolders(params->resources ? params->resources : "", params->cache ? params->cache : "");

        Pcsx2Config::GSOptions options;
#if defined(__ANDROID__)
        const char *renEnv = std::getenv("GODHAND_RENDERER");
        if (renEnv && (std::strcmp(renEnv, "gles") == 0 || std::strcmp(renEnv, "opengl") == 0)) {
            options.Renderer = GSRendererType::OGL;
            __android_log_print(ANDROID_LOG_INFO, "pcsx2-gs", "Bridge::Open: Selected OpenGL ES renderer for Android");
        } else {
            options.Renderer = GSRendererType::VK;
            __android_log_print(ANDROID_LOG_INFO, "pcsx2-gs", "Bridge::Open: Selected Vulkan renderer for Android");
        }
#else
        options.Renderer = GSRendererType::DX11;
#endif
        options.UpscaleMultiplier = std::max(0.25f, params->scale);
        options.AspectRatio = (params->stretch == 1u) ? AspectRatioType::R16_9
                            : (params->stretch == 2u) ? AspectRatioType::Stretch
                                                      : AspectRatioType::R4_3;
        ApplyGameFixes(options);
        ApplyOptions(options, params->options);
        g_userScale = std::max(0.25f, options.UpscaleMultiplier);
        g_baselineOptions = options;
        const int32_t pendingUp = g_pendingUltraPotato.exchange(-1, std::memory_order_acq_rel);
        if (pendingUp >= 0)
            g_ultraPotatoEnabled.store(pendingUp, std::memory_order_release);
        const char *upEnv = std::getenv("PS2X_ULTRA_POTATO");
        const bool ultraPotato = (g_ultraPotatoEnabled.load(std::memory_order_acquire) != 0) || (upEnv && *upEnv == '1');
        if (ultraPotato)
        {
            g_ultraPotatoEnabled.store(1, std::memory_order_release);
            ApplyUltraPotatoOverrides(options);
        }
        if (options.Renderer == GSRendererType::OGL)
        {
            // OpenGL ES 3.2 high-performance mobile TBDR configuration (Adreno / Mali / PowerVR):
            // Enable framebuffer fetch (GL_EXT_shader_framebuffer_fetch / GL_ARM_shader_framebuffer_fetch)
            // and hardware texture barriers (OverrideTextureBarriers = 1) to eliminate model distortion,
            // blinking meshes, and FBO feedback blit stalls.
            options.DisableFramebufferFetch = false;
            options.EnableAdrenoFramebufferFetch = true;
            options.OverrideTextureBarriers = 2; // Auto: use framebuffer fetch / real barrier only, never force fallback memory barrier
            options.AccurateBlendingUnit = AccBlendLevel::Minimum;
            options.UserHacks_DisableSafeFeatures = true;
            options.UserHacks_DisableDepthSupport = false;
            options.UserHacks_HalfPixelOffset = GSHalfPixelOffset::Special;
            options.UserHacks_NativeScaling = GSNativeScaling::Aggressive;
            options.HWDownloadMode = GSHardwareDownloadMode::Disabled;
        }
        EmuConfig.GS = options;
        EmuConfig.CurrentAspectRatio = options.AspectRatio;

        const GSVSyncMode vsync = params->vsync == 1u ? GSVSyncMode::FIFO
                                  : params->vsync == 2u ? GSVSyncMode::Mailbox
                                                        : GSVSyncMode::Disabled;
#if defined(__ANDROID__)
        __android_log_print(ANDROID_LOG_INFO, "pcsx2-gs", "Bridge::Open: Calling GSopen (window=%ux%u, scale=%.1f, resources=%s)...",
                            g_window.surface_width, g_window.surface_height, options.UpscaleMultiplier,
                            params->resources ? params->resources : "(null)");
#endif
        if (!GSopen(options, options.Renderer, g_regs, vsync, false))
        {
#if defined(__ANDROID__)
            if (options.Renderer == GSRendererType::VK) {
                __android_log_print(ANDROID_LOG_WARN, "pcsx2-gs", "Bridge::Open: Vulkan failed, attempting OpenGL ES fallback...");
                options.Renderer = GSRendererType::OGL;
                options.DisableFramebufferFetch = false;
                options.EnableAdrenoFramebufferFetch = true;
                options.OverrideTextureBarriers = 2; // Auto: use framebuffer fetch / real barrier only
                options.AccurateBlendingUnit = AccBlendLevel::Minimum;
                options.UserHacks_DisableSafeFeatures = true;
                options.UserHacks_DisableDepthSupport = false;
                options.UserHacks_HalfPixelOffset = GSHalfPixelOffset::Special;
                options.UserHacks_NativeScaling = GSNativeScaling::Aggressive;
                options.HWDownloadMode = GSHardwareDownloadMode::Disabled;
                EmuConfig.GS = options;
                if (GSopen(options, options.Renderer, g_regs, vsync, false)) {
                    __android_log_print(ANDROID_LOG_INFO, "pcsx2-gs", "Bridge::Open: GSopen SUCCEEDED with OpenGL ES fallback!");
                    goto gs_open_success;
                }
            }
            __android_log_print(ANDROID_LOG_ERROR, "pcsx2-gs", "Bridge::Open: GSopen FAILED to create render device!");
#endif
            std::fprintf(stderr, "[pcsx2-gs] GSopen failed\n");
            return 0;
        }
#if defined(__ANDROID__)
gs_open_success:
#endif
        g_open = true;
        int w = 0, h = 0;
        GSgetInternalResolution(&w, &h);
#if defined(__ANDROID__)
        __android_log_print(ANDROID_LOG_INFO, "pcsx2-gs", "Bridge::Open: GSopen SUCCEEDED! Native surface active. Renderer=%d, Resolution: %dx%d, Window: %ux%u",
                            static_cast<int>(options.Renderer), w, h, g_window.surface_width, g_window.surface_height);
#endif
        std::fprintf(stderr, "[pcsx2-gs] Renderer %d, scale %.0f (%dx%d), window %ux%u, options: %s\n",
                     (int)options.Renderer, options.UpscaleMultiplier, w, h,
                     g_window.surface_width, g_window.surface_height, params->options ? params->options : "");
        return 1;
    }

    void Close()
    {
        if (!g_open)
            return;
        GSclose();
        g_open = false;
    }

    std::atomic<int> g_frameCheckWanted{-1};
    void FrameCheckApply()
    {
        const int want = g_frameCheckWanted.exchange(-1, std::memory_order_relaxed);
        if (want >= 0)
        {
            pcsx2gs::frame::SetOn(want != 0);
            pcsx2gs::g_frameCheck = want != 0;
        }
    }

    void Gif(const uint8_t *data, uint32_t qwc)
    {
        FrameCheckApply();
        if (g_open && data && qwc && !pcsx2gs::frame::Chunk(data, qwc) && !pcsx2gs::NativeDropPacket(data, qwc))
            GSgifTransfer(data, qwc);
    }

    // PS2X_PRESENT_STATS=<file>: after each present, the swap chain's frame statistics (which present is on screen
    // and since which monitor refresh): what the monitor really showed, which the present times alone cannot tell
    // with mailbox vsync (tools/present_stats.py).
    void WritePresentStats()
    {
#if !defined(__ANDROID__)
        static std::FILE *file = []() -> std::FILE *
        {
            const char *path = std::getenv("PS2X_PRESENT_STATS");
            std::FILE *f = (path && *path) ? std::fopen(path, "w") : nullptr;
            if (f)
                std::fputs("qpc,last_present,shown_present,shown_refresh,sync_refresh,sync_qpc\n", f);
            return f;
        }();
        GSDevice11 *device = file ? GSDevice11::GetInstance() : nullptr;
        IDXGISwapChain1 *swapChain = device ? device->GetSwapChain() : nullptr;
        if (!swapChain)
            return;
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        UINT last = 0;
        swapChain->GetLastPresentCount(&last);
        DXGI_FRAME_STATISTICS stats{};
        if (FAILED(swapChain->GetFrameStatistics(&stats)))
            stats = {};
        std::fprintf(file, "%lld,%u,%u,%u,%u,%lld\n", static_cast<long long>(now.QuadPart), last, stats.PresentCount,
                     stats.PresentRefreshCount, stats.SyncRefreshCount, static_cast<long long>(stats.SyncQPCTime.QuadPart));
#endif
    }

    std::mutex g_texDirMutex;
    std::string g_pendingTexDir;
    std::atomic<bool> g_pendingTexDirChanged{false};

    // Dirty-checked 30 FPS idle-VBlank skip state (Android only; opt-out via PS2X_SKIP_IDLE_VBLANK=0)
    std::atomic<int32_t> g_bridgeActiveFps60{0};
    std::atomic<int32_t> g_lastVsyncSkipped{0};
    std::atomic<bool> g_hasLastPresent{false};
    std::atomic<uint64_t> g_idleSkipCount{0};
    std::atomic<uint64_t> g_idleSkipMissRegs{0};
    std::atomic<uint64_t> g_idleSkipMissWork{0};
    std::atomic<uint64_t> g_idleSkipMissPrev{0};
    std::atomic<uint64_t> g_idleSkipMissFps60{0};
    bool g_skippedPrevVblank = false;
    Pcsx2GsPrivRegs g_lastPresentRegs{};
    double g_lastPresentDrawCalls = -1.0;
    double g_lastPresentTexUploads = -1.0;
    double g_lastPresentTexCopies = -1.0;

    inline void InvalidateIdleSkipState() noexcept
    {
        g_hasLastPresent.store(false, std::memory_order_release);
        g_skippedPrevVblank = false;
        g_lastVsyncSkipped.store(0, std::memory_order_relaxed);
    }

    void Vsync(const Pcsx2GsPrivRegs *regs)
    {
        if (!g_open || !regs)
            return;
        const int32_t pendingUp = g_pendingUltraPotato.exchange(-1, std::memory_order_acq_rel);
        const bool hasPendingGfx = (g_pendingGraphicsUpdate.exchange(0, std::memory_order_acq_rel) != 0);
        if (pendingUp >= 0 || hasPendingGfx)
        {
            InvalidateIdleSkipState();
            if (hasPendingGfx)
            {
                std::vector<std::pair<std::string, std::string>> batch;
                {
                    std::lock_guard<std::mutex> lock(g_pendingGraphicsMutex);
                    batch.swap(g_pendingGraphicsOptions);
                }
                for (const auto &[k, v] : batch)
                    ApplyQualityOption(g_baselineOptions, k, v);
            }
            if (pendingUp >= 0)
                g_ultraPotatoEnabled.store(pendingUp, std::memory_order_release);
            Pcsx2Config::GSOptions next = g_baselineOptions;
            next.LoadTextureReplacements = GSConfig.LoadTextureReplacements;
            next.LoadTextureReplacementsAsync = GSConfig.LoadTextureReplacementsAsync;
            next.PrecacheTextureReplacements = GSConfig.PrecacheTextureReplacements;
            next.UpscaleMultiplier = g_userScale;
            if (g_ultraPotatoEnabled.load(std::memory_order_acquire) != 0)
            {
                ApplyUltraPotatoOverrides(next);
            }
            EmuConfig.GS = next;
            GSUpdateConfig(next);
        }
        pcsx2gs::g_frame.fetch_add(1u, std::memory_order_relaxed);
        for (const auto &[key, value] : pcsx2gs::frame::TakeOptions())
        {
            if (key == "scale")
                SetScale(static_cast<float>(std::atof(value.c_str())));
        }
        for (u32 i = 0; i < 15u; ++i)
            std::memcpy(g_regs + i * 0x10u, &regs->regset1[i], 8);
        std::memcpy(g_regs + 0x1000, &regs->csr, 8);
        std::memcpy(g_regs + 0x1010, &regs->imr, 8);
        std::memcpy(g_regs + 0x1040, &regs->busdir, 8);
        std::memcpy(g_regs + 0x1080, &regs->siglblid, 8);
        const bool texDirPending = g_pendingTexDirChanged.load(std::memory_order_relaxed);
#if defined(__ANDROID__)
        static const bool s_skipIdleVblankEnabled = [] {
            const char *v = std::getenv("PS2X_SKIP_IDLE_VBLANK");
            return !(v && v[0] == '0');
        }();
        const double curDrawCalls = g_perfmon.GetCounter(GSPerfMon::DrawCalls);
        const double curTexUploads = g_perfmon.GetCounter(GSPerfMon::TextureUploads);
        const double curTexCopies = g_perfmon.GetCounter(GSPerfMon::TextureCopies);
        const bool hasLast = g_hasLastPresent.load(std::memory_order_acquire);
        const bool isFps60 = (g_bridgeActiveFps60.load(std::memory_order_relaxed) != 0);
        const bool regsMatch =
            hasLast &&
            (std::memcmp(regs->regset1, g_lastPresentRegs.regset1, sizeof(regs->regset1)) == 0) &&
            (regs->csr & ~0x2000ull) == (g_lastPresentRegs.csr & ~0x2000ull);
        const bool noNewWork =
            (curDrawCalls == g_lastPresentDrawCalls) &&
            (curTexUploads == g_lastPresentTexUploads) &&
            (curTexCopies == g_lastPresentTexCopies);
        if (s_skipIdleVblankEnabled &&
            !isFps60 &&
            !g_skippedPrevVblank &&
            hasLast &&
            !texDirPending &&
            !pcsx2gs::g_frameCheck &&
            regsMatch &&
            noNewWork)
        {
            g_skippedPrevVblank = true;
            g_lastVsyncSkipped.store(1, std::memory_order_relaxed);
            g_idleSkipCount.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
        if (s_skipIdleVblankEnabled && hasLast)
        {
            if (isFps60)
                g_idleSkipMissFps60.fetch_add(1u, std::memory_order_relaxed);
            else if (g_skippedPrevVblank)
                g_idleSkipMissPrev.fetch_add(1u, std::memory_order_relaxed);
            else if (!regsMatch)
                g_idleSkipMissRegs.fetch_add(1u, std::memory_order_relaxed);
            else if (!noNewWork)
                g_idleSkipMissWork.fetch_add(1u, std::memory_order_relaxed);
        }
        g_skippedPrevVblank = false;
        g_lastVsyncSkipped.store(0, std::memory_order_relaxed);
        g_lastPresentRegs = *regs;
#endif
        pcsx2gs::frame::GsVSync();
        GSvsync((regs->csr & 0x2000u) ? 0u : 1u, true);
#if defined(__ANDROID__)
        // Capture perfmon counters AFTER GSvsync so host presentation draws (merge/CAS/FXAA/present)
        // are included in the baseline and do not defeat idle-VBlank detection on the next field.
        g_lastPresentDrawCalls = g_perfmon.GetCounter(GSPerfMon::DrawCalls);
        g_lastPresentTexUploads = g_perfmon.GetCounter(GSPerfMon::TextureUploads);
        g_lastPresentTexCopies = g_perfmon.GetCounter(GSPerfMon::TextureCopies);
        g_hasLastPresent.store(true, std::memory_order_release);
#endif
        static bool s_dpGpuTimingOn = false;
        static bool s_dpPerfPrevValid = false;
        static double s_dpPrevPerf[GSPerfMon::CounterLast] = {};
        if (pcsx2gs::prof::active())
        {
            if (g_gs_device && !s_dpGpuTimingOn)
            {
                s_dpGpuTimingOn = g_gs_device->SetGPUTimingEnabled(true);
            }
            auto perfDelta = [&](GSPerfMon::counter_t c) -> double {
                const double cur = g_perfmon.GetCounter(c);
                const double prev = s_dpPrevPerf[c];
                s_dpPrevPerf[c] = cur;
                if (!s_dpPerfPrevValid || cur < prev)
                    return 0.0;
                return cur - prev;
            };
            const double dDrawCalls = perfDelta(GSPerfMon::DrawCalls);
            const double dPrims = perfDelta(GSPerfMon::Prim);
            const double dDraw = perfDelta(GSPerfMon::Draw);
            const double dRenderPasses = perfDelta(GSPerfMon::RenderPasses);
            const double dBarriers = perfDelta(GSPerfMon::Barriers);
            const double dReadbacks = perfDelta(GSPerfMon::Readbacks);
            const double dTexCopies = perfDelta(GSPerfMon::TextureCopies);
            const double dTexUploads = perfDelta(GSPerfMon::TextureUploads);
            const double dSwizzle = perfDelta(GSPerfMon::Swizzle);
            const double dUnswizzle = perfDelta(GSPerfMon::Unswizzle);
            const double dSyncPoint = perfDelta(GSPerfMon::SyncPoint);
            s_dpPerfPrevValid = true;
            pcsx2gs::prof::recordPerfMonFrame(
                dDrawCalls, dPrims, dDraw, dRenderPasses, dBarriers, dReadbacks,
                dTexCopies, dTexUploads, dSwizzle, dUnswizzle, dSyncPoint);
            static uint32_t s_dpMemTick = 0;
            if ((++s_dpMemTick & 15u) == 0u)
            {
                uint64_t srcB = 0, tgtB = 0, hashB = 0, vmaUsed = 0, vmaBudget = 0, vmaAlloc = 0;
                if (g_texture_cache)
                {
                    srcB = g_texture_cache->GetSourceMemoryUsage();
                    tgtB = g_texture_cache->GetTargetMemoryUsage();
                    hashB = g_texture_cache->GetTotalHashCacheMemoryUsage();
                }
#if defined(__ANDROID__)
                if (g_gs_device && g_gs_device->GetRenderAPI() == RenderAPI::Vulkan)
                {
                    if (auto *vk = static_cast<GSDeviceVK *>(g_gs_device.get()); vk && vk->GetAllocator())
                    {
                        VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
                        vmaGetHeapBudgets(vk->GetAllocator(), budgets);
                        for (u32 h = 0; h < VK_MAX_MEMORY_HEAPS; ++h)
                        {
                            vmaUsed += budgets[h].usage;
                            vmaBudget += budgets[h].budget;
                            vmaAlloc += budgets[h].statistics.allocationBytes;
                        }
                    }
                }
#endif
                pcsx2gs::prof::recordMemoryStats(srcB, tgtB, hashB, vmaUsed, vmaBudget, vmaAlloc);
            }
        }
        else if (g_gs_device && s_dpGpuTimingOn)
        {
            g_gs_device->SetGPUTimingEnabled(false);
            s_dpGpuTimingOn = false;
            s_dpPerfPrevValid = false;
        }
        else
        {
            s_dpPerfPrevValid = false;
        }
        WritePresentStats();

        // Process pending texture pack folder changes safely on GSThread at frame boundary
        if (g_pendingTexDirChanged.exchange(false, std::memory_order_acq_rel))
        {
            std::string dir;
            {
                std::lock_guard<std::mutex> lock(g_texDirMutex);
                dir = g_pendingTexDir;
            }
            Pcsx2Config::GSOptions oldConfig = GSConfig;
            if (!dir.empty()) {
                pcsx2gs::SetTextureFolder(dir.c_str());
                EmuConfig.GS.LoadTextureReplacements = true;
                EmuConfig.GS.LoadTextureReplacementsAsync = true;
            } else {
                pcsx2gs::SetTextureFolder("");
                EmuConfig.GS.LoadTextureReplacements = false;
            }
            GSUpdateConfig(EmuConfig.GS);
            if (g_gs_renderer) {
                GSTextureReplacements::UpdateConfig(oldConfig);
                GSTextureReplacements::GameChanged();
                GSTextureReplacements::ReloadReplacementMap();
                g_gs_renderer->PurgeTextureCache(true, false, true);
            }
        }
    }

    void Reset()
    {
        InvalidateIdleSkipState();
        if (g_open)
            GSreset(false);
    }

    void ReadFifo(uint8_t *dst, uint32_t qwc)
    {
#if !defined(__ANDROID__)
        if (g_open && dst && qwc)
            GSInitAndReadFIFO(dst, qwc);
#else
        (void)dst;
        (void)qwc;
#endif
    }
    void Resize(uint32_t width, uint32_t height)
    {
        InvalidateIdleSkipState();
        if (!g_open || width == 0u || height == 0u)
            return;
        g_window.surface_width = width;
        g_window.surface_height = height;
        pcsx2gs::SetRenderWindow(g_window);
        GSResizeDisplayWindow(width, height, 1.0f);
    }

    void SetScale(float scale)
    {
        InvalidateIdleSkipState();
        if (!g_open)
            return;
        g_userScale = std::max(0.25f, scale);
        g_baselineOptions.UpscaleMultiplier = g_userScale;
        Pcsx2Config::GSOptions options = GSConfig;
        options.UpscaleMultiplier = g_userScale;
#if defined(__ANDROID__)
        options.InterlaceMode = GSInterlaceMode::Off;
        if (g_userScale >= 3.0f && options.FXAA && options.CASMode != GSCASMode::Disabled)
        {
            __android_log_print(ANDROID_LOG_WARN, "pcsx2-gs",
                "SetScale(%.2fx): both FXAA and CAS are enabled (two extra fullscreen post-FX passes per frame)",
                g_userScale);
        }
#endif
        EmuConfig.GS = options;
        GSUpdateConfig(options);
    }

    // As GSState::Defrost: a hardware reset (the HW renderer empties its texture cache and targets), then the memory.
    void LoadVram(const uint8_t *data, uint32_t size)
    {
        InvalidateIdleSkipState();
        if (!g_open || !data || !g_gs_renderer)
            return;
        g_gs_renderer->Reset(true);
        const size_t n = std::min<size_t>(size, g_gs_renderer->m_mem.m_vmsize);
        std::memcpy(g_gs_renderer->m_mem.m_vm8, data, n);
        pcsx2gs::tex::Load(data, n);
    }

    uint32_t SaveVram(uint8_t *dst, uint32_t size)
    {
        if (!g_open || !dst || !g_gs_renderer)
            return 0;
        // Direct host VRAM copy: avoid calling Vulkan Flush/ReadbackTextureCache across threads on mobile
        const uint32_t bytes = std::min<uint32_t>(size, g_gs_renderer->m_mem.m_vmsize);
        std::memcpy(dst, g_gs_renderer->m_mem.m_vm8, bytes);
        return bytes;
    }

    // As GSState::InitReadFIFO, for an arbitrary transfer and leaving m_env/m_tr alone.
    uint32_t ReadLocal(uint8_t *dst, uint32_t size, uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg)
    {
#if defined(__ANDROID__)
        (void)dst;
        (void)size;
        (void)bitbltbuf;
        (void)trxpos;
        (void)trxreg;
        return 0;
#else
        if (!g_open || !dst || !size || !g_gs_renderer)
            return 0;
        return size;
#endif
    }

    int Snapshot(const char *path)
    {
        u32 width = 0, height = 0;
        std::vector<u32> pixels;
        if (!g_open || !path || !GSSaveSnapshotToMemory(0, 0, false, false, &width, &height, &pixels) || !width || !height)
            return 0;
        std::FILE *file = std::fopen(path, "wb");
        if (!file)
            return 0;
        const u32 rowBytes = (width * 3u + 3u) & ~3u;
        const u32 imageBytes = rowBytes * height;
        u8 header[54] = {'B', 'M'};
        const auto put32 = [&](u32 offset, u32 value) { std::memcpy(header + offset, &value, 4); };
        put32(2, 54u + imageBytes);
        put32(10, 54u);
        put32(14, 40u);
        put32(18, width);
        put32(22, height);
        header[26] = 1;
        header[28] = 24;
        put32(34, imageBytes);
        std::fwrite(header, 1, sizeof(header), file);
        std::vector<u8> row(rowBytes, 0);
        for (u32 y = height; y-- > 0;)
        {
            for (u32 x = 0; x < width; ++x)
            {
                const u32 c = pixels[static_cast<size_t>(y) * width + x];
                row[x * 3 + 0] = static_cast<u8>(c >> 16);
                row[x * 3 + 1] = static_cast<u8>(c >> 8);
                row[x * 3 + 2] = static_cast<u8>(c);
            }
            std::fwrite(row.data(), 1, rowBytes, file);
        }
        std::fclose(file);
        return 1;
    }

    void UpdateWindow(void *hwnd, uint32_t width, uint32_t height)
    {
        InvalidateIdleSkipState();
        if (!g_open || !hwnd)
            return;
#if defined(__ANDROID__)
        __android_log_print(ANDROID_LOG_INFO, "pcsx2-gs", "Bridge::UpdateWindow: updating window handle=%p (%ux%u)", hwnd, width, height);
#endif
        g_window.window_handle = hwnd;
        if (width > 0 && height > 0)
        {
            g_window.surface_width = width;
            g_window.surface_height = height;
        }
        pcsx2gs::SetRenderWindow(g_window);
        GSUpdateDisplayWindow();
#if defined(__ANDROID__)
        __android_log_print(ANDROID_LOG_INFO, "pcsx2-gs", "Bridge::UpdateWindow: GSUpdateDisplayWindow completed successfully");
#endif
    }

    const Pcsx2GsApi g_api = {PCSX2GS_API_VERSION, Open, Close, Gif, Vsync, Reset, ReadFifo, Resize, SetScale, LoadVram, SaveVram, ReadLocal, pcsx2gs::SetOsd, Snapshot, pcsx2gs::SetMenu, pcsx2gs::MenuInput, UpdateWindow};
}

#if defined(_WIN32)
#define PCSX2GS_EXPORT __declspec(dllexport)
#else
#define PCSX2GS_EXPORT __attribute__((visibility("default")))
#endif

extern "C" PCSX2GS_EXPORT const Pcsx2GsApi *pcsx2gs_get_api(uint32_t version)
{
    return version == PCSX2GS_API_VERSION ? &g_api : nullptr;
}

// The aspect ratio while the game runs (0 = 4:3, 1 = 16:9, 2 = fill the window), read at every present: the port uses
// it to follow the game's own 4:3 / 16:9 option. Exported on its own so that the API table above stays the same.
extern "C" PCSX2GS_EXPORT void pcsx2gs_set_aspect(uint32_t mode)
{
    InvalidateIdleSkipState();
    EmuConfig.CurrentAspectRatio = mode == 2u ? AspectRatioType::Stretch : mode == 1u ? AspectRatioType::R16_9 : AspectRatioType::R4_3;
}

extern "C" PCSX2GS_EXPORT void pcsx2gs_set_active_fps60(int32_t active)
{
    const int32_t val = active ? 1 : 0;
    if (g_bridgeActiveFps60.exchange(val, std::memory_order_relaxed) != val)
        InvalidateIdleSkipState();
}

extern "C" PCSX2GS_EXPORT int32_t pcsx2gs_last_vsync_skipped(void)
{
    return g_lastVsyncSkipped.load(std::memory_order_relaxed);
}

extern "C" PCSX2GS_EXPORT void pcsx2gs_get_idle_skip_stats(
    uint64_t *skipped, uint64_t *missRegs, uint64_t *missWork, uint64_t *missPrev, uint64_t *missFps60)
{
    if (skipped) *skipped = g_idleSkipCount.load(std::memory_order_relaxed);
    if (missRegs) *missRegs = g_idleSkipMissRegs.load(std::memory_order_relaxed);
    if (missWork) *missWork = g_idleSkipMissWork.load(std::memory_order_relaxed);
    if (missPrev) *missPrev = g_idleSkipMissPrev.load(std::memory_order_relaxed);
    if (missFps60) *missFps60 = g_idleSkipMissFps60.load(std::memory_order_relaxed);
}

#if defined(__ANDROID__)
extern "C" uint32_t vkswapchain_get_pretransform_info(char *buf, uint32_t size);
#endif
extern "C" PCSX2GS_EXPORT uint32_t pcsx2gs_get_pretransform_info(char *buf, uint32_t size)
{
#if defined(__ANDROID__)
    return vkswapchain_get_pretransform_info(buf, size);
#else
    (void)buf;
    (void)size;
    return 0u;
#endif
}

extern "C" PCSX2GS_EXPORT void pcsx2gs_set_texture_folder(const char *dir)
{
    {
        std::lock_guard<std::mutex> lock(g_texDirMutex);
        g_pendingTexDir = dir ? dir : "";
        g_pendingTexDirChanged.store(true, std::memory_order_release);
    }
    // If GS is not yet running or renderer not yet created, apply immediately
    if (!g_open || !g_gs_renderer) {
        if (dir && *dir) {
            pcsx2gs::SetTextureFolder(dir);
            EmuConfig.GS.LoadTextureReplacements = true;
            EmuConfig.GS.LoadTextureReplacementsAsync = true;
        } else {
            pcsx2gs::SetTextureFolder("");
            EmuConfig.GS.LoadTextureReplacements = false;
        }
        GSUpdateConfig(EmuConfig.GS);
        g_pendingTexDirChanged.store(false, std::memory_order_relaxed);
    }
}

extern "C" PCSX2GS_EXPORT void pcsx2gs_update_window(void *hwnd, uint32_t width, uint32_t height)
{
    UpdateWindow(hwnd, width, height);
}

namespace
{
    std::atomic<int32_t> g_frameskipMode{0};
    std::atomic<int32_t> g_skipPresentOnce{0};
}

extern "C" PCSX2GS_EXPORT void pcsx2gs_set_frameskip(int32_t mode)
{
    g_frameskipMode.store(mode, std::memory_order_release);
}

extern "C" PCSX2GS_EXPORT int32_t pcsx2gs_get_frameskip(void)
{
    return g_frameskipMode.load(std::memory_order_relaxed);
}

extern "C" PCSX2GS_EXPORT void pcsx2gs_set_skip_present(int32_t skip)
{
    g_skipPresentOnce.store(skip ? 1 : 0, std::memory_order_release);
}

extern "C" PCSX2GS_EXPORT int32_t pcsx2gs_consume_skip_present(void)
{
    return g_skipPresentOnce.exchange(0, std::memory_order_acq_rel);
}

extern "C" PCSX2GS_EXPORT void pcsx2gs_set_ultra_potato(int32_t enabled)
{
    const int32_t val = enabled ? 1 : 0;
    g_ultraPotatoEnabled.store(val, std::memory_order_release);
    g_pendingUltraPotato.store(val, std::memory_order_release);
}

extern "C" PCSX2GS_EXPORT void pcsx2gs_flush_shader_cache(int wait_for_disk)
{
#if defined(__ANDROID__)
    if (g_vulkan_shader_cache)
    {
        g_vulkan_shader_cache->FlushPipelineCache();
        if (wait_for_disk != 0)
            VKShaderCache::WaitForPendingFlush();
    }
#else
    (void)wait_for_disk;
#endif
}

extern "C" PCSX2GS_EXPORT int pcsx2gs_warm_vulkan(
    const char *resources, const char *cache,
    void (*progress_cb)(int done, int total, void *user), void *user)
{
#if defined(__ANDROID__)
    if (g_open || g_gs_device)
        return 0;

    pcsx2gs::SetFolders(resources ? resources : "", cache ? cache : "");
    WindowInfo wi{};
    wi.type = WindowInfo::Type::Surfaceless;
    wi.surface_width = 1u;
    wi.surface_height = 1u;
    pcsx2gs::SetRenderWindow(wi);

    Pcsx2Config::GSOptions options;
    options.Renderer = GSRendererType::VK;
    const char *scaleEnv = std::getenv("PS2X_GS_SCALE");
    options.UpscaleMultiplier = scaleEnv ? std::clamp(static_cast<float>(std::atof(scaleEnv)), 0.25f, 8.0f) : 1.0f;
    ApplyGameFixes(options);
    const char *upEnv = std::getenv("PS2X_ULTRA_POTATO");
    const bool ultraPotato = (g_ultraPotatoEnabled.load(std::memory_order_acquire) != 0) || (upEnv && *upEnv == '1');
    if (ultraPotato)
        ApplyUltraPotatoOverrides(options);
    EmuConfig.GS = options;
    GSConfig = options;

    auto dev = std::make_unique<GSDeviceVK>();
    GSDeviceVK *vkDev = dev.get();
    g_gs_device = std::move(dev);

    if (!vkDev->Create(GSVSyncMode::Disabled, false))
    {
        __android_log_print(ANDROID_LOG_WARN, "pcsx2-gs", "pcsx2gs_warm_vulkan: GSDeviceVK::Create(Surfaceless) failed");
        vkDev->Destroy();
        g_gs_device.reset();
        return 0;
    }

    vkDev->StartWarmup(false);
    while (vkDev->IsWarmupRunning())
    {
        size_t done = 0, total = 0;
        vkDev->GetWarmupProgress(done, total);
        if (progress_cb)
            progress_cb(static_cast<int>(done), static_cast<int>(total), user);
        std::this_thread::sleep_for(std::chrono::milliseconds(35));
    }
    vkDev->WaitForWarmup();
    {
        size_t done = 0, total = 0;
        vkDev->GetWarmupProgress(done, total);
        if (progress_cb)
            progress_cb(static_cast<int>(done), static_cast<int>(total), user);
    }

    if (g_vulkan_shader_cache)
    {
        g_vulkan_shader_cache->FlushPipelineCache();
        VKShaderCache::WaitForPendingFlush();
    }

    vkDev->Destroy();
    g_gs_device.reset();
    return 1;
#else
    (void)resources;
    (void)cache;
    (void)progress_cb;
    (void)user;
    return 0;
#endif
}

extern "C" PCSX2GS_EXPORT void pcsx2gs_set_option(const char *key, const char *value)
{
    if (!key || !value)
        return;
    if (std::strcmp(key, "native_render") == 0)
        pcsx2gs::g_nativeMode.store(std::strcmp(value, "shadow") == 0 ? 1 : std::strcmp(value, "live") == 0 ? 2 : 0,
            std::memory_order_relaxed);
    else if (std::strcmp(key, "native_picture") == 0)
        pcsx2gs::g_nativePicture.store(*value != '0', std::memory_order_relaxed);
    else if (std::strcmp(key, "native_picture_dump") == 0)
        pcsx2gs::native::PictureDump(value);
    else if (std::strcmp(key, "native_checks") == 0)
        pcsx2gs::g_nativeChecks.store(*value != '0', std::memory_order_relaxed);
    else if (std::strcmp(key, "frame_check") == 0)
        g_frameCheckWanted.store(*value != '0' ? 1 : 0, std::memory_order_relaxed);
    else if (std::strcmp(key, "native_textures") == 0)
        pcsx2gs::tex::g_mode.store(std::clamp(std::atoi(value), 0, 2), std::memory_order_relaxed);
    else if (std::strcmp(key, "native_textures_timed") == 0)
        pcsx2gs::tex::g_timed.store(std::atoi(value) != 0, std::memory_order_relaxed);
    else if (std::strcmp(key, "native_no_rt") == 0)
        pcsx2gs::g_nativeNoRt.store(*value != '0', std::memory_order_relaxed);
    else if (std::strcmp(key, "native_quads") == 0)
        pcsx2gs::g_nativeQuads.store(*value != '0', std::memory_order_relaxed);
    else if (std::strcmp(key, "dof") == 0)
        pcsx2gs::g_drawDof.store(*value != '0', std::memory_order_relaxed);
    else if (std::strcmp(key, "precise_depth") == 0)
        pcsx2gs::g_preciseDepth.store(*value != '0', std::memory_order_relaxed);
    else if (std::strcmp(key, "perspective_shading") == 0)
        pcsx2gs::g_perspectiveShading.store(*value != '0', std::memory_order_relaxed);
    else if (std::strcmp(key, "cas") == 0 || std::strcmp(key, "cas_sharpness") == 0 ||
             std::strcmp(key, "fxaa") == 0 || std::strcmp(key, "texture_filtering") == 0 ||
             std::strcmp(key, "anisotropy") == 0 || std::strcmp(key, "blending") == 0 ||
             std::strcmp(key, "skipdraw") == 0)
    {
        std::lock_guard<std::mutex> lock(g_pendingGraphicsMutex);
        g_pendingGraphicsOptions.emplace_back(key, value);
        g_pendingGraphicsUpdate.store(1, std::memory_order_release);
    }
}

// ---- Native draw batching & packet takeover inside pcsx2gs ----
namespace
{
    struct NativeDrawStats
    {
        uint64_t draws = 0, vertices = 0, unpaired = 0;
        uint64_t foreign = 0;
        uint64_t recordPath = 0, dropped = 0, sentRebuilt = 0, dropMismatch = 0;
        uint64_t byProgram[8] = {}, verticesBy[8] = {};
    } g_nativeStats;

    using CensusKey = std::array<uint64_t, 3>;
    std::map<CensusKey, uint64_t> g_nativeCensus;
    std::map<std::string, uint64_t> g_nativeDecisions;
    uint64_t g_nativeDrawsPerPair[3] = {};
    uint32_t g_nativePairDraws = 0;
    struct NativeXY
    {
        int32_t x, y;
        bool adc;
    };
    std::vector<NativeXY> g_nativeXY;
    size_t g_nativeXYRecord = 0;
    int g_nativeOverlap = -1;

    bool nativeTrianglesOverlap()
    {
        struct Tri
        {
            int64_t x[3], y[3];
            int64_t minx, maxx, miny, maxy;
            int64_t sign;
        };
        std::vector<Tri> tris;
        for (size_t i = 2; i < g_nativeXY.size(); ++i)
        {
            if (g_nativeXY[i].adc)
                continue;
            Tri t;
            for (int k = 0; k < 3; ++k)
            {
                t.x[k] = g_nativeXY[i - 2 + k].x;
                t.y[k] = g_nativeXY[i - 2 + k].y;
            }
            const int64_t area = (t.x[1] - t.x[0]) * (t.y[2] - t.y[0]) - (t.y[1] - t.y[0]) * (t.x[2] - t.x[0]);
            if (area == 0)
                continue;
            t.sign = area > 0 ? 1 : -1;
            t.minx = std::min({t.x[0], t.x[1], t.x[2]});
            t.maxx = std::max({t.x[0], t.x[1], t.x[2]});
            t.miny = std::min({t.y[0], t.y[1], t.y[2]});
            t.maxy = std::max({t.y[0], t.y[1], t.y[2]});
            tris.push_back(t);
        }
        const auto separates = [](const Tri &a, const Tri &b) {
            for (int e = 0; e < 3; ++e)
            {
                const int64_t ex = a.x[(e + 1) % 3] - a.x[e], ey = a.y[(e + 1) % 3] - a.y[e];
                bool outside = true;
                for (int k = 0; k < 3 && outside; ++k)
                    outside = a.sign * (ex * (b.y[k] - a.y[e]) - ey * (b.x[k] - a.x[e])) <= 0;
                if (outside)
                    return true;
            }
            return false;
        };
        for (size_t i = 0; i < tris.size(); ++i)
            for (size_t j = i + 1; j < tris.size(); ++j)
            {
                const Tri &a = tris[i], &b = tris[j];
                if (a.maxx <= b.minx || b.maxx <= a.minx || a.maxy <= b.miny || b.maxy <= a.miny)
                    continue;
                if (!separates(a, b) && !separates(b, a))
                    return true;
            }
        return false;
    }
}

namespace pcsx2gs
{
    bool g_nativeRecordOpen = false;
    bool g_nativeBatchOpen = false;
    bool g_nativeShadowPair = false;
    bool g_nativeLivePair = false;
    bool g_nativeCap = false;
    bool g_nativeTake = false;
    uint64_t g_nativeRecordTag[2] = {};
    uint32_t g_nativeSkipQwc = 0;

    void NativeDecisionMet(const char *key, bool pass_then_fail)
    {
        ++g_nativePairDraws;
        std::string k = key;
        if (pass_then_fail)
        {
            if (g_nativeOverlap < 0)
                g_nativeOverlap = nativeTrianglesOverlap() ? 1 : 0;
            k += g_nativeOverlap ? " | tris overlap yes" : " | tris overlap no";
        }
        ++g_nativeDecisions[k];
    }

    void NativeDrawGate(GSState &gs);
    bool NativeTake(GSState &gs, u32 count);
    bool NativeTraceSkip();
    void NativeTraceDone(GSState &gs);
    const GIFPackedReg *NativeRebuild();
    const GSVertex *NativeQueueVertices();
    void NativeMaterialise(GSState &gs, u8 why);
    void NativeFlushed(GSState &, bool prim_flushed);
}

namespace
{
    bool nativeBatching() { return !GSConfig.UserHacks_DrawBuffering; }

    void nativeBatchOpen()
    {
        const int mode = pcsx2gs::g_nativeMode.load(std::memory_order_relaxed);
        pcsx2gs::g_nativeLivePair = mode == 2 && g_gs_device && g_gs_device->GetRenderAPI() == RenderAPI::Vulkan;
        pcsx2gs::g_nativeShadowPair = !pcsx2gs::g_nativeLivePair;
        pcsx2gs::g_nativeCap = pcsx2gs::g_nativeShadowPair;
        if (pcsx2gs::g_nativeShadowPair)
        {
            g_nativeXY.clear();
            g_nativeOverlap = -1;
            g_nativePairDraws = 0;
            if (GSRendererHW *hw = dynamic_cast<GSRendererHW *>(g_gs_renderer.get()))
                hw->KamiteNativePathReset();
        }
        pcsx2gs::g_nativeBatchOpen = true;
        pcsx2gs::native::BatchBegin();
    }

    void nativeBatchClose(bool prim_flushed)
    {
        if (g_gs_renderer && g_gs_renderer->m_km_virtual)
            pcsx2gs::native::QueueDetach();
        if (pcsx2gs::g_nativeShadowPair && pcsx2gs::native::BatchRecords() != 0u)
        {
            ++g_nativeDrawsPerPair[g_nativePairDraws < 2u ? g_nativePairDraws : 2u];
            if (GSRendererHW *hw = dynamic_cast<GSRendererHW *>(g_gs_renderer.get()))
            {
                if (g_nativePairDraws == 0u)
                    hw->KamiteNativeNoDraw(prim_flushed);
                pcsx2gs::native::HW::Own(*hw);
            }
        }
        if (pcsx2gs::g_nativeLivePair)
            pcsx2gs::native::LiveEnd();
        pcsx2gs::native::End();
        pcsx2gs::g_nativeBatchOpen = false;
        pcsx2gs::g_nativeShadowPair = false;
        pcsx2gs::g_nativeLivePair = false;
        pcsx2gs::g_nativeCap = false;
    }

    void nativeSendRebuilt(const Pcsx2GsNativeDraw &draw)
    {
        const u8 *p = pcsx2gs::native::HW::Rebuild(draw.tag, draw.vertices, draw.count, true);
        ++g_nativeStats.sentRebuilt;
        GSgifTransfer(p, 1u + 3u * draw.count);
    }

    bool nativeDrawsOn()
    {
        return pcsx2gs::g_nativeMode.load(std::memory_order_relaxed) != 0 && g_gs_device &&
               g_gs_device->GetRenderAPI() == RenderAPI::Vulkan;
    }
}

void pcsx2gs::NativeDrawGate(GSState &gs)
{
    if (!pcsx2gs::g_nativeShadowPair && !pcsx2gs::g_nativeLivePair)
        return;
    if (pcsx2gs::native::HW::Gate(gs))
        return;
    ++g_nativeStats.foreign;
    pcsx2gs::g_nativeShadowPair = false;
    pcsx2gs::g_nativeLivePair = false;
    pcsx2gs::g_nativeCap = false;
}

bool pcsx2gs::NativeTake(GSState &gs, u32 count)
{
    if (!pcsx2gs::g_nativeLivePair)
        return false;
    return pcsx2gs::native::HW::Take(gs, count);
}

bool pcsx2gs::NativeTraceSkip() { return pcsx2gs::native::HW::TraceSkip(); }
void pcsx2gs::NativeTraceDone(GSState &gs) { pcsx2gs::native::HW::TraceDone(gs); }

const GIFPackedReg *pcsx2gs::NativeRebuild()
{
    uint32_t n = 0;
    const Pcsx2GsNativeVertex *v = pcsx2gs::native::RecordVertices(n);
    return reinterpret_cast<const GIFPackedReg *>(pcsx2gs::native::HW::Rebuild(g_nativeRecordTag, v, n, false));
}
const GSVertex *pcsx2gs::NativeQueueVertices() { return pcsx2gs::native::QueueVertices(); }
void pcsx2gs::NativeMaterialise(GSState &gs, u8 why) { pcsx2gs::native::HW::Materialise(gs, why); }

bool pcsx2gs::NativeDropPacket(const uint8_t *&data, uint32_t &qwc)
{
    if (g_nativeSkipQwc == 0)
        return false;
    if (qwc < g_nativeSkipQwc)
    {
        ++g_nativeStats.dropMismatch;
        g_nativeSkipQwc = 0;
        return false;
    }
    ++g_nativeStats.dropped;
    data += static_cast<size_t>(g_nativeSkipQwc) * 16u;
    qwc -= g_nativeSkipQwc;
    g_nativeSkipQwc = 0;
    return qwc == 0;
}

void pcsx2gs::NativeFlushed(GSState &, bool prim_flushed)
{
    std::vector<NativeXY> record;
    if (pcsx2gs::g_nativeRecordOpen && pcsx2gs::g_nativeShadowPair && g_nativeXYRecord <= g_nativeXY.size())
        record.assign(g_nativeXY.begin() + static_cast<std::ptrdiff_t>(g_nativeXYRecord), g_nativeXY.end());
    nativeBatchClose(prim_flushed);
    if (pcsx2gs::g_nativeRecordOpen)
    {
        nativeBatchOpen();
        if (pcsx2gs::g_nativeShadowPair)
        {
            g_nativeXY = std::move(record);
            g_nativeXYRecord = 0;
        }
    }
}

extern "C" PCSX2GS_EXPORT uint32_t pcsx2gs_native_on(void)
{
    return g_open && nativeDrawsOn() && pcsx2gs::screen::Ready() ? 1u : 0u;
}

static bool g_screenDraw = false;

extern "C" PCSX2GS_EXPORT void pcsx2gs_native_draw(const Pcsx2GsNativeDraw *draw)
{
    if (!draw || !g_open || !g_gs_renderer)
        return;
    if (!nativeDrawsOn())
    {
        if (draw->packet_omitted && draw->program != PCSX2GS_SCREEN_PROGRAM)
            nativeSendRebuilt(*draw);
        return;
    }
    if (draw->program == PCSX2GS_SCREEN_PROGRAM)
    {
        Pcsx2GsScreenOp op;
        std::memcpy(&op, draw->vertices, sizeof(op));
        g_screenDraw = true;
        if (op.kind == PCSX2GS_SCREEN_MOVIE)
        {
            const size_t head = offsetof(Pcsx2GsScreenOp, table);
            pcsx2gs::screen::Movie(op, reinterpret_cast<const uint8_t *>(draw->vertices) + head, draw->count * sizeof(Pcsx2GsNativeVertex) - head);
            pcsx2gs::frame::GsScreen(op.kind);
            return;
        }
        g_gs_renderer->Flush(GSState::GSFlushReason::UNKNOWN);
        if (!pcsx2gs::screen::Run(op))
        {
            alignas(16) u8 packet[sizeof(op.table)];
            std::memcpy(packet, op.table, sizeof(packet));
            pcsx2gs::frame::GsFallback(true);
            GSgifTransfer(packet, std::min<u32>(op.count, sizeof(packet) / 16u));
            if (pcsx2gs::frame::On())
                g_gs_renderer->Flush(GSState::GSFlushReason::UNKNOWN);
            pcsx2gs::frame::GsFallback(false);
        }
        if (pcsx2gs::g_pixelProbeFrame >= 0)
            pcsx2gs::PixelProbe("screen op");
        pcsx2gs::frame::GsScreen(op.kind);
        return;
    }
    if (pcsx2gs::g_nativeRecordOpen)
        ++g_nativeStats.unpaired;
    if (!nativeBatching())
    {
        if (pcsx2gs::g_nativeBatchOpen)
            nativeBatchClose(false);
        g_gs_renderer->Flush(GSState::GSFlushReason::UNKNOWN);
    }
    else if (pcsx2gs::g_nativeBatchOpen && g_gs_renderer->KamitePendingIndices() == 0u)
        nativeBatchClose(false);
    ++g_nativeStats.draws;
    g_nativeStats.vertices += draw->count;
    ++g_nativeStats.byProgram[draw->program & 7u];
    g_nativeStats.verticesBy[draw->program & 7u] += draw->count;
    if (!pcsx2gs::g_nativeBatchOpen)
        nativeBatchOpen();
    if (pcsx2gs::g_nativeShadowPair)
    {
        const size_t at = g_nativeXY.size();
        g_nativeXYRecord = at;
        g_nativeXY.resize(at + draw->count);
        for (uint32_t i = 0; i < draw->count; ++i)
            g_nativeXY[at + i] = {draw->vertices[i].x, draw->vertices[i].y, i < 2u || draw->vertices[i].adc != 0};
        g_nativeOverlap = -1;
    }
    pcsx2gs::g_nativeRecordOpen = true;
    pcsx2gs::native::RecordBegin(*draw);
    pcsx2gs::g_nativeTake = pcsx2gs::native::QueueOn();
    pcsx2gs::g_nativeRecordTag[0] = draw->tag[0];
    pcsx2gs::g_nativeRecordTag[1] = draw->tag[1];
    pcsx2gs::g_nativeSkipQwc = 0;
    if (pcsx2gs::g_nativeTake && g_gs_renderer->KamiteRecordPacket(draw->tag, draw->count))
    {
        ++g_nativeStats.recordPath;
        if (!draw->packet_omitted)
            pcsx2gs::g_nativeSkipQwc = 1u + 3u * draw->count;
    }
    else if (draw->packet_omitted)
        nativeSendRebuilt(*draw);
}

extern "C" PCSX2GS_EXPORT void pcsx2gs_native_draw_end(void)
{
    if (!g_open || !g_gs_renderer || !nativeDrawsOn())
        return;
    if (std::exchange(g_screenDraw, false))
        return;
    if (!pcsx2gs::g_nativeRecordOpen)
        ++g_nativeStats.unpaired;
    pcsx2gs::native::RecordEnd();
    pcsx2gs::g_nativeRecordOpen = false;
    pcsx2gs::g_nativeTake = false;
    if (!nativeBatching())
        g_gs_renderer->Flush(GSState::GSFlushReason::UNKNOWN);
}

extern "C" PCSX2GS_EXPORT uint32_t pcsx2gs_native_evidence(const char *base)
{
    return pcsx2gs::native::Evidence(base);
}

extern "C" PCSX2GS_EXPORT uint32_t pcsx2gs_native_pictures(const char *base)
{
    return pcsx2gs::native::Pictures(base);
}

extern "C" PCSX2GS_EXPORT uint32_t pcsx2gs_native_report(char *dst, uint32_t size)
{
    std::string text;
    char line[512];
    std::snprintf(line, sizeof(line),
                  "native draws %llu (vertices %llu; scenery %llu, characters %llu, specular %llu, clip %llu, effects %llu, 2D %llu), foreign %llu, recordPath %llu, dropped %llu, sentRebuilt %llu\n",
                  static_cast<unsigned long long>(g_nativeStats.draws), static_cast<unsigned long long>(g_nativeStats.vertices),
                  static_cast<unsigned long long>(g_nativeStats.byProgram[1]), static_cast<unsigned long long>(g_nativeStats.byProgram[2]),
                  static_cast<unsigned long long>(g_nativeStats.byProgram[3]), static_cast<unsigned long long>(g_nativeStats.byProgram[4]),
                  static_cast<unsigned long long>(g_nativeStats.byProgram[5]), static_cast<unsigned long long>(g_nativeStats.byProgram[6]),
                  static_cast<unsigned long long>(g_nativeStats.foreign), static_cast<unsigned long long>(g_nativeStats.recordPath),
                  static_cast<unsigned long long>(g_nativeStats.dropped), static_cast<unsigned long long>(g_nativeStats.sentRebuilt));
    text += line;
    text += pcsx2gs::screen::Report();
    text += pcsx2gs::frame::Report();
    text += pcsx2gs::native::Report();
    text += pcsx2gs::tex::Report();
    const uint32_t len = static_cast<uint32_t>(text.size());
    if (dst && size)
    {
        const uint32_t k = len < size - 1u ? len : size - 1u;
        std::memcpy(dst, text.data(), k);
        dst[k] = '\0';
    }
    return len;
}
