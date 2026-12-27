#include "runtime/gs/gs_pcsx2_backend.h"
#include "runtime/ps2_native_screen.h"
#include "runtime/gs/gs_aspect.h"
#include "runtime/gs/gs_frame_list.h"
#include "runtime/performance_profiler.h"
#include "runtime/deep_profiler.h"

#include <cinttypes>
#include <cstddef>
#include <condition_variable>
#include <ctime>
#include <mutex>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#if (defined(_WIN32) || defined(__ANDROID__)) && __has_include("pcsx2gs_api.h")
#include "pcsx2gs_api.h"
#define PS2X_HAS_PCSX2_GS 1
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#elif defined(__ANDROID__)
#include <dlfcn.h>
#include <unistd.h>
#include <android/native_window.h>
#include <android/log.h>
typedef void* HWND;
typedef void* HMODULE;
#endif
#endif

#if PS2X_HAS_PCSX2_GS
extern "C" void godhand_perf_record_work_duration(int64_t ns);
extern "C" void pcsx2gs_set_skip_present(int32_t skip);
extern "C" void pcsx2gs_set_active_fps60(int32_t active);
extern "C" int32_t pcsx2gs_last_vsync_skipped(void);
extern "C" void pcsx2gs_get_idle_skip_stats(uint64_t *skipped, uint64_t *missRegs, uint64_t *missWork, uint64_t *missPrev, uint64_t *missFps60);
extern "C" uint32_t pcsx2gs_get_pretransform_info(char *buf, uint32_t size);
static_assert(sizeof(GSVSyncRegs) == sizeof(Pcsx2GsPrivRegs), "GSVSyncRegs must match Pcsx2GsPrivRegs");

namespace
{
    const Pcsx2GsApi *g_api = nullptr;
    void(__cdecl *g_setAspect)(uint32_t) = nullptr; // pcsx2gs_set_aspect, when the DLL has it
    void(*g_updateWindow)(void *, uint32_t, uint32_t) = nullptr;
    void(*g_setFrameskip)(int32_t) = nullptr;
    void(*g_setSkipPresent)(int32_t) = nullptr;
    void(*g_setActiveFps60)(int32_t) = nullptr;
    int32_t(*g_lastVsyncSkipped)(void) = nullptr;
    void(*g_getIdleSkipStats)(uint64_t *, uint64_t *, uint64_t *, uint64_t *, uint64_t *) = nullptr;
    uint32_t(*g_getPretransformInfo)(char *, uint32_t) = nullptr;
    void(*g_setUltraPotato)(int32_t) = nullptr;
    void(*g_flushShaderCache)(int) = nullptr;
    void(*g_setOption)(const char *, const char *) = nullptr;
    void(*g_nativeDraw)(const Pcsx2GsNativeDraw *) = nullptr;
    void(*g_nativeDrawEnd)() = nullptr;
    uint32_t(*g_nativeReport)(char *, uint32_t) = nullptr;
    uint32_t(*g_nativeOn)() = nullptr;
    std::atomic<bool> g_nativeOnNow{false};
    uint32_t(*g_nativeEvidence)(const char *) = nullptr;
    uint32_t(*g_nativePictures)(const char *) = nullptr;
    void(*g_profSetEnabled)(int32_t, uint32_t) = nullptr;
    void(*g_profReset)() = nullptr;
    uint32_t(*g_profSnapshot)(char *, uint32_t) = nullptr;
    void(*g_profFrameDelta)(float *, uint32_t *, uint32_t *, uint32_t *, uint32_t *, uint32_t *, uint32_t *, uint32_t *, float *) = nullptr;
    std::atomic<bool> g_pendingShaderFlush{false};
    std::atomic<bool> g_pendingShaderFlushWait{false};
    std::mutex g_shaderFlushMutex;
    std::condition_variable g_shaderFlushCv;
    uint64_t g_shaderFlushDoneSeq = 0u;
    std::atomic<int32_t> g_ultraPotatoMode{0};
    const std::chrono::steady_clock::time_point g_processStart = std::chrono::steady_clock::now();
    HWND g_parent = nullptr;
    HWND g_child = nullptr;
    std::atomic<uint64_t> g_presents{0u};
    std::atomic<uint32_t> g_clientWidth{0u};
    std::atomic<uint32_t> g_clientHeight{0u};
    std::atomic<void*> g_currentWindow{nullptr};
    std::atomic<bool> g_windowChanged{false};
    std::atomic<bool> g_surfaceValid{true};
    std::atomic<bool> g_perfResetAfterPause{false};
#if defined(__ANDROID__)
    std::mutex g_windowMutex;
    ANativeWindow* g_heldHostWindow = nullptr;
    ANativeWindow* g_activeApiWindow = nullptr;
#endif

    std::atomic<int> g_frameskipMode{0}; // 0=Off (Guarantees uninterrupted 60Hz/30Hz VSync signaling)
    std::atomic<int> g_targetFpsMode{1}; // 0=30 FPS, 1=60 FPS (synced from jni_bridge)
    std::atomic<int> g_activeFps60{0};   // actual game target (0=30 FPS incl. cutscenes, 1=60 FPS)
    uint32_t g_frameskipCounter = 0;
    std::atomic<float> g_pendingScale{0.0f};
    std::atomic<int> g_pendingAspect{-1};

    constexpr size_t K_PERF_RING_SIZE = 128;
    std::atomic<uint32_t> g_perfRingHead{0};
    float g_perfRingMs[K_PERF_RING_SIZE]{};

    constexpr size_t K_PERF_SPIKE_RING_SIZE = 64;
    std::atomic<uint32_t> g_perfSpikeHead{0};
    FrameSpikeRecord g_perfSpikeRing[K_PERF_SPIKE_RING_SIZE]{};
    std::mutex g_spikeMutex;
    char g_lastSpikeReport[512] = "No performance spikes detected (60 FPS solid).";
    std::string g_sessionSpikeLog;
    std::chrono::steady_clock::time_point g_lastSpikeLogTime{};

    std::atomic<uint64_t> g_perfGameFrames{0};
    std::atomic<uint64_t> g_perfRawGifNs{0u};
    std::atomic<float> g_perfLastRawGifMs{0.0f};
    std::atomic<uint64_t> g_perfNativeDrawNs{0u};
    std::atomic<float> g_perfLastNativeDrawMs{0.0f};

    std::atomic<float> g_statScreenFps{60.0f};
    std::atomic<float> g_statAvgFrametimeMs{16.67f};
    std::atomic<float> g_statWorstFrametimeMs{16.67f};
    std::atomic<float> g_statGameFps{60.0f};
    std::atomic<float> g_statGameSpeed{100.0f};

    std::chrono::steady_clock::time_point g_perfLastPresent{};
    std::chrono::steady_clock::time_point g_perfWindowStart{};
    uint32_t g_perfWindowPresents = 0;
    uint64_t g_perfWindowStartGameFrames = 0;
    float g_perfWindowWorstMs = 0.0f;

extern "C" const char* godhand_get_explicit_cache_dir();

namespace {
    std::string getSpikeLogFilePath() {
        const char* cacheDir = godhand_get_explicit_cache_dir();
        if (!cacheDir || !cacheDir[0]) return {};
        std::filesystem::path dir = std::filesystem::path(cacheDir) / "logs";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return (dir / "session_spikes.log").string();
    }

    void appendSpikeLineToDisk(const char* entry) {
        if (!entry || !entry[0]) return;
        const std::string path = getSpikeLogFilePath();
        if (path.empty()) return;

        std::error_code ec;
        const auto sz = std::filesystem::file_size(path, ec);
#if defined(GODHAND_PGO_GEN)
        constexpr size_t kDiskLogMaxBytes = 262144u;
        constexpr size_t kDiskLogKeepBytes = 196608u;
#else
        constexpr size_t kDiskLogMaxBytes = 65536u;
        constexpr size_t kDiskLogKeepBytes = 49152u;
#endif
        if (!ec && sz > kDiskLogMaxBytes) {
            std::FILE* rf = std::fopen(path.c_str(), "rb");
            if (rf) {
                if (std::fseek(rf, static_cast<long>(sz - kDiskLogKeepBytes), SEEK_SET) == 0) {
                    std::string tail(kDiskLogKeepBytes, '\0');
                    const size_t n = std::fread(&tail[0], 1, tail.size(), rf);
                    tail.resize(n);
                    std::fclose(rf);
                    const size_t nl = tail.find('\n');
                    if (nl != std::string::npos) {
                        tail.erase(0, nl + 1);
                    }
                    std::FILE* wf = std::fopen(path.c_str(), "wb");
                    if (wf) {
                        std::fwrite(tail.data(), 1, tail.size(), wf);
                        std::fclose(wf);
                    }
                } else {
                    std::fclose(rf);
                }
            }
        }

        if (std::FILE* fp = std::fopen(path.c_str(), "ab")) {
            std::fputs(entry, fp);
            std::fclose(fp);
        }
    }
}

    std::filesystem::path exeDirectory()
    {
#if defined(_WIN32)
        wchar_t path[MAX_PATH] = {};
        const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
        return length ? std::filesystem::path(path).parent_path() : std::filesystem::current_path();
#else
        const char* explicitDir = godhand_get_explicit_cache_dir();
        std::error_code ec;
        if (explicitDir && *explicitDir) {
            std::filesystem::path p(explicitDir);
            if (std::filesystem::exists(p, ec)) {
                return p;
            }
        }
        std::filesystem::path cacheDir = "/data/data/com.owaissseeee.godhand/files/godhand_cache";
        if (!std::filesystem::exists(cacheDir, ec)) {
            cacheDir = "/data/user/0/com.owaissseeee.godhand/files/godhand_cache";
        }
        if (!std::filesystem::exists(cacheDir, ec)) {
            cacheDir = "/data/data/com.lasvola.godhand/files/godhand_cache";
        }
        return cacheDir;
#endif
    }

    std::string utf8(const std::filesystem::path &path)
    {
        const std::u8string text = path.u8string();
        return std::string(reinterpret_cast<const char *>(text.data()), text.size());
    }

    int envInt(const char *name, int fallback)
    {
        const char *value = std::getenv(name);
        return (value && *value) ? std::atoi(value) : fallback;
    }

#if defined(_WIN32)
    // The child window only shows the GS output: mouse input goes through to the game window (HTTRANSPARENT works
    // because both belong to the main thread, which also pumps this window's messages).
    LRESULT CALLBACK ChildProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
    {
        switch (msg)
        {
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_ERASEBKGND:
            return 1;
        default:
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        }
    }
#endif

    // PS2X_GIF_DUMP=<start seconds>:<fields>:<file>: the GIF stream sent to PCSX2's GS, from the first vsync after
    // <start seconds> of run time, for <fields> fields. Records (little endian): 'M' u32 size + GS local memory at the
    // start, 'G' u32 size + GIF qwords as sent, 'V' u32 size + u64 field + GSVSyncRegs at each vsync.
    // tools/gif_dump.py lists the draws.
    struct GifDump
    {
        double startSeconds = 0.0;
        uint64_t fields = 0u;
        std::FILE *file = nullptr;
        bool active = false;
        bool done = false;
    };

    GifDump &gifDump()
    {
        static GifDump dump = []
        {
            GifDump result;
            const char *value = std::getenv("PS2X_GIF_DUMP");
            unsigned long long fields = 0u;
            char path[512]{};
            if (value && std::sscanf(value, "%lf:%llu:%511[^\n]", &result.startSeconds, &fields, path) == 3)
            {
                result.fields = fields;
                result.file = std::fopen(path, "wb");
            }
            result.done = result.file == nullptr;
            return result;
        }();
        return dump;
    }

    void gifDumpRecord(char type, const void *data, uint32_t size, const void *prefix = nullptr, uint32_t prefixSize = 0u)
    {
        GifDump &dump = gifDump();
        const uint32_t total = size + prefixSize;
        std::fputc(type, dump.file);
        std::fwrite(&total, 4, 1, dump.file);
        if (prefixSize)
            std::fwrite(prefix, 1, prefixSize, dump.file);
        std::fwrite(data, 1, size, dump.file);
    }

    // Bytes per pixel in a host <-> local transfer (PCSX2's trbpp).
    uint32_t transferBits(uint32_t psm)
    {
        switch (psm)
        {
        case 0x00u: case 0x30u: return 32u;
        case 0x01u: case 0x31u: return 24u;
        case 0x02u: case 0x0Au: case 0x32u: case 0x3Au: return 16u;
        case 0x13u: case 0x1Bu: return 8u;
        case 0x14u: case 0x24u: case 0x2Cu: return 4u;
        default: return 32u;
        }
    }

#pragma pack(push, 4)
    struct GSDumpHeader
    {
        uint32_t state_version;
        uint32_t state_size;
        uint32_t serial_offset;
        uint32_t serial_size;
        uint32_t crc;
        uint32_t screenshot_width;
        uint32_t screenshot_height;
        uint32_t screenshot_offset;
        uint32_t screenshot_size;
    };
#pragma pack(pop)

    struct OneTapGsDumpState
    {
        std::atomic<bool> requested{false};
        std::string targetDir;
        std::string savedGsPath;
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;

        std::FILE *gsFile = nullptr;
        std::FILE *dumpFile = nullptr;
        int framesLeft = 0;
    };
    static OneTapGsDumpState s_oneTapDump;
}

// PS2X_FRAME_TIMES with PCSX2's GS: one row per present (vsync), in the columns of the host loop's file (ps2_runtime.cpp)
// so tools/pacing_summary.py and image_cadence.py read it. The image is not hashed (a GPU readback per frame): a field
// counts as a new image when the game sent drawing data (>= 4 KB of GIF) since the previous one.
bool ps2xHostVsync(std::chrono::steady_clock::time_point &lastVblank, std::chrono::nanoseconds &period) noexcept; // Kernel/host_vsync.cpp

void GSPcsx2Backend::WriteFrameTime(std::chrono::steady_clock::time_point presentStart)
{
    static std::FILE *file = []() -> std::FILE *
    {
        const char *path = std::getenv("PS2X_FRAME_TIMES");
        std::FILE *f = (path && *path) ? std::fopen(path, "w") : nullptr;
        if (f)
            std::fputs("seconds,field,source_sequence,render_revision,new_source,interval_ms,submit_ms,swap_ms,shared,hash_valid,image_hash,image_changed,start_phase_ms,end_phase_ms\n", f);
        return f;
    }();
    if (!file)
        return;
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - g_processStart).count();
    const double interval = m_lastPresent.time_since_epoch().count() ? std::chrono::duration<double, std::milli>(now - m_lastPresent).count() : 0.0;
    const double present = std::chrono::duration<double, std::milli>(now - presentStart).count();
    const uint64_t drawn = m_gifBytes - m_gifBytesAtPresent;
    // Where the present started and ended within the monitor's refresh (ms after its last vblank; -1 = unknown).
    double startPhase = -1.0;
    double endPhase = -1.0;
    std::chrono::steady_clock::time_point lastVblank;
    std::chrono::nanoseconds period{};
    if (ps2xHostVsync(lastVblank, period) && period.count() > 0)
    {
        auto phase = [&](std::chrono::steady_clock::time_point t)
        {
            const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(t - lastVblank).count() % period.count();
            return static_cast<double>(ns < 0 ? ns + period.count() : ns) / 1e6;
        };
        startPhase = phase(presentStart);
        endPhase = phase(now);
    }
    std::fprintf(file, "%.6f,%llu,%llu,0,-1,%.4f,%.4f,0,0,1,%llu,%d,%.3f,%.3f\n", seconds, static_cast<unsigned long long>(m_fields + 1u),
                 static_cast<unsigned long long>(m_fields + 1u), interval, present, static_cast<unsigned long long>(drawn),
                 drawn >= 4096u ? 1 : 0, startPhase, endPhase);
    m_lastPresent = now;
    m_gifBytesAtPresent = m_gifBytes;
}

bool GSPcsx2Backend::Requested()
{
    static const bool requested = []
    {
        const char *value = std::getenv("PS2X_GS_RENDERER");
        std::string name = (value && *value) ? value : "pcsx2";
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (name != "pcsx2")
            return false;
#if defined(__ANDROID__)
        g_api = pcsx2gs_get_api(PCSX2GS_API_VERSION);
        g_setAspect = pcsx2gs_set_aspect;
        g_setFrameskip = pcsx2gs_set_frameskip;
        g_setSkipPresent = pcsx2gs_set_skip_present;
        g_setActiveFps60 = pcsx2gs_set_active_fps60;
        g_lastVsyncSkipped = pcsx2gs_last_vsync_skipped;
        g_getIdleSkipStats = pcsx2gs_get_idle_skip_stats;
        g_getPretransformInfo = pcsx2gs_get_pretransform_info;
        g_setUltraPotato = pcsx2gs_set_ultra_potato;
        g_updateWindow = pcsx2gs_update_window;
        g_flushShaderCache = pcsx2gs_flush_shader_cache;
        g_setOption = pcsx2gs_set_option;
        g_nativeDraw = pcsx2gs_native_draw;
        g_nativeDrawEnd = pcsx2gs_native_draw_end;
        g_nativeReport = pcsx2gs_native_report;
        g_nativeOn = pcsx2gs_native_on;
        g_nativeEvidence = pcsx2gs_native_evidence;
        g_nativePictures = pcsx2gs_native_pictures;
        if (!g_api)
        {
            void *module = dlopen("libpcsx2gs.so", RTLD_NOW | RTLD_GLOBAL);
            if (module)
            {
                const auto getApi = reinterpret_cast<Pcsx2GsGetApiFn>(dlsym(module, "pcsx2gs_get_api"));
                if (getApi)
                    g_api = getApi(PCSX2GS_API_VERSION);
                const auto setAspect = reinterpret_cast<void(*)(uint32_t)>(dlsym(module, "pcsx2gs_set_aspect"));
                if (setAspect)
                    g_setAspect = setAspect;
                const auto updateWindow = reinterpret_cast<void(*)(void*, uint32_t, uint32_t)>(dlsym(module, "pcsx2gs_update_window"));
                if (updateWindow)
                    g_updateWindow = updateWindow;
                const auto setFrameskip = reinterpret_cast<void(*)(int32_t)>(dlsym(module, "pcsx2gs_set_frameskip"));
                if (setFrameskip)
                    g_setFrameskip = setFrameskip;
                const auto setSkipPresent = reinterpret_cast<void(*)(int32_t)>(dlsym(module, "pcsx2gs_set_skip_present"));
                if (setSkipPresent)
                    g_setSkipPresent = setSkipPresent;
                if (const auto setActiveFps60 = reinterpret_cast<void(*)(int32_t)>(dlsym(module, "pcsx2gs_set_active_fps60")))
                    g_setActiveFps60 = setActiveFps60;
                if (const auto lastVsyncSkipped = reinterpret_cast<int32_t(*)(void)>(dlsym(module, "pcsx2gs_last_vsync_skipped")))
                    g_lastVsyncSkipped = lastVsyncSkipped;
                if (const auto getIdleSkipStats = reinterpret_cast<void(*)(uint64_t *, uint64_t *, uint64_t *, uint64_t *, uint64_t *)>(dlsym(module, "pcsx2gs_get_idle_skip_stats")))
                    g_getIdleSkipStats = getIdleSkipStats;
                if (const auto getPt = reinterpret_cast<uint32_t(*)(char *, uint32_t)>(dlsym(module, "pcsx2gs_get_pretransform_info")))
                    g_getPretransformInfo = getPt;
                const auto setUltraPotato = reinterpret_cast<void(*)(int32_t)>(dlsym(module, "pcsx2gs_set_ultra_potato"));
                if (setUltraPotato)
                    g_setUltraPotato = setUltraPotato;
                const auto flushCache = reinterpret_cast<void(*)(int)>(dlsym(module, "pcsx2gs_flush_shader_cache"));
                if (flushCache)
                    g_flushShaderCache = flushCache;
                if (const auto setOption = reinterpret_cast<void(*)(const char *, const char *)>(dlsym(module, "pcsx2gs_set_option")))
                    g_setOption = setOption;
                if (const auto nativeDraw = reinterpret_cast<void(*)(const Pcsx2GsNativeDraw *)>(dlsym(module, "pcsx2gs_native_draw")))
                    g_nativeDraw = nativeDraw;
                if (const auto nativeDrawEnd = reinterpret_cast<void(*)()>(dlsym(module, "pcsx2gs_native_draw_end")))
                    g_nativeDrawEnd = nativeDrawEnd;
                if (const auto nativeReport = reinterpret_cast<uint32_t(*)(char *, uint32_t)>(dlsym(module, "pcsx2gs_native_report")))
                    g_nativeReport = nativeReport;
                if (const auto nativeOn = reinterpret_cast<uint32_t(*)()>(dlsym(module, "pcsx2gs_native_on")))
                    g_nativeOn = nativeOn;
                if (const auto nativeEvidence = reinterpret_cast<uint32_t(*)(const char *)>(dlsym(module, "pcsx2gs_native_evidence")))
                    g_nativeEvidence = nativeEvidence;
                if (const auto nativePictures = reinterpret_cast<uint32_t(*)(const char *)>(dlsym(module, "pcsx2gs_native_pictures")))
                    g_nativePictures = nativePictures;
            }
        }
        // Always bind Deep Profiler exports (libpcsx2gs is linked directly on Android, so !g_api is skipped).
        {
            void *symMod = dlopen("libpcsx2gs.so", RTLD_NOLOAD | RTLD_LAZY);
            if (!symMod)
                symMod = RTLD_DEFAULT;
            if (!g_profSetEnabled)
                g_profSetEnabled = reinterpret_cast<void(*)(int32_t, uint32_t)>(dlsym(symMod, "pcsx2gs_profiler_set_enabled"));
            if (!g_profReset)
                g_profReset = reinterpret_cast<void(*)()>(dlsym(symMod, "pcsx2gs_profiler_reset"));
            if (!g_profSnapshot)
                g_profSnapshot = reinterpret_cast<uint32_t(*)(char *, uint32_t)>(dlsym(symMod, "pcsx2gs_profiler_snapshot"));
            if (!g_profFrameDelta)
                g_profFrameDelta = reinterpret_cast<void(*)(float *, uint32_t *, uint32_t *, uint32_t *, uint32_t *, uint32_t *, uint32_t *, uint32_t *, float *)>(dlsym(symMod, "pcsx2gs_profiler_frame_delta"));
            if (!g_profSnapshot)
                g_profSnapshot = reinterpret_cast<uint32_t(*)(char *, uint32_t)>(dlsym(RTLD_DEFAULT, "pcsx2gs_profiler_snapshot"));
            if (!g_profSetEnabled)
                g_profSetEnabled = reinterpret_cast<void(*)(int32_t, uint32_t)>(dlsym(RTLD_DEFAULT, "pcsx2gs_profiler_set_enabled"));
            if (!g_profReset)
                g_profReset = reinterpret_cast<void(*)()>(dlsym(RTLD_DEFAULT, "pcsx2gs_profiler_reset"));
            if (!g_profFrameDelta)
                g_profFrameDelta = reinterpret_cast<void(*)(float *, uint32_t *, uint32_t *, uint32_t *, uint32_t *, uint32_t *, uint32_t *, uint32_t *, float *)>(dlsym(RTLD_DEFAULT, "pcsx2gs_profiler_frame_delta"));
            godhand::deepprof::setGsSnapshotProvider(g_profSnapshot);
            godhand::deepprof::setGsControlProvider(g_profSetEnabled, g_profReset);
            __android_log_print(ANDROID_LOG_INFO, "GodHandNative", "[gs] profiler hooks bound: snap=%p ctrl=%p delta=%p",
                                reinterpret_cast<void*>(g_profSnapshot),
                                reinterpret_cast<void*>(g_profSetEnabled),
                                reinterpret_cast<void*>(g_profFrameDelta));
        }
        if (g_api)
        {
            if (!g_updateWindow && g_api->update_window)
                g_updateWindow = g_api->update_window;
            if (g_setFrameskip)
                g_setFrameskip(g_frameskipMode.load(std::memory_order_relaxed));
            if (g_setActiveFps60)
                g_setActiveFps60(g_activeFps60.load(std::memory_order_relaxed));
            if (g_setUltraPotato)
                g_setUltraPotato(g_ultraPotatoMode.load(std::memory_order_relaxed));
            __android_log_print(ANDROID_LOG_INFO, "GodHandNative", "[gs] renderer: PCSX2 GS bound successfully on Android!");
            return true;
        }
        __android_log_print(ANDROID_LOG_ERROR, "GodHandNative", "[gs] failed to bind pcsx2gs on Android!");
        return false;
#elif defined(_WIN32)
        const std::filesystem::path dll = exeDirectory() / "pcsx2gs.dll";
        HMODULE module = LoadLibraryW(dll.c_str());
        if (!module)
        {
            std::fprintf(stderr, "[gs] PS2X_GS_RENDERER=pcsx2 but %s did not load (error %lu); using the built-in GS\n",
                         dll.string().c_str(), GetLastError());
            return false;
        }
        const auto getApi = reinterpret_cast<Pcsx2GsGetApiFn>(GetProcAddress(module, "pcsx2gs_get_api"));
        g_api = getApi ? getApi(PCSX2GS_API_VERSION) : nullptr;
        g_setAspect = reinterpret_cast<void(__cdecl *)(uint32_t)>(GetProcAddress(module, "pcsx2gs_set_aspect"));
        g_setOption = reinterpret_cast<void(__cdecl *)(const char *, const char *)>(GetProcAddress(module, "pcsx2gs_set_option"));
        g_nativeDraw = reinterpret_cast<void(__cdecl *)(const Pcsx2GsNativeDraw *)>(GetProcAddress(module, "pcsx2gs_native_draw"));
        g_nativeDrawEnd = reinterpret_cast<void(__cdecl *)()>(GetProcAddress(module, "pcsx2gs_native_draw_end"));
        g_nativeReport = reinterpret_cast<uint32_t(__cdecl *)(char *, uint32_t)>(GetProcAddress(module, "pcsx2gs_native_report"));
        g_nativeOn = reinterpret_cast<uint32_t(__cdecl *)()>(GetProcAddress(module, "pcsx2gs_native_on"));
        g_nativeEvidence = reinterpret_cast<uint32_t(__cdecl *)(const char *)>(GetProcAddress(module, "pcsx2gs_native_evidence"));
        g_nativePictures = reinterpret_cast<uint32_t(__cdecl *)(const char *)>(GetProcAddress(module, "pcsx2gs_native_pictures"));
        if (!g_api)
        {
            std::fprintf(stderr, "[gs] pcsx2gs.dll has no matching pcsx2gs_get_api (version %u); using the built-in GS\n",
                         PCSX2GS_API_VERSION);
            return false;
        }
        std::fprintf(stderr, "[gs] renderer: PCSX2 GS (pcsx2gs.dll)\n");
        return true;
#else
        return false;
#endif
    }();
    return requested;
}

extern "C" void GSPcsx2Backend_DetachHostWindow()
{
#if defined(__ANDROID__)
    g_surfaceValid.store(false, std::memory_order_release);
    g_perfResetAfterPause.store(true, std::memory_order_release);
    g_pendingShaderFlush.store(true, std::memory_order_release);
    __android_log_print(ANDROID_LOG_INFO, "GodHandNative", "GSPcsx2Backend::DetachHostWindow: surface marked invalid (backgrounded)");
#endif
}

void GSPcsx2Backend::AttachHostWindow(void *parentHwnd)
{
    if (!Requested() || !parentHwnd)
        return;
#if defined(__ANDROID__)
    ANativeWindow* win = static_cast<ANativeWindow*>(parentHwnd);
    int32_t width = ANativeWindow_getWidth(win);
    int32_t height = ANativeWindow_getHeight(win);
    if (width <= 0) width = 2372;
    if (height <= 0) height = 1080;
    {
        std::lock_guard<std::mutex> lock(g_windowMutex);
        if (win != g_heldHostWindow) {
            ANativeWindow_acquire(win);
            if (g_heldHostWindow) {
                ANativeWindow_release(g_heldHostWindow);
            }
            g_heldHostWindow = win;
        }
        g_parent = static_cast<HWND>(parentHwnd);
        g_child = static_cast<HWND>(parentHwnd);
        g_currentWindow.store(parentHwnd, std::memory_order_release);
    }
    g_clientWidth.store(static_cast<uint32_t>(width));
    g_clientHeight.store(static_cast<uint32_t>(height));
    g_windowChanged.store(true, std::memory_order_release);
    g_surfaceValid.store(true, std::memory_order_release);
    __android_log_print(ANDROID_LOG_INFO, "GodHandNative", "GSPcsx2Backend::AttachHostWindow: win=%p (%dx%d), windowChanged flagged", parentHwnd, width, height);
#elif defined(_WIN32)
    if (g_child)
        return;
    g_parent = static_cast<HWND>(parentHwnd);
    // The game window must not paint over its child (GLFW already sets WS_CLIPCHILDREN; made sure here).
    SetWindowLongPtrW(g_parent, GWL_STYLE, GetWindowLongPtrW(g_parent, GWL_STYLE) | WS_CLIPCHILDREN);
    WNDCLASSW wc{};
    wc.lpfnWndProc = ChildProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"ps2x_pcsx2_gs";
    RegisterClassW(&wc);
    RECT rect{};
    GetClientRect(g_parent, &rect);
    const uint32_t width = static_cast<uint32_t>(std::max<LONG>(1, rect.right - rect.left));
    const uint32_t height = static_cast<uint32_t>(std::max<LONG>(1, rect.bottom - rect.top));
    g_child = CreateWindowExW(WS_EX_NOPARENTNOTIFY, wc.lpszClassName, L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, 0, 0,
                              static_cast<int>(width), static_cast<int>(height), g_parent, nullptr, wc.hInstance, nullptr);
    if (!g_child)
    {
        std::fprintf(stderr, "[gs] PCSX2 GS: child window creation failed (error %lu)\n", GetLastError());
        return;
    }
    g_clientWidth.store(width);
    g_clientHeight.store(height);
#endif
}

void GSPcsx2Backend::HostTick()
{
#if defined(_WIN32)
    if (!g_child)
        return;
    RECT rect{};
    GetClientRect(g_parent, &rect);
    const uint32_t width = static_cast<uint32_t>(std::max<LONG>(1, rect.right - rect.left));
    const uint32_t height = static_cast<uint32_t>(std::max<LONG>(1, rect.bottom - rect.top));
    if (width == g_clientWidth.load(std::memory_order_relaxed) && height == g_clientHeight.load(std::memory_order_relaxed))
        return;
    SetWindowPos(g_child, nullptr, 0, 0, static_cast<int>(width), static_cast<int>(height), SWP_NOZORDER | SWP_NOACTIVATE);
    g_clientWidth.store(width, std::memory_order_relaxed);
    g_clientHeight.store(height, std::memory_order_relaxed);
#endif
}

bool GSPcsx2Backend::Active()
{
    return g_child != nullptr;
}

void GSPcsx2Backend::SetOsd(const char *top, uint32_t topRgba, float topAlpha, const char *bottom)
{
    if (g_api && g_child)
        g_api->set_osd(top, topRgba, topAlpha, bottom);
}

bool GSPcsx2Backend::SetOption(const char *key, const char *value)
{
    if (g_setOption && ps2x::gs::frame::liveOption(key, value))
        return true;
    ps2x::gs::frame::option(key, value);
    if (!g_setOption)
        return false;
    g_setOption(key, value);
    return true;
}

void GSPcsx2Backend::SetScale(float scale)
{
    if (scale < 0.25f)
        return;
    if (g_setOption && ps2x::gs::frame::liveOption("scale", std::to_string(scale).c_str()))
        return;
    g_pendingScale.store(scale, std::memory_order_relaxed);
}

void GSPcsx2Backend::SetMenu(void *draw, void *user)
{
    if (g_api)
        g_api->set_menu(reinterpret_cast<Pcsx2GsMenuFn>(draw), user);
}

void GSPcsx2Backend::SetMenuInput(const void *input)
{
    if (g_api && input)
        g_api->menu_input(static_cast<const Pcsx2GsMenuInput *>(input));
}

uint64_t GSPcsx2Backend::Presents()
{
    return g_presents.load(std::memory_order_relaxed);
}

namespace
{
    bool g_hostUiVisible = false;
}

void GSPcsx2Backend::SetHostUiVisible(bool visible)
{
#if defined(_WIN32)
    if (!g_child || g_hostUiVisible == visible)
        return;
    g_hostUiVisible = visible;
    ShowWindow(g_child, visible ? SW_HIDE : SW_SHOWNA);
#endif
}

bool GSPcsx2Backend::HostUiVisible()
{
    return g_hostUiVisible;
}

GSPcsx2Backend::GSPcsx2Backend() = default;

GSPcsx2Backend::~GSPcsx2Backend()
{
    if (m_open && g_api)
        g_api->close();
#if defined(__ANDROID__)
    {
        std::lock_guard<std::mutex> lock(g_windowMutex);
        if (g_activeApiWindow) {
            ANativeWindow_release(g_activeApiWindow);
            g_activeApiWindow = nullptr;
        }
        if (g_heldHostWindow) {
            ANativeWindow_release(g_heldHostWindow);
            g_heldHostWindow = nullptr;
        }
    }
#endif
}

// Opened on the GS thread at its first command, not from Initialize: the main thread (which owns the window and
// pumps its messages) is then free while DXGI creates the swap chain.
bool GSPcsx2Backend::EnsureOpen()
{
    if (m_open)
        return true;
    if (m_failed || !g_api || !g_child)
        return false;
#if defined(__ANDROID__)
    ANativeWindow* openWin = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_windowMutex);
        if (!g_surfaceValid.load(std::memory_order_acquire) || !g_heldHostWindow)
            return false;
        openWin = g_heldHostWindow;
        ANativeWindow_acquire(openWin);
    }
#endif
    const std::filesystem::path dir = exeDirectory();
    const std::string resources = utf8(dir / "resources");
    const std::filesystem::path cacheDir = dir / "shadercache_pcsx2";
    std::error_code ec;
    std::filesystem::create_directories(cacheDir, ec);
    const std::string cache = utf8(cacheDir);
    m_width = g_clientWidth.load();
    m_height = g_clientHeight.load();
    Pcsx2GsOpenParams params{};
#if defined(__ANDROID__)
    params.hwnd = static_cast<void*>(openWin);
#else
    params.hwnd = g_child;
#endif
    params.width = m_width;
    params.height = m_height;
    const char *scaleEnv = std::getenv("PS2X_GS_SCALE");
    params.scale = scaleEnv ? std::clamp(static_cast<float>(std::atof(scaleEnv)), 0.25f, 8.0f) : 1.0f;
    params.resources = resources.c_str();
    params.cache = cache.c_str();
    params.vsync = static_cast<uint32_t>(std::clamp(envInt("PS2X_PCSX2_VSYNC", 2), 0, 2)); // mailbox: no tearing, no wait
    params.stretch = static_cast<uint32_t>(std::clamp(envInt("PS2X_PCSX2_STRETCH", 2), 0, 2));
    // Image options (pcsx2gs_api.h): PS2X_PCSX2_<KEY> -> key=value.
    static constexpr struct
    {
        const char *variable;
        const char *key;
        const char *fallback;
    } kOptions[] = {
        {"PS2X_PCSX2_FXAA", "fxaa", nullptr},
        {"PS2X_PCSX2_TEXTURE_FILTERING", "texture_filtering", nullptr},
        {"PS2X_PCSX2_TRILINEAR", "trilinear", nullptr},
        {"PS2X_PCSX2_ANISOTROPY", "anisotropy", nullptr},
        {"PS2X_PCSX2_CAS", "cas", nullptr},
        {"PS2X_PCSX2_CAS_SHARPNESS", "cas_sharpness", nullptr},
        {"PS2X_PCSX2_SHADEBOOST", "shadeboost", nullptr},
        {"PS2X_PCSX2_BRIGHTNESS", "brightness", nullptr},
        {"PS2X_PCSX2_CONTRAST", "contrast", nullptr},
        {"PS2X_PCSX2_SATURATION", "saturation", nullptr},
        {"PS2X_PCSX2_GAMMA", "gamma", nullptr},
        {"PS2X_PCSX2_TV_SHADER", "tv_shader", nullptr},
        {"PS2X_PCSX2_PRESENT_FILTER", "present_filter", nullptr},
        {"PS2X_PCSX2_DITHERING", "dithering", nullptr},
        {"PS2X_PCSX2_BLENDING", "blending", nullptr},
        {"PS2X_PCSX2_TEXTURE_PRECACHE", "texture_precache", nullptr},
    };
    std::string options;
    for (const auto &option : kOptions)
    {
        const char *value = std::getenv(option.variable);
        if (!value || !*value)
            value = option.fallback;
        if (value)
            options += std::string(option.key) + "=" + value + ";";
    }
    // HD textures (PS2X_PCSX2_TEXTURES=0 turns them off): PCSX2's replacement packs, from PS2X_PCSX2_TEXTURE_DIR (the
    // folder holding replacements/) or textures/SLUS-21209 next to urban.exe or up to three folders above it (the
    // repository's textures/ when urban.exe runs from build/port/bin, as with game/).
    if (envInt("PS2X_PCSX2_TEXTURES", 1) != 0)
    {
        const char *textureDir = std::getenv("PS2X_PCSX2_TEXTURE_DIR");
        if (textureDir && *textureDir)
        {
            options += "texture_dir=" + std::string(textureDir) + ";";
        }
        else
        {
            std::filesystem::path folder = dir / "textures" / "SLUS-21503";
            std::filesystem::path base = dir;
            for (int up = 0; up < 4; ++up, base = base.parent_path())
            {
                if (std::filesystem::is_directory(base / "textures" / "SLUS-21503" / "replacements", ec))
                {
                    folder = base / "textures" / "SLUS-21503";
                    break;
                }
            }
            if (std::filesystem::is_directory(folder / "replacements", ec))
                options += "texture_dir=" + utf8(folder) + ";";
            else if (folder.filename() == "replacements" && std::filesystem::is_directory(folder, ec))
                options += "texture_dir=" + utf8(folder.parent_path()) + ";";
            else if (std::filesystem::is_directory(folder, ec))
                options += "texture_dir=" + utf8(folder) + ";";
        }
    }
    params.options = options.c_str();
    ps2x::gs::frame::option("scale", std::to_string(params.scale).c_str());
    for (size_t at = 0; at < options.size();)
    {
        const size_t end = options.find(';', at), eq = options.find('=', at);
        if (end == std::string::npos)
            break;
        if (eq != std::string::npos && eq < end)
            ps2x::gs::frame::option(options.substr(at, eq - at).c_str(), options.substr(eq + 1, end - eq - 1).c_str());
        at = end + 1;
    }
    ps2x::gs::frame::option("settled", "1");
#if defined(__ANDROID__)
    __android_log_print(ANDROID_LOG_INFO, "GodHandNative", "EnsureOpen: calling g_api->open (hwnd=%p, %ux%u, scale=%.1f, res=%s)...",
                        params.hwnd, params.width, params.height, params.scale, params.resources ? params.resources : "");
#endif
    m_open = g_api->open(&params) != 0;
    m_failed = !m_open;
#if defined(__ANDROID__)
    {
        std::lock_guard<std::mutex> lock(g_windowMutex);
        if (m_open) {
            if (g_activeApiWindow && g_activeApiWindow != openWin) {
                ANativeWindow_release(g_activeApiWindow);
            }
            if (g_activeApiWindow == openWin) {
                ANativeWindow_release(openWin);
            } else {
                g_activeApiWindow = openWin;
            }
        } else {
            ANativeWindow_release(openWin);
        }
    }
    __android_log_print(ANDROID_LOG_INFO, "GodHandNative", "EnsureOpen: open result m_open=%d", (int)m_open);
#endif
    if (m_open && !m_pendingVram.empty())
    {
        g_api->load_vram(m_pendingVram.data(), static_cast<uint32_t>(m_pendingVram.size()));
        m_pendingVram.clear();
    }
    if (m_failed)
    {
#if defined(__ANDROID__)
        __android_log_print(ANDROID_LOG_ERROR, "GodHandNative", "[gs] PCSX2 GS failed to open; nothing will be drawn");
#endif
        std::fprintf(stderr, "[gs] PCSX2 GS failed to open; nothing will be drawn\n");
    }
    return m_open;
}

// GS::init and save-state loads: the GS local memory as the state has it. Kept until the GS is open.
void GSPcsx2Backend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    if (!vram || vramSize == 0u)
        return;
    m_pendingVram.assign(vram, vram + vramSize);
    m_vramSize = vramSize;
    m_downloadLeft = 0u;
    if (m_open)
    {
        g_api->load_vram(m_pendingVram.data(), static_cast<uint32_t>(m_pendingVram.size()));
        m_pendingVram.clear();
    }
}

void GSPcsx2Backend::Reset()
{
    m_downloadLeft = 0u;
    if (m_open)
        g_api->reset();
}

void GSPcsx2Backend::GsReset()
{
    Reset();
}

static_assert(sizeof(NativeDrawVertex) == sizeof(Pcsx2GsNativeVertex) && offsetof(NativeDrawVertex, z) == offsetof(Pcsx2GsNativeVertex, z) &&
                  offsetof(NativeDrawVertex, fog) == offsetof(Pcsx2GsNativeVertex, fog),
              "native draw vertex layout");
static_assert(sizeof(NativeScreenOp) == sizeof(Pcsx2GsScreenOp) && offsetof(NativeScreenOp, table) == offsetof(Pcsx2GsScreenOp, table) &&
                  kScreenFill == PCSX2GS_SCREEN_FILL && kScreenMovie == PCSX2GS_SCREEN_MOVIE && kScreenFanWords == PCSX2GS_SCREEN_FAN_WORDS && kScreenFillAt == PCSX2GS_SCREEN_FILL_AT && kNativeDrawScreen == PCSX2GS_SCREEN_PROGRAM,
              "screen effect layout");

void GSPcsx2Backend::NativeDrawBegin(const NativeDraw &draw)
{
    if (!g_nativeDraw || !EnsureOpen())
        return;
    Pcsx2GsNativeDraw d{};
    d.program = draw.program;
    d.kick_pc = draw.kickPc;
    d.count = draw.count;
    d.has_prim = draw.hasPrim ? 1u : 0u;
    d.prim = draw.prim;
    d.vertices = reinterpret_cast<const Pcsx2GsNativeVertex *>(draw.vertices);
    d.tag[0] = draw.tag[0];
    d.tag[1] = draw.tag[1];
    d.packet_omitted = draw.packetOmitted ? 1u : 0u;
    g_nativeDraw(&d);
}

void GSPcsx2Backend::NativeDrawEnd()
{
    if (g_nativeDrawEnd && EnsureOpen())
        g_nativeDrawEnd();
}

bool gsPcsx2NativeOn() { return g_nativeOnNow.load(std::memory_order_relaxed); }
uint32_t gsPcsx2NativeReport(char *dst, uint32_t size) { return g_nativeReport ? g_nativeReport(dst, size) : 0u; }
uint32_t gsPcsx2NativeEvidence(const char *base) { return g_nativeEvidence ? g_nativeEvidence(base) : 0u; }
uint32_t gsPcsx2NativePictures(const char *base) { return g_nativePictures ? g_nativePictures(base) : 0u; }

void GSPcsx2Backend::BeginTransfer(const GSTransferCommand &command)
{
    if (command.direction != 1u)
    {
        m_downloadLeft = 0u;
        return;
    }
    m_download = command;
    const uint64_t bits = static_cast<uint64_t>(command.trxreg.rrw) * command.trxreg.rrh * transferBits(command.bitbltbuf.spsm);
    m_downloadLeft = static_cast<uint32_t>(std::min<uint64_t>((bits + 7u) / 8u, 4u * 1024u * 1024u));
}

uint32_t GSPcsx2Backend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    const uint32_t count = std::min(maxBytes, m_downloadLeft);
    if (count == 0u || !EnsureOpen())
        return 0u;

    const uint32_t qwc = (count + 15u) / 16u;
    if (dst && qwc * 16u <= maxBytes)
        g_api->read_fifo(dst, qwc);
    else
    {
        static thread_local std::vector<uint8_t> scratch;
        scratch.assign(static_cast<size_t>(qwc) * 16u, 0u);
        g_api->read_fifo(scratch.data(), qwc);
        if (dst)
            std::memcpy(dst, scratch.data(), count);
    }
    m_downloadLeft -= count;
    return count;
}

// Save states: the GS local memory with the render targets written back (the GS is opened lazily, so before its
// first command the memory is still the one Initialize got).
void GSPcsx2Backend::SnapshotVram(std::vector<uint8_t> &out) const
{
    if (!m_open)
    {
        out = m_pendingVram;
        return;
    }
    out.assign(m_vramSize, 0u);
    out.resize(g_api->save_vram(out.data(), static_cast<uint32_t>(out.size())));
}

bool GSPcsx2Backend::ReadTransfer(const GSTransferCommand &command, std::vector<uint8_t> &out)
{
    if (!EnsureOpen())
        return false;

    const GSBitBltBuf &b = command.bitbltbuf;
    const GSTrxPos &p = command.trxpos;
    const uint64_t bitbltbuf = static_cast<uint64_t>(b.sbp & 0x3FFFu) | (static_cast<uint64_t>(b.sbw & 0x3Fu) << 16) |
                               (static_cast<uint64_t>(b.spsm & 0x3Fu) << 24) | (static_cast<uint64_t>(b.dbp & 0x3FFFu) << 32) |
                               (static_cast<uint64_t>(b.dbw & 0x3Fu) << 48) | (static_cast<uint64_t>(b.dpsm & 0x3Fu) << 56);
    const uint64_t trxpos = static_cast<uint64_t>(p.ssax & 0x7FFu) | (static_cast<uint64_t>(p.ssay & 0x7FFu) << 16) |
                            (static_cast<uint64_t>(p.dsax & 0x7FFu) << 32) | (static_cast<uint64_t>(p.dsay & 0x7FFu) << 48) |
                            (static_cast<uint64_t>(p.dir & 3u) << 59);
    const uint64_t trxreg = static_cast<uint64_t>(command.trxreg.rrw & 0xFFFu) | (static_cast<uint64_t>(command.trxreg.rrh & 0xFFFu) << 32);
    const uint64_t bits = static_cast<uint64_t>(command.trxreg.rrw) * command.trxreg.rrh * transferBits(b.spsm);
    out.assign(static_cast<size_t>((bits + 7u) / 8u), 0u);
    if (out.empty())
        return true;
    out.resize(g_api->read_local(out.data(), static_cast<uint32_t>(out.size()), bitbltbuf, trxpos, trxreg));
    return true;
}

GSTransferSnapshot GSPcsx2Backend::GetTransferSnapshot() const
{
    GSTransferSnapshot snapshot;
    snapshot.direction = m_downloadLeft ? 1u : 3u;
    snapshot.localToHostPendingBytes = m_downloadLeft;
    return snapshot;
}

void GSPcsx2Backend::RawGif(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes >= 16u && EnsureOpen())
    {
        g_api->gif(data, sizeBytes / 16u);
        m_gifBytes += sizeBytes;
        if (gifDump().active)
            gifDumpRecord('G', data, sizeBytes & ~15u);

        if (s_oneTapDump.framesLeft > 0)
        {
            if (s_oneTapDump.gsFile)
            {
                const uint8_t id = 0;
                const uint8_t path_idx = 1;
                const uint32_t sz = sizeBytes;
                std::fwrite(&id, 1, 1, s_oneTapDump.gsFile);
                std::fwrite(&path_idx, 1, 1, s_oneTapDump.gsFile);
                std::fwrite(&sz, 4, 1, s_oneTapDump.gsFile);
                std::fwrite(data, 1, sizeBytes, s_oneTapDump.gsFile);
            }
            if (s_oneTapDump.dumpFile)
            {
                const uint8_t type = 'G';
                const uint32_t sz = sizeBytes;
                std::fwrite(&type, 1, 1, s_oneTapDump.dumpFile);
                std::fwrite(&sz, 4, 1, s_oneTapDump.dumpFile);
                std::fwrite(data, 1, sizeBytes, s_oneTapDump.dumpFile);
            }
        }
    }
}

void GSPcsx2Backend::VSync(const GSVSyncRegs &regs)
{
    if (!EnsureOpen())
        return;

#if defined(__ANDROID__)
    if (g_pendingShaderFlush.exchange(false, std::memory_order_acq_rel))
    {
        const bool waitDisk = g_pendingShaderFlushWait.exchange(false, std::memory_order_acq_rel);
        if (g_flushShaderCache)
            g_flushShaderCache(waitDisk ? 1 : 0);
        {
            std::lock_guard<std::mutex> lock(g_shaderFlushMutex);
            ++g_shaderFlushDoneSeq;
        }
        g_shaderFlushCv.notify_all();
    }

    if (!g_surfaceValid.load(std::memory_order_acquire) || g_perfEmulationPaused.load(std::memory_order_acquire))
    {
        // Surface is detached or activity is paused in background; sleep and skip presenting
        g_perfResetAfterPause.store(true, std::memory_order_release);
        std::this_thread::sleep_for(std::chrono::milliseconds(g_perfEmulationPaused.load(std::memory_order_relaxed) ? 50 : 16));
        return;
    }

    if (g_windowChanged.exchange(false, std::memory_order_acq_rel))
    {
        ANativeWindow* newHwnd = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_windowMutex);
            if (g_surfaceValid.load(std::memory_order_acquire) && g_heldHostWindow)
            {
                newHwnd = g_heldHostWindow;
                ANativeWindow_acquire(newHwnd);
            }
        }
        const uint32_t curWidth = g_clientWidth.load(std::memory_order_relaxed);
        const uint32_t curHeight = g_clientHeight.load(std::memory_order_relaxed);
        if (newHwnd)
        {
            __android_log_print(ANDROID_LOG_INFO, "GodHandNative", "GSPcsx2Backend::VSync: Updating PCSX2 GS window to %p (%ux%u)...", newHwnd, curWidth, curHeight);
            if (g_updateWindow)
            {
                g_updateWindow(static_cast<void*>(newHwnd), curWidth, curHeight);
            }
            else if (g_api && g_api->update_window)
            {
                g_api->update_window(static_cast<void*>(newHwnd), curWidth, curHeight);
            }
            std::lock_guard<std::mutex> lock(g_windowMutex);
            if (g_activeApiWindow && g_activeApiWindow != newHwnd)
            {
                ANativeWindow_release(g_activeApiWindow);
            }
            if (g_activeApiWindow == newHwnd)
            {
                ANativeWindow_release(newHwnd);
            }
            else
            {
                g_activeApiWindow = newHwnd;
            }
        }
    }
#endif // __ANDROID__
    const float pendingScale = g_pendingScale.exchange(0.0f, std::memory_order_acq_rel);
    if (pendingScale > 0.0f && g_api && g_api->set_scale)
    {
        g_api->set_scale(pendingScale);
    }

    const int pendingAspect = g_pendingAspect.exchange(-1, std::memory_order_acq_rel);
    if (pendingAspect >= 0 && g_setAspect)
    {
        const uint32_t mode = (pendingAspect == 1) ? 0u : (pendingAspect == 2) ? 2u : 1u;
        g_setAspect(mode);
    }
    if (g_setFrameskip)
    {
        g_setFrameskip(g_frameskipMode.load(std::memory_order_relaxed));
    }

    const uint32_t width = g_clientWidth.load(std::memory_order_relaxed);
    const uint32_t height = g_clientHeight.load(std::memory_order_relaxed);
    if (width != m_width || height != m_height)
    {
        m_width = width;
        m_height = height;
        g_api->resize(width, height);
    }

    const auto presentStart = std::chrono::steady_clock::now();
    g_api->vsync(reinterpret_cast<const Pcsx2GsPrivRegs *>(&regs));
    g_nativeOnNow.store(g_nativeOn && g_nativeOn() != 0u, std::memory_order_relaxed);
    const bool idleSkipped = (g_lastVsyncSkipped && g_lastVsyncSkipped() != 0);
    static uint64_t s_accumSkippedRawGifNs = 0u;
    static uint64_t s_accumSkippedNativeDrawNs = 0u;
    static int64_t s_prevVblankWorkNs = 0;
    if (idleSkipped)
    {
        const uint64_t rgNs = g_perfRawGifNs.exchange(0u, std::memory_order_relaxed);
        const uint64_t ndNs = g_perfNativeDrawNs.exchange(0u, std::memory_order_relaxed);
        s_accumSkippedRawGifNs += rgNs;
        s_accumSkippedNativeDrawNs += ndNs;
        const int64_t eeNs = static_cast<int64_t>(std::max(0.0f, g_perfLastEeWorkMs.load(std::memory_order_relaxed)) * 1e6f);
        s_prevVblankWorkNs = std::max(s_prevVblankWorkNs, std::max(static_cast<int64_t>(rgNs + ndNs), eeNs));
        ++m_fields;
        return;
    }
    WriteFrameTime(presentStart);
    g_presents.fetch_add(1u, std::memory_order_relaxed);

    // 1-Tap GS Dump capture handler
    if (s_oneTapDump.requested.exchange(false, std::memory_order_acq_rel))
    {
        std::time_t t = std::time(nullptr);
        std::tm tm{};
#if defined(_WIN32)
        localtime_s(&tm, &t);
#else
        localtime_r(&t, &tm);
#endif
        char timeBuf[64];
        std::strftime(timeBuf, sizeof(timeBuf), "%Y%m%d_%H%M%S", &tm);
        std::string base = s_oneTapDump.targetDir + "/godhand_dump_" + timeBuf;
        std::string gsPath = base + ".gs";
        std::string dumpPath = base + ".dump";

        s_oneTapDump.gsFile = std::fopen(gsPath.c_str(), "wb");
        s_oneTapDump.dumpFile = std::fopen(dumpPath.c_str(), "wb");

        if (s_oneTapDump.gsFile)
        {
            const uint32_t fake_crc = 0xFFFFFFFFu;
            std::fwrite(&fake_crc, 4, 1, s_oneTapDump.gsFile);
            const std::string serial = "SLUS-21503";
            const uint32_t hdr_sz = sizeof(GSDumpHeader) + static_cast<uint32_t>(serial.size());
            std::fwrite(&hdr_sz, 4, 1, s_oneTapDump.gsFile);

            std::vector<uint8_t> vram(m_vramSize, 0u);
            if (g_api && g_api->save_vram)
                vram.resize(g_api->save_vram(vram.data(), static_cast<uint32_t>(vram.size())));

            GSDumpHeader hdr{};
            hdr.state_version = 0x00010000u;
            hdr.state_size = static_cast<uint32_t>(vram.size());
            hdr.crc = 0x6FB69282u;
            hdr.serial_offset = sizeof(hdr);
            hdr.serial_size = static_cast<uint32_t>(serial.size());
            hdr.screenshot_width = 0;
            hdr.screenshot_height = 0;
            hdr.screenshot_offset = hdr.serial_offset + hdr.serial_size;
            hdr.screenshot_size = 0;

            std::fwrite(&hdr, sizeof(hdr), 1, s_oneTapDump.gsFile);
            std::fwrite(serial.data(), 1, serial.size(), s_oneTapDump.gsFile);
            std::fwrite(vram.data(), 1, vram.size(), s_oneTapDump.gsFile);
            std::fwrite(&regs, sizeof(regs), 1, s_oneTapDump.gsFile);

            if (s_oneTapDump.dumpFile)
            {
                const uint8_t type = 'M';
                const uint32_t sz = static_cast<uint32_t>(vram.size());
                std::fwrite(&type, 1, 1, s_oneTapDump.dumpFile);
                std::fwrite(&sz, 4, 1, s_oneTapDump.dumpFile);
                std::fwrite(vram.data(), 1, vram.size(), s_oneTapDump.dumpFile);
            }

            s_oneTapDump.framesLeft = 2; // Capture 2 complete frames
            s_oneTapDump.savedGsPath = gsPath;
#if defined(__ANDROID__)
            __android_log_print(ANDROID_LOG_INFO, "GodHandDump", "Started 1-tap GS dump to: %s", gsPath.c_str());
#endif
        }
    }
    else if (s_oneTapDump.framesLeft > 0)
    {
        if (s_oneTapDump.gsFile)
        {
            const uint8_t idRegs = 3;
            std::fwrite(&idRegs, 1, 1, s_oneTapDump.gsFile);
            std::fwrite(&regs, sizeof(regs), 1, s_oneTapDump.gsFile);
            const uint8_t idVsync = 1;
            const uint8_t field = (regs.csr & 0x2000u) ? 0u : 1u;
            std::fwrite(&idVsync, 1, 1, s_oneTapDump.gsFile);
            std::fwrite(&field, 1, 1, s_oneTapDump.gsFile);
        }
        if (s_oneTapDump.dumpFile)
        {
            const uint8_t type = 'V';
            const uint32_t sz = sizeof(uint64_t) + sizeof(regs);
            const uint64_t fld = (regs.csr & 0x2000u) ? 0u : 1u;
            std::fwrite(&type, 1, 1, s_oneTapDump.dumpFile);
            std::fwrite(&sz, 4, 1, s_oneTapDump.dumpFile);
            std::fwrite(&fld, sizeof(fld), 1, s_oneTapDump.dumpFile);
            std::fwrite(&regs, sizeof(regs), 1, s_oneTapDump.dumpFile);
        }

        s_oneTapDump.framesLeft--;
        if (s_oneTapDump.framesLeft == 0)
        {
            if (s_oneTapDump.gsFile)
            {
                std::fclose(s_oneTapDump.gsFile);
                s_oneTapDump.gsFile = nullptr;
            }
            if (s_oneTapDump.dumpFile)
            {
                std::fclose(s_oneTapDump.dumpFile);
                s_oneTapDump.dumpFile = nullptr;
            }
            {
                std::lock_guard<std::mutex> lk(s_oneTapDump.mutex);
                s_oneTapDump.done = true;
            }
            s_oneTapDump.cv.notify_all();
#if defined(__ANDROID__)
            __android_log_print(ANDROID_LOG_INFO, "GodHandDump", "Completed 1-tap GS dump to: %s", s_oneTapDump.savedGsPath.c_str());
#endif
        }
    }

    // Accurate, zero-overhead frametime & FPS recording at physical present boundary
    const auto presentEnd = std::chrono::steady_clock::now();
    const int64_t presentNs = std::chrono::duration_cast<std::chrono::nanoseconds>(presentEnd - presentStart).count();
    const float presentDurationMs = static_cast<float>(presentNs) * 1e-6f;
    const uint64_t rawGifNs = g_perfRawGifNs.exchange(0u, std::memory_order_relaxed) + s_accumSkippedRawGifNs;
    s_accumSkippedRawGifNs = 0u;
    const float rawGifMs = static_cast<float>(rawGifNs) * 1e-6f;
    g_perfLastRawGifMs.store(rawGifMs, std::memory_order_relaxed);
    const uint64_t nativeDrawNs = g_perfNativeDrawNs.exchange(0u, std::memory_order_relaxed) + s_accumSkippedNativeDrawNs;
    s_accumSkippedNativeDrawNs = 0u;
    const float nativeDrawMs = static_cast<float>(nativeDrawNs) * 1e-6f;
    g_perfLastNativeDrawMs.store(nativeDrawMs, std::memory_order_relaxed);
    // Smooth hysteresis ADPF work duration reporting:
    // Previously dropping floorNs from 22 ms -> 15 ms at 29.0 FPS (below the 16.67 ms target) caused
    // MediaTek DVFS to sawtooth big cores down to 400-900 MHz. Hold a steady floor slightly above
    // target and ramp up immediately on slips, relaxing slowly only after ~1.5 s locked at full speed.
    const int64_t gsWorkNs = static_cast<int64_t>(rawGifNs + nativeDrawNs) + presentNs;
    const int64_t eeWorkNs = static_cast<int64_t>(std::max(0.0f, g_perfLastEeWorkMs.load(std::memory_order_relaxed)) * 1e6f);
    const int64_t curWorkNs = std::max(gsWorkNs, eeWorkNs);
    const int64_t pairWorkNs = std::max(curWorkNs, s_prevVblankWorkNs);
    s_prevVblankWorkNs = curWorkNs;

    const bool is60Active = (g_activeFps60.load(std::memory_order_relaxed) != 0);
    const float curGameFpsForAdpf = g_statGameFps.load(std::memory_order_relaxed);
    static int64_t s_adpfFloor30Ns = int64_t{17500000};
    static int s_adpfLocked30Frames = 0;
    static int64_t s_adpfFloor60Ns = int64_t{17000000};
    static int s_adpfLocked60Frames = 0;
    int64_t reportedAdpfNs = is60Active ? curWorkNs : pairWorkNs;
    if (!is60Active) {
        if (curGameFpsForAdpf > 5.0f && curGameFpsForAdpf < 29.6f) {
            s_adpfFloor30Ns = std::min<int64_t>(int64_t{22000000}, s_adpfFloor30Ns + int64_t{1500000});
            s_adpfLocked30Frames = 0;
        } else if (curGameFpsForAdpf >= 29.8f) {
            if (++s_adpfLocked30Frames >= 45) {
                s_adpfFloor30Ns = std::max<int64_t>(int64_t{17500000}, s_adpfFloor30Ns - int64_t{500000});
                s_adpfLocked30Frames = 30;
            }
        }
        reportedAdpfNs = std::max(reportedAdpfNs, s_adpfFloor30Ns);
    } else {
        if (curGameFpsForAdpf > 5.0f && curGameFpsForAdpf < 59.0f) {
            s_adpfFloor60Ns = std::min<int64_t>(int64_t{20500000}, s_adpfFloor60Ns + int64_t{1000000});
            s_adpfLocked60Frames = 0;
        } else if (curGameFpsForAdpf >= 59.8f) {
            if (++s_adpfLocked60Frames >= 90) {
                s_adpfFloor60Ns = std::max<int64_t>(int64_t{16800000}, s_adpfFloor60Ns - int64_t{400000});
                s_adpfLocked60Frames = 60;
            }
        }
        reportedAdpfNs = std::max(reportedAdpfNs, s_adpfFloor60Ns);
    }
    if (reportedAdpfNs > 0) {
        godhand_perf_record_work_duration(reportedAdpfNs);
    }
    const bool resetAfterPause = g_perfResetAfterPause.exchange(false, std::memory_order_acq_rel);
    if (!resetAfterPause && g_perfLastPresent.time_since_epoch().count() != 0) {
        const double deltaUs = std::chrono::duration<double, std::micro>(presentEnd - g_perfLastPresent).count();
        const float deltaMs = static_cast<float>(deltaUs / 1000.0);
        // Ignore multi-minute pauses while capturing real in-game freezes (> 250 ms) in spike telemetry.
        if (deltaMs >= 0.1f && deltaMs <= 15000.0f) {
            if (deltaMs <= 250.0f) {
                const uint32_t head = g_perfRingHead.load(std::memory_order_relaxed);
                g_perfRingMs[head % K_PERF_RING_SIZE] = deltaMs;
                g_perfRingHead.store(head + 1, std::memory_order_release);
            }

            g_perfWindowPresents++;
            if (deltaMs > g_perfWindowWorstMs) {
                g_perfWindowWorstMs = deltaMs;
            }

            // Zero-overhead Spike Detector: triggers telemetry snapshot only when a true frame drop occurs
            if (g_perfSpikeLoggingEnabled.load(std::memory_order_relaxed) || godhand::deepprof::active() || deltaMs >= 100.0f) {
                // Adaptive threshold: 60 FPS mode uses >= 24.0 ms; 30 FPS mode uses >= 44.0 ms
                const float curGameFps = g_statGameFps.load(std::memory_order_relaxed);
                const float spikeThreshold = (curGameFps >= 45.0f) ? 24.0f : 44.0f;
                if (deltaMs >= spikeThreshold) {
                    godhand_perf_record_spike(GSPcsx2Backend::Presents(), deltaMs, presentDurationMs);
                }
            }
            if (godhand::deepprof::active()) {
                godhand::deepprof::FrameRecord fr{};
                fr.frameNumber = GSPcsx2Backend::Presents();
                fr.timestampNs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                           presentEnd.time_since_epoch()).count());
                fr.frametimeMs = deltaMs;
                fr.presentMs = presentDurationMs;
                fr.eeWorkMs = g_perfLastEeWorkMs.load(std::memory_order_relaxed);
                fr.eeIdleMs = g_perfLastEeIdleMs.load(std::memory_order_relaxed);
                fr.hostWaitMs = static_cast<float>(g_perfHostWaitNs.load(std::memory_order_relaxed)) * 1e-6f;
                fr.rawGifMs = rawGifMs;
                fr.nativeDrawMs = nativeDrawMs;
                fr.vu1QueueDepth = ps2_async_vif_get_queue_depth();
                fr.topGuestPc = g_perfLastActiveGuestPc.load(std::memory_order_relaxed);
                ps2_audio_get_stats(&fr.audioFillPct, &fr.audioUnderruns);
                if (g_profFrameDelta) {
                    g_profFrameDelta(&fr.gpuMs, &fr.drawCalls, &fr.prims, &fr.renderPasses,
                                     &fr.barriers, &fr.readbacks, &fr.textureUploads,
                                     &fr.shaderCompiles, &fr.shaderCompileMs);
                }
                godhand::deepprof::recordFrameEnd(fr);
            }
        }
    }
    g_perfLastPresent = presentEnd;

    if (g_perfWindowStart.time_since_epoch().count() == 0) {
        g_perfWindowStart = presentEnd;
        g_perfWindowStartGameFrames = g_perfGameFrames.load(std::memory_order_relaxed);
    } else {
        const double windowSec = std::chrono::duration<double>(presentEnd - g_perfWindowStart).count();
        if (windowSec >= 0.5) { // Refresh metrics every 0.5s with EMA smoothing
            const float rawScreenFps = (windowSec > 0.0) ? static_cast<float>(g_perfWindowPresents / windowSec) : 0.0f;
            const float avgMs = (g_perfWindowPresents > 0) ? (static_cast<float>(windowSec * 1000.0) / g_perfWindowPresents) : 16.67f;
            const uint64_t curGameFrames = g_perfGameFrames.load(std::memory_order_relaxed);
            const float rawGameFps = (windowSec > 0.0) ? static_cast<float>((curGameFrames - g_perfWindowStartGameFrames) / windowSec) : 0.0f;

            // Exponential moving average (EMA) filter (70% history + 30% sample):
            // Reset EMA when actual game target flips (live 30<->60 switch or cutscene 30 FPS)
            // so HUD speed% stays accurate (~100%) instead of lagging at 43% or 190-200%.
            static int s_lastActiveFps60 = -1;
            const int curActiveFps60 = g_activeFps60.load(std::memory_order_relaxed);
            const bool targetChanged = (s_lastActiveFps60 >= 0 && curActiveFps60 != s_lastActiveFps60);
            s_lastActiveFps60 = curActiveFps60;

            const float prevGameFps = targetChanged ? 0.0f : g_statGameFps.load(std::memory_order_relaxed);
            const float smoothGameFps = (prevGameFps > 0.0f) ? (prevGameFps * 0.7f + rawGameFps * 0.3f) : rawGameFps;

            const float prevScreenFps = g_statScreenFps.load(std::memory_order_relaxed);
            const float smoothScreenFps = (prevScreenFps > 0.0f) ? (prevScreenFps * 0.7f + rawScreenFps * 0.3f) : rawScreenFps;

            const float targetGameFps = (curActiveFps60 != 0) ? 60.0f : 30.0f;
            const float gameSpeed = (targetGameFps > 0.0f) ? ((smoothGameFps / targetGameFps) * 100.0f) : 100.0f;

            g_statScreenFps.store(smoothScreenFps, std::memory_order_relaxed);
            g_statAvgFrametimeMs.store(avgMs, std::memory_order_relaxed);
            g_statWorstFrametimeMs.store(g_perfWindowWorstMs, std::memory_order_relaxed);
            g_statGameFps.store(smoothGameFps, std::memory_order_relaxed);
            g_statGameSpeed.store(gameSpeed, std::memory_order_relaxed);

            g_perfWindowStart = presentEnd;
            g_perfWindowPresents = 0;
            g_perfWindowStartGameFrames = curGameFrames;
            g_perfWindowWorstMs = 0.0f;
        }
    }

    if (GifDump &dump = gifDump(); !dump.done)
    {
        if (dump.active)
        {
            const uint64_t field = m_fields;
            gifDumpRecord('V', &regs, sizeof(regs), &field, sizeof(field));
            if (dump.fields-- <= 1u)
            {
                dump.active = false;
                dump.done = true;
                std::fclose(dump.file);
                std::fprintf(stderr, "[gs] PS2X_GIF_DUMP written\n");
            }
        }
        else if (std::chrono::duration<double>(presentStart - g_processStart).count() >= dump.startSeconds)
        {
            std::vector<uint8_t> vram;
            SnapshotVram(vram);
            gifDumpRecord('M', vram.data(), static_cast<uint32_t>(vram.size()));
            dump.active = true;
        }
    }
    // PS2X_PCSX2_SNAPSHOT_DIR=<folder>: the GS image every PS2X_PCSX2_SNAPSHOT_EVERY fields (300) as field-<n>.bmp.
    static const char *snapshotDir = std::getenv("PS2X_PCSX2_SNAPSHOT_DIR");
    static const int snapshotEvery = std::max(1, envInt("PS2X_PCSX2_SNAPSHOT_EVERY", 300));
    ++m_fields;
    if (m_fields == 60u || m_fields % 3600u == 0u)
        std::fprintf(stderr, "[gs] PCSX2 GS: %llu fields, %.1f MB of GIF data\n", static_cast<unsigned long long>(m_fields),
                     static_cast<double>(m_gifBytes) / (1024.0 * 1024.0));
    if (snapshotDir && *snapshotDir && m_fields % static_cast<uint64_t>(snapshotEvery) == 0u)
    {
        const std::string path = (std::filesystem::path(snapshotDir) / ("field-" + std::to_string(m_fields) + ".bmp")).string();
        g_api->snapshot(path.c_str());
    }
}

void ps2x::gs::setAspect(Aspect aspect)
{
    if (g_setAspect)
        g_setAspect(aspect == Aspect::Stretch ? 2u : aspect == Aspect::R16_9 ? 1u : 0u);
}

extern "C" {

void godhand_perf_record_game_frame() {
    g_perfGameFrames.fetch_add(1u, std::memory_order_relaxed);
}

void godhand_set_target_fps_mode(int mode) {
    g_targetFpsMode.store(mode, std::memory_order_relaxed);
    const int active = (mode == 1) ? 1 : 0;
    g_activeFps60.store(active, std::memory_order_relaxed);
    if (g_setActiveFps60)
        g_setActiveFps60(active);
}

void godhand_set_active_fps60(int active) {
    const int val = active ? 1 : 0;
    g_activeFps60.store(val, std::memory_order_relaxed);
    if (g_setActiveFps60)
        g_setActiveFps60(val);
}

void godhand_perf_add_rawgif_ns(uint64_t ns) {
    g_perfRawGifNs.fetch_add(ns, std::memory_order_relaxed);
}

void godhand_perf_add_nativedraw_ns(uint64_t ns) {
    g_perfNativeDrawNs.fetch_add(ns, std::memory_order_relaxed);
}

bool godhand_perf_get_stats(float* outStats, int statsCount, float* outHistory, int historyCount) {
    if (outStats && statsCount >= 5) {
        outStats[0] = g_statScreenFps.load(std::memory_order_relaxed);
        outStats[1] = g_statAvgFrametimeMs.load(std::memory_order_relaxed);
        outStats[2] = g_statWorstFrametimeMs.load(std::memory_order_relaxed);
        outStats[3] = g_statGameFps.load(std::memory_order_relaxed);
        outStats[4] = g_statGameSpeed.load(std::memory_order_relaxed);
        if (statsCount >= 6) {
            outStats[5] = static_cast<float>(GSPcsx2Backend::Presents());
        }
    }
    if (outHistory && historyCount > 0) {
        const uint32_t head = g_perfRingHead.load(std::memory_order_acquire);
        const int count = (historyCount < static_cast<int>(K_PERF_RING_SIZE)) ? historyCount : static_cast<int>(K_PERF_RING_SIZE);
        for (int i = 0; i < count; ++i) {
            uint32_t idx = head - count + i;
            outHistory[i] = g_perfRingMs[idx % K_PERF_RING_SIZE];
        }
    }
    return true;
}

void godhand_set_frameskip_mode(int mode) {
    // UI mapping: 0 = Off, 1 = Skip 1 Frame (maps to pcsx2gs mode 2)
    const int actual_mode = (mode == 1) ? 2 : mode;
    g_frameskipMode.store(actual_mode, std::memory_order_release);
    if (g_setFrameskip) {
        g_setFrameskip(actual_mode);
    }
}

#if defined(__GNUC__) || defined(__clang__)
#define PS2_GS_API_EXPORT __attribute__((visibility("default")))
#else
#define PS2_GS_API_EXPORT
#endif

extern "C" PS2_GS_API_EXPORT float godhand_get_avg_frametime_ms() {
    return g_statAvgFrametimeMs.load(std::memory_order_relaxed);
}

extern "C" PS2_GS_API_EXPORT int godhand_get_frameskip_mode() {
    return g_frameskipMode.load(std::memory_order_relaxed);
}

#undef PS2_GS_API_EXPORT

extern "C" void godhand_set_ultra_potato_mode(bool enabled) {
    const int32_t val = enabled ? 1 : 0;
    g_ultraPotatoMode.store(val, std::memory_order_release);
    if (g_setUltraPotato) {
        g_setUltraPotato(val);
    }
}

extern "C" void godhand_set_graphics_option(const char *key, const char *value) {
    if (!key || !value)
        return;
    if (g_setOption) {
        g_setOption(key, value);
    } else {
        pcsx2gs_set_option(key, value);
    }
}

extern "C" void godhand_flush_shader_cache(bool syncWait) {
    if (!g_flushShaderCache) {
        return;
    }
    uint64_t startSeq = 0u;
    if (syncWait) {
        std::lock_guard<std::mutex> lock(g_shaderFlushMutex);
        startSeq = g_shaderFlushDoneSeq;
        g_pendingShaderFlushWait.store(true, std::memory_order_release);
    }
    g_pendingShaderFlush.store(true, std::memory_order_release);
    if (syncWait) {
        std::unique_lock<std::mutex> lock(g_shaderFlushMutex);
        g_shaderFlushCv.wait_for(lock, std::chrono::milliseconds(350), [&] {
            return g_shaderFlushDoneSeq != startSeq;
        });
    }
}

void godhand_set_resolution_scale(float scale) {
    g_pendingScale.store(scale, std::memory_order_release);
}

void godhand_set_aspect_ratio(int aspectIdx) {
    g_pendingAspect.store(aspectIdx, std::memory_order_release);
}

extern "C" uint32_t godhand_save_gs_vram(uint8_t* dst, uint32_t size) {
    if (g_api && g_api->save_vram && dst && size > 0) {
        return g_api->save_vram(dst, size);
    }
    return 0;
}

extern "C" void godhand_load_gs_vram(const uint8_t* src, uint32_t size) {
    if (g_api && g_api->load_vram && src && size > 0) {
        g_api->load_vram(src, size);
    }
}

#if defined(__ANDROID__)
extern "C" void pcsx2gs_set_texture_folder(const char* dir);
#endif

extern "C" void godhand_set_texture_replacement_dir(const char* dir) {
    if (dir && *dir) {
#if defined(_WIN32)
        _putenv_s("PS2X_PCSX2_TEXTURE_DIR", dir);
        _putenv_s("PS2X_PCSX2_TEXTURES", "1");
#else
        setenv("PS2X_PCSX2_TEXTURE_DIR", dir, 1);
        setenv("PS2X_PCSX2_TEXTURES", "1", 1);
#endif
    } else {
#if defined(_WIN32)
        _putenv_s("PS2X_PCSX2_TEXTURES", "0");
#else
        setenv("PS2X_PCSX2_TEXTURES", "0", 1);
#endif
    }
#if defined(__ANDROID__)
    pcsx2gs_set_texture_folder(dir);
#endif
}

void godhand_perf_set_logging_enabled(bool enabled) {
    g_perfSpikeLoggingEnabled.store(enabled, std::memory_order_release);
}

bool godhand_perf_is_logging_enabled() {
    return g_perfSpikeLoggingEnabled.load(std::memory_order_acquire);
}

bool godhand_perf_is_surface_valid() {
    return g_surfaceValid.load(std::memory_order_acquire);
}

void godhand_perf_record_spike(
    uint64_t frameNumber,
    float totalFrametimeMs,
    float gsPresentTimeMs
) {
    // Always record engine freezes (>= 100ms) or when Deep Profiler / drop logger is enabled
    const bool dpOn = godhand::deepprof::active();
    if (!g_perfSpikeLoggingEnabled.load(std::memory_order_relaxed) && !dpOn && totalFrametimeMs < 100.0f) {
        return;
    }

    // Rate-limit: at most 1 log per 400ms to avoid overhead during room transitions / hitching (freezes bypass rate limit)
    const auto now = std::chrono::steady_clock::now();
    const auto timeSinceLastMs = std::chrono::duration<float, std::milli>(now - g_lastSpikeLogTime).count();
    if (totalFrametimeMs < 100.0f && g_lastSpikeLogTime.time_since_epoch().count() != 0 && timeSinceLastMs < 400.0f) {
        return;
    }
    g_lastSpikeLogTime = now;

    FrameSpikeRecord rec{};
    rec.frameNumber = frameNumber;
    rec.totalFrametimeMs = totalFrametimeMs;
    rec.eeTimeMs = g_perfLastEeWorkMs.load(std::memory_order_relaxed);
    rec.eeIdleTimeMs = g_perfLastEeIdleMs.load(std::memory_order_relaxed);
    rec.topGuestPc = g_perfLastActiveGuestPc.load(std::memory_order_relaxed);
    rec.vu1QueueDepth = ps2_async_vif_get_queue_depth();
    rec.gsPresentTimeMs = gsPresentTimeMs;

    ps2_audio_get_stats(&rec.audioBufferFillPct, &rec.audioUnderruns);

    const float rawGifMs = g_perfLastRawGifMs.load(std::memory_order_relaxed);
    const float nativeDrawMs = g_perfLastNativeDrawMs.load(std::memory_order_relaxed);

    // Classify primary bottleneck
    const float eeComputeThresh = (g_statGameFps.load(std::memory_order_relaxed) < 45.0f) ? 26.0f : 14.0f;
    if (totalFrametimeMs >= 100.0f) {
        if (nativeDrawMs >= 20.0f && nativeDrawMs >= rec.eeTimeMs && nativeDrawMs >= rec.gsPresentTimeMs && nativeDrawMs >= rawGifMs) {
            std::snprintf(rec.bottleneckReason, sizeof(rec.bottleneckReason),
                          "FREEZE: GS NativeDraw (%.1f ms | PC: 0x%08X)", nativeDrawMs, rec.topGuestPc);
        } else if (rawGifMs >= 20.0f && rawGifMs >= rec.eeTimeMs && rawGifMs >= rec.gsPresentTimeMs) {
            std::snprintf(rec.bottleneckReason, sizeof(rec.bottleneckReason),
                          "FREEZE: GS RawGif / Shader (%.1f ms | PC: 0x%08X)", rawGifMs, rec.topGuestPc);
        } else if (rec.gsPresentTimeMs >= 20.0f && rec.gsPresentTimeMs >= rec.eeTimeMs) {
            std::snprintf(rec.bottleneckReason, sizeof(rec.bottleneckReason),
                          "FREEZE: Vulkan Swapchain / GPU (%.1f ms | PC: 0x%08X)", rec.gsPresentTimeMs, rec.topGuestPc);
        } else if (rec.vu1QueueDepth >= 2u && rec.eeTimeMs < 15.0f) {
            std::snprintf(rec.bottleneckReason, sizeof(rec.bottleneckReason),
                          "FREEZE: VU1 Queue / Sync Backpressure (Q:%u | PC: 0x%08X)", rec.vu1QueueDepth, rec.topGuestPc);
        } else {
            std::snprintf(rec.bottleneckReason, sizeof(rec.bottleneckReason),
                          "ENGINE FREEZE / STALL (PC: 0x%08X | RawGif: %.1f | Nat: %.1f)", rec.topGuestPc, rawGifMs, nativeDrawMs);
        }
    } else if (rec.eeTimeMs >= eeComputeThresh) {
        std::snprintf(rec.bottleneckReason, sizeof(rec.bottleneckReason),
                      "EE CPU Compute Bound (PC: 0x%08X)", rec.topGuestPc);
    } else if (rec.vu1QueueDepth >= 2u) {
        std::snprintf(rec.bottleneckReason, sizeof(rec.bottleneckReason),
                      "VU1 Microprogram Queue Stalled (Depth: %u)", rec.vu1QueueDepth);
    } else if (rec.gsPresentTimeMs >= 8.0f) {
        std::snprintf(rec.bottleneckReason, sizeof(rec.bottleneckReason),
                      "Vulkan Swapchain / GPU Presentation Wait");
    } else if (nativeDrawMs >= 10.0f) {
        std::snprintf(rec.bottleneckReason, sizeof(rec.bottleneckReason),
                      "GS NativeDraw / Shader (%.1f ms)", nativeDrawMs);
    } else if (rawGifMs >= 10.0f) {
        std::snprintf(rec.bottleneckReason, sizeof(rec.bottleneckReason),
                      "GS RawGif / Shader Compile (%.1f ms)", rawGifMs);
    } else if (rec.audioUnderruns > 0u && rec.audioBufferFillPct < 20u) {
        std::snprintf(rec.bottleneckReason, sizeof(rec.bottleneckReason),
                      "Audio Buffer Starvation (Fill: %u%%)", rec.audioBufferFillPct);
    } else {
        std::snprintf(rec.bottleneckReason, sizeof(rec.bottleneckReason),
                      "GS / Swapchain Pacing Stall");
    }

#if defined(__ANDROID__)
    __android_log_print(ANDROID_LOG_WARN, "GodHandPerf",
        "[%s] Frame #%" PRIu64 ": %.1f ms (+%.1f ms drop)\n"
        "  EE: %.1f ms (Idle: %.1f ms) | PC: 0x%08X\n"
        "  VU1: Queue: %u\n"
        "  GS Present: %.1f ms\n"
        "  Audio: %u%% fill (%u underruns)\n"
        "  Bottleneck: %s",
        (totalFrametimeMs >= 100.0f ? "ENGINE FREEZE" : "PERF SPIKE"),
        rec.frameNumber, rec.totalFrametimeMs, rec.totalFrametimeMs - 16.67f,
        rec.eeTimeMs, rec.eeIdleTimeMs, rec.topGuestPc,
        rec.vu1QueueDepth,
        rec.gsPresentTimeMs,
        rec.audioBufferFillPct, rec.audioUnderruns,
        rec.bottleneckReason);
#endif

    {
        std::lock_guard<std::mutex> lock(g_spikeMutex);
        std::snprintf(g_lastSpikeReport, sizeof(g_lastSpikeReport),
            "%s #%" PRIu64 ": %.1fms | EE: %.1fms (0x%08X) | VU1: Q%u | GS: %.1fms\n-> %s",
            (totalFrametimeMs >= 100.0f ? "FREEZE" : "SPIKE"),
            rec.frameNumber, rec.totalFrametimeMs, rec.eeTimeMs, rec.topGuestPc,
            rec.vu1QueueDepth, rec.gsPresentTimeMs, rec.bottleneckReason);

        char entry[384];
        if (totalFrametimeMs >= 100.0f) {
            std::snprintf(entry, sizeof(entry),
                "[%02llu:%02llu] ⚠️ FREEZE #%" PRIu64 ": %.1f ms (EE: %.1f ms | VU1: Q%u | GS: %.1f ms)\n -> %s\n",
                static_cast<unsigned long long>((rec.frameNumber / 3600)),
                static_cast<unsigned long long>((rec.frameNumber / 60) % 60),
                rec.frameNumber, rec.totalFrametimeMs, rec.eeTimeMs,
                rec.vu1QueueDepth, rec.gsPresentTimeMs, rec.bottleneckReason);
        } else {
            std::snprintf(entry, sizeof(entry),
                "[%02llu:%02llu] Drop #%" PRIu64 ": %.1f ms (EE: %.1f ms | VU1: Q%u | GS: %.1f ms)\n -> %s\n",
                static_cast<unsigned long long>((rec.frameNumber / 3600)),
                static_cast<unsigned long long>((rec.frameNumber / 60) % 60),
                rec.frameNumber, rec.totalFrametimeMs, rec.eeTimeMs,
                rec.vu1QueueDepth, rec.gsPresentTimeMs, rec.bottleneckReason);
        }

#if defined(GODHAND_PGO_GEN)
        if (g_sessionSpikeLog.size() + sizeof(entry) > 262144) {
            g_sessionSpikeLog.erase(0, 65536);
        }
#else
        if (g_sessionSpikeLog.size() + sizeof(entry) > 65536) {
            g_sessionSpikeLog.erase(0, 16384);
        }
#endif
        g_sessionSpikeLog += entry;
        appendSpikeLineToDisk(entry);
    }

    if (dpOn) {
        godhand::deepprof::recordAnomaly(
            totalFrametimeMs >= 100.0f ? godhand::deepprof::kSevFreeze : godhand::deepprof::kSevWarn,
            totalFrametimeMs >= 100.0f ? godhand::deepprof::kAnomFrameFreeze : godhand::deepprof::kAnomFrameDrop,
            rec.topGuestPc, static_cast<uint64_t>(totalFrametimeMs * 100.0f), rec.bottleneckReason);
    }

    const uint32_t head = g_perfSpikeHead.load(std::memory_order_relaxed);
    g_perfSpikeRing[head % K_PERF_SPIKE_RING_SIZE] = rec;
    g_perfSpikeHead.store(head + 1, std::memory_order_release);
}

bool godhand_perf_get_last_spike_report(char *outBuf, size_t outSize) {
    if (!outBuf || outSize == 0) return false;
    std::lock_guard<std::mutex> lock(g_spikeMutex);
    if (g_perfSpikeHead.load(std::memory_order_acquire) == 0u) {
        return false;
    }
    std::strncpy(outBuf, g_lastSpikeReport, outSize - 1);
    outBuf[outSize - 1] = '\0';
    return true;
}

bool godhand_perf_get_session_spike_log(char *outBuf, size_t outSize) {
    if (!outBuf || outSize == 0) return false;
    std::lock_guard<std::mutex> lock(g_spikeMutex);
    const std::string diskPath = getSpikeLogFilePath();
    if (!diskPath.empty()) {
        if (std::FILE* fp = std::fopen(diskPath.c_str(), "rb")) {
            std::fseek(fp, 0, SEEK_END);
            const long totalLen = std::ftell(fp);
            if (totalLen > 0) {
                const long maxCopy = static_cast<long>(outSize - 1);
                const long startOffset = (totalLen > maxCopy) ? (totalLen - maxCopy) : 0;
                std::fseek(fp, startOffset, SEEK_SET);
                const size_t readBytes = std::fread(outBuf, 1, static_cast<size_t>(std::min(totalLen, maxCopy)), fp);
                outBuf[readBytes] = '\0';
                std::fclose(fp);
                return readBytes > 0;
            }
            std::fclose(fp);
        }
    }
    if (g_sessionSpikeLog.empty()) {
        outBuf[0] = '\0';
        return false;
    }
    std::strncpy(outBuf, g_sessionSpikeLog.c_str(), outSize - 1);
    outBuf[outSize - 1] = '\0';
    return true;
}

void godhand_perf_clear_session_spike_log() {
    std::lock_guard<std::mutex> lock(g_spikeMutex);
    g_sessionSpikeLog.clear();
    g_perfSpikeHead.store(0, std::memory_order_release);
    std::snprintf(g_lastSpikeReport, sizeof(g_lastSpikeReport), "Session spike log cleared.");
    const std::string diskPath = getSpikeLogFilePath();
    if (!diskPath.empty()) {
        std::error_code ec;
        std::filesystem::remove(diskPath, ec);
    }
}

void godhand_perf_log_note(const char *note) {
    if (!note || !note[0]) return;
    std::lock_guard<std::mutex> lock(g_spikeMutex);
    std::string line(note);
    if (line.back() != '\n') line.push_back('\n');
#if defined(GODHAND_PGO_GEN)
    if (g_sessionSpikeLog.size() + line.size() > 262144) {
        g_sessionSpikeLog.erase(0, 65536);
    }
#else
    if (g_sessionSpikeLog.size() + line.size() > 65536) {
        g_sessionSpikeLog.erase(0, 16384);
    }
#endif
    g_sessionSpikeLog += line;
    appendSpikeLineToDisk(line.c_str());
    if (godhand::deepprof::active()) {
        godhand::deepprof::recordAnomaly(godhand::deepprof::kSevInfo, godhand::deepprof::kAnomNote, 0u, 0u, note);
    }
}

} // extern "C"

std::string GSPcsx2Backend::TriggerDump(const std::string& directory)
{
    {
        std::lock_guard<std::mutex> lk(s_oneTapDump.mutex);
        s_oneTapDump.targetDir = directory.empty() ? "/storage/emulated/0/Download" : directory;
        s_oneTapDump.savedGsPath.clear();
        s_oneTapDump.done = false;
        s_oneTapDump.requested.store(true, std::memory_order_release);
    }

    std::unique_lock<std::mutex> lk(s_oneTapDump.mutex);
    s_oneTapDump.cv.wait_for(lk, std::chrono::milliseconds(1500), [] { return s_oneTapDump.done; });
    return s_oneTapDump.savedGsPath.empty() ? (s_oneTapDump.targetDir + "/godhand_dump_captured.gs") : s_oneTapDump.savedGsPath;
}

#else // no pcsx2gs_api.h: the built-in GS only

void ps2x::gs::setAspect(Aspect) {}

bool GSPcsx2Backend::Requested() { return false; }
void GSPcsx2Backend::AttachHostWindow(void *) {}
void GSPcsx2Backend::HostTick() {}
bool GSPcsx2Backend::Active() { return false; }
void GSPcsx2Backend::SetOsd(const char *, uint32_t, float, const char *) {}
bool GSPcsx2Backend::SetOption(const char *, const char *) { return false; }
void GSPcsx2Backend::SetScale(float) {}
void GSPcsx2Backend::SetMenu(void *, void *) {}
void GSPcsx2Backend::SetMenuInput(const void *) {}
void GSPcsx2Backend::SetHostUiVisible(bool) {}
bool GSPcsx2Backend::HostUiVisible() { return false; }
uint64_t GSPcsx2Backend::Presents() { return 0u; }
GSPcsx2Backend::GSPcsx2Backend() = default;
GSPcsx2Backend::~GSPcsx2Backend() = default;
bool GSPcsx2Backend::EnsureOpen() { return false; }
void GSPcsx2Backend::Initialize(uint8_t *, uint32_t) {}
void GSPcsx2Backend::Reset() {}
void GSPcsx2Backend::GsReset() {}
void GSPcsx2Backend::NativeDrawBegin(const NativeDraw &) {}
void GSPcsx2Backend::NativeDrawEnd() {}
bool gsPcsx2NativeOn() { return false; }
uint32_t gsPcsx2NativeReport(char *, uint32_t) { return 0u; }
uint32_t gsPcsx2NativeEvidence(const char *) { return 0u; }
uint32_t gsPcsx2NativePictures(const char *) { return 0u; }
void GSPcsx2Backend::BeginTransfer(const GSTransferCommand &) {}
uint32_t GSPcsx2Backend::ConsumeLocalToHostBytes(uint8_t *, uint32_t) { return 0u; }
void GSPcsx2Backend::SnapshotVram(std::vector<uint8_t> &out) const { out.clear(); }
bool GSPcsx2Backend::ReadTransfer(const GSTransferCommand &, std::vector<uint8_t> &) { return false; }
GSTransferSnapshot GSPcsx2Backend::GetTransferSnapshot() const { return {}; }
void GSPcsx2Backend::RawGif(const uint8_t *, uint32_t) {}
void GSPcsx2Backend::VSync(const GSVSyncRegs &) {}
void GSPcsx2Backend::WriteFrameTime(std::chrono::steady_clock::time_point) {}
std::string GSPcsx2Backend::TriggerDump(const std::string &) { return {}; }
extern "C" void godhand_flush_shader_cache(bool) {}

#endif // PS2X_HAS_PCSX2_GS

extern "C" void godhand_gs_get_idle_skip_stats(
    uint64_t *skipped, uint64_t *missRegs, uint64_t *missWork, uint64_t *missPrev, uint64_t *missFps60)
{
    if (skipped) *skipped = 0;
    if (missRegs) *missRegs = 0;
    if (missWork) *missWork = 0;
    if (missPrev) *missPrev = 0;
    if (missFps60) *missFps60 = 0;
#if PS2X_HAS_PCSX2_GS
    if (g_getIdleSkipStats)
        g_getIdleSkipStats(skipped, missRegs, missWork, missPrev, missFps60);
#endif
}

extern "C" uint32_t godhand_gs_get_pretransform_info(char *buf, uint32_t size)
{
#if PS2X_HAS_PCSX2_GS
    if (g_getPretransformInfo)
        return g_getPretransformInfo(buf, size);
#else
    (void)buf;
    (void)size;
#endif
    return 0u;
}
