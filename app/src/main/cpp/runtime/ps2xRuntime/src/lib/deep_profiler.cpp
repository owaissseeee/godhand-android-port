#include "runtime/deep_profiler.h"
#include "runtime/performance_profiler.h"
#include "ps2_runtime.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(__ANDROID__)
#include <android/log.h>
#include <dirent.h>
#include <pthread.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[];
extern const uint32_t g_ps2RecompiledFunctionTableBase;
extern const uint32_t g_ps2RecompiledFunctionTableSlotCount;

extern "C" void godhand_perf_get_named_tids(int32_t outTids[5]);
extern "C" uint32_t godhand_watchdog_get_peak_rss_mb();
extern "C" const char *godhand_gs_live_stage();
extern "C" const char *godhand_vu_live_stage();
extern "C" void ps2_runtime_wrap_fast_jump_table(
    uint32_t baseAddr,
    uint32_t slotCount,
    PS2Runtime::RecompiledFunction wrapper,
    PS2Runtime::RecompiledFunction *outSaved);
extern "C" void ps2_runtime_unwrap_fast_jump_table(
    uint32_t baseAddr,
    uint32_t slotCount,
    PS2Runtime::RecompiledFunction wrapper,
    const PS2Runtime::RecompiledFunction *saved);
extern "C" void ps2xGsGetStallStats(
    bool *active, uint64_t *stalls, uint64_t *forcedReleases,
    uint64_t *queueBytes, uint64_t *peakBytes, uint32_t *queuePackets);
extern "C" void godhand_gs_get_queue_stats(uint32_t *outChunks, uint64_t *outBytes);
extern "C" void godhand_gs_get_idle_skip_stats(uint64_t *skipped, uint64_t *missRegs, uint64_t *missWork, uint64_t *missPrev, uint64_t *missFps60);
extern "C" uint32_t godhand_gs_get_pretransform_info(char *buf, uint32_t size);
extern "C" void godhand_async_vif_get_prof_stats(
    uint64_t *vifExecNs, uint64_t *gifDrainNs, uint64_t *gifPublishNs,
    uint64_t *detachCopyNs, uint64_t *poolHits, uint64_t *poolMisses,
    uint64_t *queuedGifBytes, uint64_t *ownedPoolBytes);
extern "C" void ps2x_iop_set_profiler_hooks(
    void (*onModule)(const char *name, bool hle),
    void (*onMissingImport)(const char *modName, uint32_t nid),
    void (*onSteps)(uint64_t steps, uint64_t ns));
extern "C" void ps2x_iop_set_io_profiler_hooks(void (*onJoinWait)(uint64_t ns));

namespace godhand::deepprof
{
    std::atomic<bool> g_enabled{false};
    std::atomic<uint32_t> g_flags{kProfFlagExactFuncs | kProfFlagCaptureMissingVu1};

    namespace
    {
        constexpr size_t kFrameRingCap = 4096u;
        constexpr size_t kFreezeRingCap = 128u;
        constexpr size_t kAnomalyRingCap = 2048u;
        constexpr size_t kMaxCallDepth = 256u;
        constexpr size_t kMaxCallerEdges = 4096u;
        constexpr size_t kMaxPcSamples = 8192u;
        constexpr size_t kMaxThreadsTracked = 48u;
        constexpr size_t kMaxTimeSeries = 1800u; // 30 minutes @ 1 Hz
        constexpr size_t kMaxDmaChannels = 10u;
        constexpr size_t kMaxVifOpGroups = 16u;
        constexpr size_t kMaxWaitReasons = 8u;
        constexpr size_t kMaxHostWaitReasons = 8u;
        constexpr size_t kMaxUnpackFmts = 16u;
        constexpr size_t kMaxMissingVuBins = 48u;

        int64_t nowNs() noexcept
        {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }

        const char *hostWaitName(uint8_t r) noexcept
        {
            switch (r)
            {
            case kHostWaitVu1QueueFull: return "VU1QueueFull";
            case kHostWaitZeroCopyLiveFrame: return "ZeroCopyLiveFrame";
            case kHostWaitGifRingFull: return "GifRingFull";
            case kHostWaitVSyncBackpressure: return "VSyncBackpressure";
            case kHostWaitSwapchainFence: return "SwapchainFence";
            case kHostWaitDmaStr: return "DmaStrWait";
            default: return "Unknown";
            }
        }

        const char *eeWaitName(int32_t r) noexcept
        {
            switch (r)
            {
            case 0: return "None";
            case 1: return "Sleep";
            case 2: return "Semaphore";
            case 3: return "EventFlag";
            case 4: return "VSync";
            case 5: return "External";
            case 6: return "Mpeg";
            default: return "Other";
            }
        }

        const char *dmaChanName(uint8_t ch) noexcept
        {
            static constexpr const char *kNames[kMaxDmaChannels] = {
                "VIF0", "VIF1", "GIF", "IPUfrom", "IPUto",
                "SIF0", "SIF1", "SIF2", "SPRfrom", "SPRto"};
            return ch < kMaxDmaChannels ? kNames[ch] : "UNK";
        }

        const char *severityName(uint8_t s) noexcept
        {
            switch (s)
            {
            case kSevInfo: return "INFO";
            case kSevWarn: return "WARN";
            case kSevError: return "ERROR";
            case kSevFreeze: return "FREEZE";
            default: return "INFO";
            }
        }

        const char *anomalyCodeName(uint16_t c) noexcept
        {
            switch (c)
            {
            case kAnomFrameDrop: return "FRAME_DROP";
            case kAnomFrameFreeze: return "FRAME_FREEZE";
            case kAnomWatchdogStall: return "WATCHDOG_STALL";
            case kAnomWatchdogResume: return "WATCHDOG_RESUME";
            case kAnomVblankUnstick: return "VBLANK_UNSTICK";
            case kAnomMissingGuestFunc: return "MISSING_GUEST_FUNC";
            case kAnomUncompiledVu1: return "UNCOMPILED_VU1";
            case kAnomUncompiledVu0: return "UNCOMPILED_VU0";
            case kAnomVu1NativeDecline: return "VU1_NATIVE_DECLINE";
            case kAnomNativeEeDecline: return "NATIVE_EE_DECLINE";
            case kAnomShaderCompile: return "SHADER_COMPILE";
            case kAnomShaderError: return "SHADER_ERROR";
            case kAnomPipelineCompile: return "PIPELINE_COMPILE";
            case kAnomBadClothPtr: return "BAD_CLOTH_PTR";
            case kAnomAudioUnderrun: return "AUDIO_UNDERRUN";
            case kAnomAudioOverrun: return "AUDIO_OVERRUN";
            case kAnomMissingIopImport: return "MISSING_IOP_IMPORT";
            case kAnomIopFallback: return "IOP_EMULATED_FALLBACK";
            case kAnomSwapchainIssue: return "SWAPCHAIN_ISSUE";
            case kAnomDescPoolExhaust: return "DESC_POOL_EXHAUST";
            case kAnomGlError: return "GL_ERROR";
            case kAnomSyncReadback: return "SYNC_READBACK";
            case kAnomZeroCopyDetach: return "ZEROCOPY_DETACH";
            case kAnomMemoryGrowth: return "MEMORY_GROWTH";
            case kAnomNote: return "NOTE";
            default: return "OTHER";
            }
        }

        std::string jsonEscape(const std::string &s)
        {
            std::string out;
            out.reserve(s.size() + 8);
            for (unsigned char c : s)
            {
                switch (c)
                {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20u)
                    {
                        char buf[8];
                        std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                        out += buf;
                    }
                    else
                    {
                        out.push_back(static_cast<char>(c));
                    }
                    break;
                }
            }
            return out;
        }

        struct FuncStatAtomic
        {
            std::atomic<uint64_t> calls{0};
            std::atomic<uint64_t> inclusiveNs{0};
            std::atomic<uint64_t> selfNs{0};
            std::atomic<uint64_t> maxNs{0};
            std::atomic<uint32_t> topCallerPc{0};
        };

        void atomicMax(std::atomic<uint64_t> &target, uint64_t value) noexcept
        {
            uint64_t cur = target.load(std::memory_order_relaxed);
            while (value > cur && !target.compare_exchange_weak(cur, value, std::memory_order_relaxed))
            {
            }
        }

        void atomicMinFloat(std::atomic<float> &target, float value) noexcept
        {
            float cur = target.load(std::memory_order_relaxed);
            while (value < cur && !target.compare_exchange_weak(cur, value, std::memory_order_relaxed))
            {
            }
        }

        void atomicMaxFloat(std::atomic<float> &target, float value) noexcept
        {
            float cur = target.load(std::memory_order_relaxed);
            while (value > cur && !target.compare_exchange_weak(cur, value, std::memory_order_relaxed))
            {
            }
        }

        struct CallFrame
        {
            uint32_t slot;
            uint32_t pc;
            uint64_t startNs;
            uint64_t childNs;
        };

        struct MissingFuncEntry
        {
            uint32_t targetPc = 0;
            uint32_t sourcePc = 0;
            uint32_t kind = 0;
            uint64_t hits = 0;
            bool spun = false;
        };

        struct NativeEeEntry
        {
            uint32_t address = 0;
            std::string name;
            std::string subsys;
            uint64_t calls = 0;
            uint64_t declines = 0;
            uint64_t totalNs = 0;
            uint64_t maxNs = 0;
        };

        struct VuImageEntry
        {
            bool isVu1 = true;
            uint64_t hash = 0;
            uint32_t entryPc = 0;
            uint64_t nativeCalls = 0;
            uint64_t aotCalls = 0;
            uint64_t interpCalls = 0;
            uint64_t fallbackCalls = 0;
            uint64_t totalNs = 0;
            uint64_t maxNs = 0;
            uint64_t xgkicks = 0;
            uint64_t xgkickBytes = 0;
            uint64_t declines[16]{};
        };

        struct UncompiledVuEntry
        {
            bool isVu1 = true;
            uint64_t hash = 0;
            uint32_t codeSize = 0;
            uint64_t firstFrame = 0;
            uint64_t hits = 0;
            uint64_t interpNs = 0;
            bool binSaved = false;
            std::string binName;
        };

        struct AnomalyEvent
        {
            uint64_t frame = 0;
            int64_t relMs = 0;
            uint8_t severity = 0;
            uint16_t code = 0;
            uint32_t pcOrKey = 0;
            uint64_t value = 0;
            uint32_t count = 1;
            std::string detail;
        };

        struct ThreadSampleState
        {
            int32_t tid = 0;
            std::string comm;
            uint64_t lastTicks = 0;
            uint64_t totalTicks = 0;
            uint64_t lastVolCtxt = 0;
            uint64_t lastNonVolCtxt = 0;
            uint64_t volCtxtDeltaTotal = 0;
            uint64_t nonVolCtxtDeltaTotal = 0;
            float lastCpuPct = 0.0f;
            float maxCpuPct = 0.0f;
            int lastCpuId = -1;
            char lastState = '?';
            uint32_t samples = 0;
        };

        struct TimeSeriesPoint
        {
            uint32_t sec = 0;
            float fps = 0.0f;
            float avgMs = 0.0f;
            float maxMs = 0.0f;
            float gpuMs = 0.0f;
            float eeMs = 0.0f;
            float procCpuPct = 0.0f;
            uint32_t rssMb = 0;
            uint32_t vuQ = 0;
            uint32_t curKhzMax = 0;
            uint32_t curKhzMin = 0;
            uint32_t anomalies = 0;
        };

        struct ProfilerState
        {
            std::mutex metaMutex;
            std::mutex eventMutex;
            std::mutex mapMutex;

            int64_t startNs = 0;
            std::atomic<uint64_t> totalFrames{0};
            std::atomic<uint64_t> totalFuncCalls{0};
            std::atomic<uint64_t> totalPcSamples{0};
            std::atomic<uint64_t> totalSchedPcSamples{0};
            std::atomic<uint64_t> totalEeIdleSkips{0};
            std::atomic<uint64_t> totalSkippedCycles{0};
            std::atomic<uint64_t> totalInFlightTrampolines{0};

            // Dynamic dispatch table wrapper state
            std::atomic<bool> tableWrapped{false};
            bool tableSnapshotReady = false;
            std::vector<PS2Runtime::RecompiledFunction> origTable;
            std::vector<PS2Runtime::RecompiledFunction> origFastTable;
            std::unique_ptr<FuncStatAtomic[]> funcStats;
            uint32_t tableSlotCount = 0;
            uint32_t tableBase = 0;

            // Caller->callee edges (guarded by mapMutex, sampled/capped)
            std::unordered_map<uint64_t, uint64_t> callerEdges;

            // Frame ring + permanent >=50ms freeze ring + session latency histogram (0..500 ms in 1 ms buckets)
            std::vector<FrameRecord> frameRing;
            std::atomic<size_t> frameHead{0};
            std::vector<FrameRecord> freezeRing;
            std::atomic<size_t> freezeHead{0};
            std::atomic<uint64_t> frameVu1Ns{0};
            std::atomic<uint64_t> frameCdvdNs{0};
            std::atomic<uint64_t> frameMcNs{0};
            std::atomic<uint64_t> frameIopJoinWaitNs{0};
            std::array<std::atomic<uint64_t>, 502> frameHistMs{}; // [500]=500..999, [501]=1000+
            std::atomic<float> lastGpuMs{0.0f};
            std::atomic<float> worstMs{0.0f};
            double sumFrameMs = 0.0;
            double sumGpuMs = 0.0;
            uint64_t gpuSamples = 0;

            // PC sampling histograms
            std::unordered_map<uint32_t, uint64_t> activePcHist;
            std::unordered_map<uint32_t, uint64_t> schedPcHist;

            // Missing / uncompiled EE funcs
            std::unordered_map<uint32_t, MissingFuncEntry> missingFuncs;

            // Native EE overrides
            std::unordered_map<uint32_t, NativeEeEntry> nativeEeStats;

            // EE wait & host wait stats
            std::array<std::atomic<uint64_t>, kMaxWaitReasons> eeWaitCount{};
            std::array<std::atomic<uint64_t>, kMaxWaitReasons> eeWaitNs{};
            std::array<std::atomic<uint64_t>, kMaxHostWaitReasons> hostWaitCount{};
            std::array<std::atomic<uint64_t>, kMaxHostWaitReasons> hostWaitNs{};
            std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> waitById; // (reason<<32|waitId) -> (cnt, ns)

            // VU1 / VU0 stats
            std::unordered_map<uint64_t, VuImageEntry> vuStats; // hash^(entryPc*0x9e37)^(isVu1)
            std::unordered_map<uint64_t, UncompiledVuEntry> uncompiledVu;
            std::atomic<uint64_t> vu1CacheHits{0};
            std::atomic<uint64_t> vu1CacheMisses{0};
            std::atomic<uint64_t> vu0CacheHits{0};
            std::atomic<uint64_t> vu0CacheMisses{0};
            std::atomic<uint32_t> vuBinsSaved{0};
            std::string missingVuDumpDir;

            // DMA / VIF / Async VIF queue stats
            std::array<std::atomic<uint64_t>, kMaxDmaChannels> dmaCount{};
            std::array<std::atomic<uint64_t>, kMaxDmaChannels> dmaBytes{};
            std::array<std::atomic<uint64_t>, kMaxDmaChannels> dmaMaxBytes{};
            std::array<std::atomic<uint64_t>, kMaxDmaChannels> dmaStallNs{};
            std::array<std::atomic<uint64_t>, kMaxVifOpGroups> vifOpCount{};
            std::array<std::atomic<uint64_t>, kMaxVifOpGroups> vifOpBytes{};
            std::array<std::atomic<uint64_t>, kMaxUnpackFmts> vifUnpackSimd{};
            std::array<std::atomic<uint64_t>, kMaxUnpackFmts> vifUnpackScalar{};
            std::array<std::atomic<uint64_t>, 6> vifQueueBuckets{}; // 0, 1, 2-3, 4-7, 8-15, 16+
            std::atomic<uint32_t> vifQueueMaxDepth{0};
            std::atomic<uint64_t> vifZeroCopyDetachCount{0};
            std::atomic<uint64_t> vifZeroCopyDetachBytes{0};

            // IOP & Audio stats
            std::map<std::string, bool> iopModules; // name -> hle
            std::unordered_map<std::string, uint64_t> iopMissingImports;
            std::atomic<uint64_t> iopSteps{0};
            std::atomic<uint64_t> iopStepNs{0};
            std::atomic<uint64_t> iopJoinWaitCount{0};
            std::atomic<uint64_t> iopJoinWaitNs{0};
            std::atomic<uint64_t> iopJoinWaitMaxNs{0};
            std::atomic<uint64_t> cdvdReadCount{0};
            std::atomic<uint64_t> cdvdReadBytes{0};
            std::atomic<uint64_t> cdvdReadNs{0};
            std::atomic<uint64_t> cdvdReadMaxNs{0};
            std::atomic<uint64_t> mcOpCount{0};
            std::atomic<uint64_t> mcOpNs{0};
            std::atomic<uint64_t> mcOpMaxNs{0};
            std::atomic<uint64_t> audioCallbacks{0};
            std::atomic<uint64_t> audioFrames{0};
            std::atomic<uint64_t> audioTotalNs{0};
            std::atomic<uint64_t> audioMaxNs{0};
            std::atomic<uint64_t> audioUnderruns{0};
            std::atomic<uint64_t> audioOverruns{0};
            std::atomic<float> audioFillMin{100.0f};
            std::atomic<float> audioFillMax{0.0f};
            double audioFillSum = 0.0;
            std::atomic<float> audioRatioMin{10.0f};
            std::atomic<float> audioRatioMax{0.0f};
            // Cutscene / audio dropout tracking
            std::atomic<int> inCutscene{0};
            std::atomic<uint64_t> audioSubmits{0};
            std::atomic<uint64_t> audioSubmitZeroPeak{0};
            std::atomic<uint64_t> audioSubmitMaxGapMs{0};
            std::atomic<uint64_t> audioSubmitGaps150ms{0};
            std::atomic<uint64_t> audioInSilenceFrames{0};
            std::atomic<uint64_t> audioInSilenceMaxMs{0};
            std::atomic<uint64_t> audioOutSilenceFrames{0};
            std::atomic<uint64_t> audioOutSilenceMaxMs{0};
            std::atomic<uint64_t> audioDropoutEvents{0};
            std::atomic<uint64_t> audioDropoutInCutscene{0};
            std::atomic<bool> audioOutInDropout{false};
            std::atomic<bool> audioInSilenceReported{false};
            std::atomic<uint32_t> audioLastOutPeak{0};
            std::atomic<uint32_t> audioLastQueued{0};
            std::atomic<int> audioLastPrimed{0};
            std::atomic<int> audioLastMuted{0};
            std::atomic<float> audioLastMaster{1.0f};
            std::atomic<float> audioLastBgm{1.0f};
            std::atomic<float> audioLastVoice{1.0f};
            std::atomic<float> audioLastSfx{1.0f};

            // Game-specific hook savings
            std::atomic<uint64_t> esp07SkippedTotal{0};
            std::atomic<uint64_t> smokeFilteredTotal{0};

            // Anomalies (merged spike/freeze/watchdog/glitch/missing)
            std::vector<AnomalyEvent> anomalies;
            std::unordered_map<uint64_t, size_t> anomalyDedupIdx; // (code<<32|pcOrKey) -> idx
            std::atomic<uint64_t> totalAnomalyEvents{0};
            std::atomic<uint32_t> frameAnomalyFlags{0};
            std::atomic<uint32_t> secAnomalies{0};
            std::vector<std::string> bootLogLines;
            std::vector<std::string> engineLogRing;
            size_t engineLogHead = 0;

            // OS / CPU / Memory / Freq telemetry
            std::unordered_map<int32_t, ThreadSampleState> threads;
            std::vector<TimeSeriesPoint> timeSeries;
            uint64_t lastProcTicks = 0;
            float procCpuSum = 0.0f;
            uint32_t procCpuSamples = 0;
            float procCpuMax = 0.0f;
            uint32_t rssStartMb = 0;
            uint32_t rssPeakMb = 0;
            uint32_t rssLastMb = 0;
            uint64_t minfltTotal = 0;
            uint64_t majfltTotal = 0;
            uint64_t lastMinflt = 0;
            uint64_t lastMajflt = 0;
            bool cpufreqDenied = false;
            std::array<long, 8> curFreqKhz{};
            std::array<long, 8> minFreqKhz{};
            std::array<long, 8> maxFreqKhz{};

            // Background sampler thread
            std::atomic<bool> samplerRun{false};
            std::thread samplerThread;

            // External GS library hooks
            uint32_t (*gsSnapshot)(char *dst, uint32_t size) = nullptr;
            void (*gsSetEnabled)(int32_t enabled, uint32_t flags) = nullptr;
            void (*gsReset)() = nullptr;
            void (*autoExportCb)() = nullptr;
            std::atomic<bool> autoExportFired{false};

            ProfilerState()
            {
                frameRing.resize(kFrameRingCap);
                freezeRing.resize(kFreezeRingCap);
                anomalies.reserve(512);
                timeSeries.reserve(256);
                minFreqKhz.fill(0);
            }
        };

        ProfilerState &state()
        {
            static ProfilerState s;
            return s;
        }

        thread_local CallFrame t_stack[kMaxCallDepth];
        thread_local uint32_t t_depth = 0;

        void deepProfiledEntry(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            ProfilerState &s = state();
            const uint32_t pc = ctx->pc;
            const uint32_t slot = (pc - s.tableBase) >> 2;
            if (!active() || !s.tableWrapped.load(std::memory_order_acquire) || slot >= s.tableSlotCount)
            {
                if (s.tableSnapshotReady && slot < s.tableSlotCount)
                {
                    const PS2Runtime::RecompiledFunction fn =
                        (!s.origFastTable.empty() && s.origFastTable[slot]) ? s.origFastTable[slot] : s.origTable[slot];
                    if (fn)
                        fn(rdram, ctx, runtime);
                }
                return;
            }
            const PS2Runtime::RecompiledFunction orig =
                (!s.origFastTable.empty() && s.origFastTable[slot]) ? s.origFastTable[slot] : s.origTable[slot];
            if (!orig)
                return;

            s.totalInFlightTrampolines.fetch_add(1u, std::memory_order_relaxed);
            const uint64_t t0 = static_cast<uint64_t>(nowNs());
            const uint32_t callerPc = (t_depth > 0u) ? t_stack[t_depth - 1u].pc : 0u;
            const bool pushed = (t_depth < kMaxCallDepth);
            if (pushed)
                t_stack[t_depth++] = {slot, pc, t0, 0u};

            orig(rdram, ctx, runtime);

            const uint64_t t1 = static_cast<uint64_t>(nowNs());
            const uint64_t elapsed = (t1 > t0) ? (t1 - t0) : 0u;
            uint64_t child = 0u;
            if (pushed && t_depth > 0u)
            {
                --t_depth;
                child = t_stack[t_depth].childNs;
                if (t_depth > 0u)
                    t_stack[t_depth - 1u].childNs += elapsed;
            }
            const uint64_t self = (elapsed > child) ? (elapsed - child) : 0u;

            FuncStatAtomic &fs = s.funcStats[slot];
            fs.calls.fetch_add(1u, std::memory_order_relaxed);
            fs.inclusiveNs.fetch_add(elapsed, std::memory_order_relaxed);
            fs.selfNs.fetch_add(self, std::memory_order_relaxed);
            atomicMax(fs.maxNs, elapsed);
            if (callerPc != 0u)
                fs.topCallerPc.store(callerPc, std::memory_order_relaxed);

            s.totalFuncCalls.fetch_add(1u, std::memory_order_relaxed);
            // Sample caller->callee edge lazily (1 in 16 calls) so mapMutex stays contention-free.
            if (callerPc != 0u && ((elapsed >= 200000u) || ((t0 & 0xFu) == 0u)))
            {
                std::unique_lock<std::mutex> lk(s.mapMutex, std::try_to_lock);
                if (lk.owns_lock() && s.callerEdges.size() < kMaxCallerEdges)
                    s.callerEdges[(static_cast<uint64_t>(callerPc) << 32) | pc]++;
            }
            s.totalInFlightTrampolines.fetch_sub(1u, std::memory_order_relaxed);
        }

        void applyTableWrapLocked(ProfilerState &s)
        {
            if (!s.tableSnapshotReady || s.tableWrapped.load(std::memory_order_acquire))
                return;
            if (!(g_flags.load(std::memory_order_relaxed) & kProfFlagExactFuncs))
                return;
            PS2Runtime::RecompiledFunction prev = nullptr;
            for (uint32_t i = 0; i < s.tableSlotCount; ++i)
            {
                const PS2Runtime::RecompiledFunction fn = __atomic_load_n(&g_ps2RecompiledFunctionTable[i], __ATOMIC_RELAXED);
                s.origTable[i] = fn;
                if (fn && fn != prev)
                    __atomic_store_n(&g_ps2RecompiledFunctionTable[i], &deepProfiledEntry, __ATOMIC_RELEASE);
                prev = fn;
            }
            s.origFastTable.assign(s.tableSlotCount, nullptr);
            ps2_runtime_wrap_fast_jump_table(s.tableBase, s.tableSlotCount, &deepProfiledEntry, s.origFastTable.data());
            s.tableWrapped.store(true, std::memory_order_release);
        }

        void removeTableWrapLocked(ProfilerState &s)
        {
            if (!s.tableWrapped.exchange(false, std::memory_order_acq_rel))
                return;
            if (!s.origFastTable.empty())
                ps2_runtime_unwrap_fast_jump_table(s.tableBase, s.tableSlotCount, &deepProfiledEntry, s.origFastTable.data());
            for (uint32_t i = 0; i < s.tableSlotCount; ++i)
            {
                if (s.origTable[i])
                    __atomic_store_n(&g_ps2RecompiledFunctionTable[i], s.origTable[i], __ATOMIC_RELEASE);
            }
            // Wait briefly for any in-flight trampoline frame to unwind cleanly.
            for (int spins = 0; spins < 50 && s.totalInFlightTrampolines.load(std::memory_order_acquire) != 0u; ++spins)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        uint32_t readRssMb()
        {
#if defined(__ANDROID__) || defined(__linux__)
            std::FILE *fp = std::fopen("/proc/self/statm", "r");
            if (!fp)
                return 0;
            long total = 0, resident = 0;
            const bool ok = (std::fscanf(fp, "%ld %ld", &total, &resident) == 2);
            std::fclose(fp);
            if (!ok)
                return 0;
            const long page = sysconf(_SC_PAGESIZE);
            return static_cast<uint32_t>((resident * page) / (1024 * 1024));
#else
            return 0;
#endif
        }

        struct RawProcStat
        {
            uint64_t ticks = 0;
            uint64_t minflt = 0;
            uint64_t majflt = 0;
            int cpuId = -1;
            char state = '?';
            bool valid = false;
        };

        RawProcStat readProcStatFile(const char *path)
        {
            RawProcStat out{};
#if defined(__ANDROID__) || defined(__linux__)
            std::FILE *fp = std::fopen(path, "r");
            if (!fp)
                return out;
            char buf[1024]{};
            const size_t n = std::fread(buf, 1, sizeof(buf) - 1, fp);
            std::fclose(fp);
            if (!n)
                return out;
            const char *rp = std::strrchr(buf, ')');
            if (!rp)
                return out;
            const char *p = rp + 1;
            int idx = 0;
            uint64_t ut = 0, st = 0;
            while (*p)
            {
                while (*p == ' ' || *p == '\t')
                    ++p;
                if (!*p || *p == '\n')
                    break;
                const char *tok = p;
                while (*p && *p != ' ' && *p != '\t' && *p != '\n')
                    ++p;
                if (idx == 0) out.state = *tok;
                else if (idx == 7) out.minflt = std::strtoull(tok, nullptr, 10);
                else if (idx == 9) out.majflt = std::strtoull(tok, nullptr, 10);
                else if (idx == 11) ut = std::strtoull(tok, nullptr, 10);
                else if (idx == 12) st = std::strtoull(tok, nullptr, 10);
                else if (idx == 36)
                {
                    out.cpuId = std::atoi(tok);
                    break;
                }
                ++idx;
            }
            if (idx >= 12)
            {
                out.ticks = ut + st;
                out.valid = true;
            }
#else
            (void)path;
#endif
            return out;
        }

        void readThreadStatus(int32_t tid, std::string &comm, uint64_t &vol, uint64_t &nonVol)
        {
            vol = 0;
            nonVol = 0;
#if defined(__ANDROID__) || defined(__linux__)
            char path[96];
            std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
            if (std::FILE *fc = std::fopen(path, "r"))
            {
                char cb[64]{};
                if (std::fgets(cb, sizeof(cb), fc))
                {
                    size_t len = std::strlen(cb);
                    while (len > 0 && (cb[len - 1] == '\n' || cb[len - 1] == '\r'))
                        cb[--len] = '\0';
                    comm = cb;
                }
                std::fclose(fc);
            }
            std::snprintf(path, sizeof(path), "/proc/self/task/%d/status", tid);
            if (std::FILE *fs = std::fopen(path, "r"))
            {
                char line[160];
                while (std::fgets(line, sizeof(line), fs))
                {
                    if (std::strncmp(line, "voluntary_ctxt_switches:", 24) == 0)
                        vol = std::strtoull(line + 24, nullptr, 10);
                    else if (std::strncmp(line, "nonvoluntary_ctxt_switches:", 27) == 0)
                        nonVol = std::strtoull(line + 27, nullptr, 10);
                }
                std::fclose(fs);
            }
#else
            (void)tid;
            (void)comm;
#endif
        }

        void pollCpuFreq(ProfilerState &s)
        {
#if defined(__ANDROID__) || defined(__linux__)
            if (s.cpufreqDenied)
                return;
            for (int c = 0; c < 8; ++c)
            {
                char path[96];
                std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", c);
                std::FILE *fp = std::fopen(path, "r");
                if (!fp)
                {
                    if (errno == EACCES || errno == EPERM)
                    {
                        s.cpufreqDenied = true;
                        return;
                    }
                    continue;
                }
                long khz = 0;
                if (std::fscanf(fp, "%ld", &khz) == 1 && khz > 0)
                {
                    s.curFreqKhz[c] = khz;
                    if (s.minFreqKhz[c] == 0 || khz < s.minFreqKhz[c])
                        s.minFreqKhz[c] = khz;
                    if (khz > s.maxFreqKhz[c])
                        s.maxFreqKhz[c] = khz;
                }
                std::fclose(fp);
            }
#else
            (void)s;
#endif
        }

        void samplerLoop()
        {
#if defined(__ANDROID__)
            pthread_setname_np(pthread_self(), "GH_DeepProf");
            setpriority(PRIO_PROCESS, 0, 12);
            const long clkTck = std::max(1L, sysconf(_SC_CLK_TCK));
#else
            const long clkTck = 100L;
#endif
            ProfilerState &s = state();
            int64_t lastProcPollNs = nowNs();
            int64_t lastSecNs = lastProcPollNs;
            uint64_t lastSecFrames = s.totalFrames.load(std::memory_order_relaxed);
            uint32_t lastRssMb = readRssMb();
            {
                std::lock_guard<std::mutex> lk(s.metaMutex);
                if (s.rssStartMb == 0u)
                    s.rssStartMb = lastRssMb;
                if (lastRssMb > s.rssPeakMb)
                    s.rssPeakMb = lastRssMb;
                s.rssLastMb = lastRssMb;
                // Reset delta baselines on resume so elapsed OFF time doesn't produce 4000%+ CPU spikes.
                s.lastProcTicks = 0u;
                s.lastMinflt = 0u;
                s.lastMajflt = 0u;
                for (auto &[tid, st] : s.threads)
                {
                    (void)tid;
                    st.lastTicks = 0u;
                    st.lastVolCtxt = 0u;
                    st.lastNonVolCtxt = 0u;
                }
            }

            while (s.samplerRun.load(std::memory_order_relaxed))
            {
                // 1 kHz PC sampling burst (500 iterations x 1 ms = 500 ms OS poll cadence, halves GH_DeepProf CPU)
                for (int i = 0; i < 500 && s.samplerRun.load(std::memory_order_relaxed); ++i)
                {
                    const uint32_t actPc = g_perfLastActiveGuestPc.load(std::memory_order_relaxed);
                    const uint32_t schPc = g_perfLastSchedulerPc.load(std::memory_order_relaxed);
                    if (actPc != 0u || schPc != 0u)
                    {
                        std::unique_lock<std::mutex> lk(s.mapMutex, std::try_to_lock);
                        if (lk.owns_lock())
                        {
                            if (actPc != 0u && (s.activePcHist.size() < kMaxPcSamples || s.activePcHist.count(actPc)))
                            {
                                s.activePcHist[actPc]++;
                                s.totalPcSamples.fetch_add(1u, std::memory_order_relaxed);
                            }
                            if (schPc != 0u && (s.schedPcHist.size() < kMaxPcSamples || s.schedPcHist.count(schPc)))
                            {
                                s.schedPcHist[schPc]++;
                                s.totalSchedPcSamples.fetch_add(1u, std::memory_order_relaxed);
                            }
                        }
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }

                if (!s.samplerRun.load(std::memory_order_relaxed))
                    break;

                const int64_t tNow = nowNs();
                const double dtSec = std::max(0.05, static_cast<double>(tNow - lastProcPollNs) * 1e-9);
                lastProcPollNs = tNow;

                const uint32_t rssMb = readRssMb();
                s.rssLastMb = rssMb;
                if (rssMb > s.rssPeakMb)
                    s.rssPeakMb = rssMb;
                if (rssMb > lastRssMb + 128u)
                {
                    char buf[96];
                    std::snprintf(buf, sizeof(buf), "RSS jumped +%u MB (%u -> %u MB)", rssMb - lastRssMb, lastRssMb, rssMb);
                    recordAnomaly(kSevWarn, kAnomMemoryGrowth, rssMb, rssMb - lastRssMb, buf);
                }
                lastRssMb = rssMb;

                pollCpuFreq(s);

                const RawProcStat pstat = readProcStatFile("/proc/self/stat");
                float curProcCpu = 0.0f;
                {
                    std::lock_guard<std::mutex> lk(s.metaMutex);
                    if (pstat.valid)
                    {
                        if (s.lastProcTicks > 0 && pstat.ticks >= s.lastProcTicks)
                        {
                            curProcCpu = static_cast<float>(
                                (static_cast<double>(pstat.ticks - s.lastProcTicks) / static_cast<double>(clkTck) / dtSec) * 100.0);
                            s.procCpuSum += curProcCpu;
                            s.procCpuSamples++;
                            if (curProcCpu > s.procCpuMax)
                                s.procCpuMax = curProcCpu;
                        }
                        s.lastProcTicks = pstat.ticks;
                        if (s.lastMinflt > 0 && pstat.minflt >= s.lastMinflt)
                            s.minfltTotal += (pstat.minflt - s.lastMinflt);
                        if (s.lastMajflt > 0 && pstat.majflt >= s.lastMajflt)
                            s.majfltTotal += (pstat.majflt - s.lastMajflt);
                        s.lastMinflt = pstat.minflt;
                        s.lastMajflt = pstat.majflt;
                    }
                }

#if defined(__ANDROID__) || defined(__linux__)
                if (DIR *dir = opendir("/proc/self/task"))
                {
                    std::lock_guard<std::mutex> lk(s.metaMutex);
                    while (dirent *ent = readdir(dir))
                    {
                        if (ent->d_name[0] < '0' || ent->d_name[0] > '9')
                            continue;
                        const int32_t tid = std::atoi(ent->d_name);
                        if (tid <= 0)
                            continue;
                        auto it = s.threads.find(tid);
                        if (it == s.threads.end() && s.threads.size() >= kMaxThreadsTracked)
                            continue;
                        char tpath[96];
                        std::snprintf(tpath, sizeof(tpath), "/proc/self/task/%d/stat", tid);
                        const RawProcStat ts = readProcStatFile(tpath);
                        if (!ts.valid)
                            continue;
                        ThreadSampleState &st = s.threads[tid];
                        if (st.tid == 0)
                            st.tid = tid;
                        uint64_t vol = 0, nonVol = 0;
                        readThreadStatus(tid, st.comm, vol, nonVol);
                        if (st.lastTicks > 0 && ts.ticks >= st.lastTicks)
                        {
                            const uint64_t dt = ts.ticks - st.lastTicks;
                            st.totalTicks += dt;
                            const float pct = static_cast<float>(
                                (static_cast<double>(dt) / static_cast<double>(clkTck) / dtSec) * 100.0);
                            st.lastCpuPct = pct;
                            if (pct > st.maxCpuPct)
                                st.maxCpuPct = pct;
                        }
                        if (st.lastVolCtxt > 0 && vol >= st.lastVolCtxt)
                            st.volCtxtDeltaTotal += (vol - st.lastVolCtxt);
                        if (st.lastNonVolCtxt > 0 && nonVol >= st.lastNonVolCtxt)
                            st.nonVolCtxtDeltaTotal += (nonVol - st.lastNonVolCtxt);
                        st.lastTicks = ts.ticks;
                        st.lastVolCtxt = vol;
                        st.lastNonVolCtxt = nonVol;
                        st.lastCpuId = ts.cpuId;
                        st.lastState = ts.state;
                        st.samples++;
                    }
                    closedir(dir);
                }
#endif

                if ((tNow - lastSecNs) >= 1000000000LL)
                {
                    const double secDt = std::max(0.1, static_cast<double>(tNow - lastSecNs) * 1e-9);
                    lastSecNs = tNow;
                    const uint64_t curFrames = s.totalFrames.load(std::memory_order_relaxed);
                    const uint64_t df = (curFrames >= lastSecFrames) ? (curFrames - lastSecFrames) : 0u;
                    lastSecFrames = curFrames;
                    TimeSeriesPoint pt{};
                    pt.sec = (s.startNs > 0 && tNow > s.startNs)
                                 ? static_cast<uint32_t>((tNow - s.startNs) / 1000000000LL)
                                 : 0u;
                    pt.fps = static_cast<float>(static_cast<double>(df) / secDt);
                    pt.avgMs = (df > 0u) ? static_cast<float>((secDt * 1000.0) / static_cast<double>(df)) : 0.0f;
                    pt.maxMs = s.worstMs.load(std::memory_order_relaxed);
                    pt.gpuMs = s.lastGpuMs.load(std::memory_order_relaxed);
                    pt.eeMs = g_perfLastEeWorkMs.load(std::memory_order_relaxed);
                    pt.procCpuPct = curProcCpu;
                    pt.rssMb = rssMb;
                    pt.vuQ = ps2_async_vif_get_queue_depth();
                    long minK = 0, maxK = 0;
                    for (long k : s.curFreqKhz)
                    {
                        if (k <= 0)
                            continue;
                        if (minK == 0 || k < minK) minK = k;
                        if (k > maxK) maxK = k;
                    }
                    pt.curKhzMin = static_cast<uint32_t>(minK / 1000);
                    pt.curKhzMax = static_cast<uint32_t>(maxK / 1000);
                    pt.anomalies = s.secAnomalies.exchange(0u, std::memory_order_relaxed);
                    std::lock_guard<std::mutex> lk(s.metaMutex);
                    if (s.timeSeries.size() < kMaxTimeSeries)
                        s.timeSeries.push_back(pt);
                }
            }
        }

        // On-demand symbol resolver (reads CSV only at export time — 0 RAM/boot cost when OFF).
        struct SymbolRange
        {
            uint32_t start = 0;
            uint32_t end = 0;
            std::string name;
        };

        std::vector<SymbolRange> loadSymbolsCsv(const char *csvPath)
        {
            std::vector<SymbolRange> out;
            if (!csvPath || !csvPath[0])
                return out;
            std::ifstream in(csvPath);
            if (!in.is_open())
                return out;
            out.reserve(11000);
            std::string line;
            bool first = true;
            while (std::getline(in, line))
            {
                if (first)
                {
                    first = false;
                    if (line.rfind("Name,", 0) == 0)
                        continue;
                }
                const size_t c1 = line.find(',');
                if (c1 == std::string::npos) continue;
                const size_t c2 = line.find(',', c1 + 1);
                if (c2 == std::string::npos) continue;
                const size_t c3 = line.find(',', c2 + 1);
                if (c3 == std::string::npos) continue;
                SymbolRange r;
                r.name = line.substr(0, c1);
                r.start = static_cast<uint32_t>(std::strtoul(line.substr(c1 + 1, c2 - c1 - 1).c_str(), nullptr, 0));
                r.end = static_cast<uint32_t>(std::strtoul(line.substr(c2 + 1, c3 - c2 - 1).c_str(), nullptr, 0));
                if (r.end > r.start)
                    out.push_back(std::move(r));
            }
            std::sort(out.begin(), out.end(), [](const SymbolRange &a, const SymbolRange &b) {
                return a.start < b.start;
            });
            return out;
        }

        std::string resolveSymbol(const std::vector<SymbolRange> &syms, uint32_t pc)
        {
            if (pc == 0u)
                return "-";
            if (!syms.empty())
            {
                auto it = std::upper_bound(syms.begin(), syms.end(), pc, [](uint32_t v, const SymbolRange &r) {
                    return v < r.start;
                });
                if (it != syms.begin())
                {
                    --it;
                    if (pc >= it->start && pc < it->end)
                    {
                        const uint32_t off = pc - it->start;
                        if (off == 0u)
                            return it->name;
                        char buf[192];
                        std::snprintf(buf, sizeof(buf), "%s+0x%X", it->name.c_str(), off);
                        return buf;
                    }
                }
            }
            if (pc >= 0x00800000u)
                return "overlay/dynamic";
            return "unknown";
        }

        void copyFileIfPresent(const char *srcPath, const std::filesystem::path &dstPath)
        {
            if (!srcPath || !srcPath[0])
                return;
            std::error_code ec;
            if (!std::filesystem::exists(srcPath, ec))
                return;
            std::filesystem::copy_file(srcPath, dstPath, std::filesystem::copy_options::overwrite_existing, ec);
        }

        float percentileFromHist(const std::array<uint64_t, 502> &hist, uint64_t total, float pct)
        {
            if (total == 0u)
                return 0.0f;
            const uint64_t rank = static_cast<uint64_t>(std::ceil(static_cast<double>(total) * pct));
            uint64_t acc = 0u;
            for (size_t i = 0; i < 500u; ++i)
            {
                acc += hist[i];
                if (acc >= rank)
                    return static_cast<float>(i);
            }
            acc += hist[500];
            if (acc >= rank)
                return 750.0f;
            return 1000.0f;
        }

        void iopModuleCb(const char *name, bool hle) { recordIopModule(name, hle); }
        void iopMissingCb(const char *mod, uint32_t nid) { recordIopMissingImport(mod, nid); }
        void iopStepsCb(uint64_t steps, uint64_t ns) { recordIopStepBatch(steps, ns); }
        void iopJoinWaitCb(uint64_t ns) { recordIopJoinWait(ns); }

    } // namespace

    void registerFunctionTableSnapshot()
    {
        ProfilerState &s = state();
        std::lock_guard<std::mutex> lk(s.metaMutex);
        if (g_ps2RecompiledFunctionTableSlotCount == 0u)
            return;
        s.tableBase = g_ps2RecompiledFunctionTableBase;
        s.tableSlotCount = g_ps2RecompiledFunctionTableSlotCount;
        s.origTable.assign(g_ps2RecompiledFunctionTable, g_ps2RecompiledFunctionTable + s.tableSlotCount);
        s.funcStats = std::make_unique<FuncStatAtomic[]>(s.tableSlotCount);
        s.tableSnapshotReady = true;
        ps2x_iop_set_profiler_hooks(&iopModuleCb, &iopMissingCb, &iopStepsCb);
        ps2x_iop_set_io_profiler_hooks(&iopJoinWaitCb);
        if (g_enabled.load(std::memory_order_acquire))
            applyTableWrapLocked(s);
    }

    void setMissingVu1DumpDir(const char *dir)
    {
        ProfilerState &s = state();
        std::lock_guard<std::mutex> lk(s.metaMutex);
        s.missingVuDumpDir = dir ? dir : "";
    }

    void setGsSnapshotProvider(uint32_t (*fn)(char *dst, uint32_t size))
    {
        ProfilerState &s = state();
        std::lock_guard<std::mutex> lk(s.metaMutex);
        s.gsSnapshot = fn;
    }

    void setGsControlProvider(void (*setEnabledFn)(int32_t enabled, uint32_t flags), void (*resetFn)())
    {
        ProfilerState &s = state();
        std::lock_guard<std::mutex> lk(s.metaMutex);
        s.gsSetEnabled = setEnabledFn;
        s.gsReset = resetFn;
        if (s.gsSetEnabled)
            s.gsSetEnabled(g_enabled.load(std::memory_order_acquire) ? 1 : 0, g_flags.load(std::memory_order_relaxed));
    }

    void setAutoExportCallback(void (*fn)())
    {
        ProfilerState &s = state();
        std::lock_guard<std::mutex> lk(s.metaMutex);
        s.autoExportCb = fn;
    }

    void setEnabled(bool enabled, uint32_t flagsMask)
    {
        ProfilerState &s = state();
        g_flags.store(flagsMask, std::memory_order_release);
        if (enabled)
        {
            std::lock_guard<std::mutex> lk(s.metaMutex);
            if (s.startNs == 0)
                s.startNs = nowNs();
            g_enabled.store(true, std::memory_order_release);
            if (s.gsSetEnabled)
                s.gsSetEnabled(1, flagsMask);
            if (flagsMask & kProfFlagExactFuncs)
                applyTableWrapLocked(s);
            else
                removeTableWrapLocked(s);
            if (!s.samplerRun.exchange(true, std::memory_order_acq_rel))
            {
                s.samplerThread = std::thread(samplerLoop);
            }
        }
        else
        {
            g_enabled.store(false, std::memory_order_release);
            std::thread toJoin;
            {
                std::lock_guard<std::mutex> lk(s.metaMutex);
                if (s.gsSetEnabled)
                    s.gsSetEnabled(0, 0);
                removeTableWrapLocked(s);
                s.samplerRun.store(false, std::memory_order_release);
                if (s.samplerThread.joinable())
                    toJoin = std::move(s.samplerThread);
            }
            if (toJoin.joinable())
                toJoin.join();
        }
    }

    bool isEnabled() noexcept
    {
        return g_enabled.load(std::memory_order_acquire);
    }

    void reset()
    {
        ProfilerState &s = state();
        std::lock_guard<std::mutex> lk1(s.metaMutex);
        std::lock_guard<std::mutex> lk2(s.mapMutex);
        std::lock_guard<std::mutex> lk3(s.eventMutex);
        s.startNs = g_enabled.load(std::memory_order_relaxed) ? nowNs() : 0;
        s.totalFrames.store(0, std::memory_order_relaxed);
        s.totalFuncCalls.store(0, std::memory_order_relaxed);
        s.totalPcSamples.store(0, std::memory_order_relaxed);
        s.totalSchedPcSamples.store(0, std::memory_order_relaxed);
        s.totalEeIdleSkips.store(0, std::memory_order_relaxed);
        s.totalSkippedCycles.store(0, std::memory_order_relaxed);
        s.frameHead.store(0, std::memory_order_relaxed);
        s.freezeHead.store(0, std::memory_order_relaxed);
        s.frameVu1Ns.store(0, std::memory_order_relaxed);
        s.frameCdvdNs.store(0, std::memory_order_relaxed);
        s.frameMcNs.store(0, std::memory_order_relaxed);
        s.frameIopJoinWaitNs.store(0, std::memory_order_relaxed);
        for (auto &h : s.frameHistMs) h.store(0, std::memory_order_relaxed);
        s.lastGpuMs.store(0.0f, std::memory_order_relaxed);
        s.worstMs.store(0.0f, std::memory_order_relaxed);
        s.sumFrameMs = 0.0;
        s.sumGpuMs = 0.0;
        s.gpuSamples = 0;
        if (s.funcStats)
        {
            for (uint32_t i = 0; i < s.tableSlotCount; ++i)
            {
                s.funcStats[i].calls.store(0, std::memory_order_relaxed);
                s.funcStats[i].inclusiveNs.store(0, std::memory_order_relaxed);
                s.funcStats[i].selfNs.store(0, std::memory_order_relaxed);
                s.funcStats[i].maxNs.store(0, std::memory_order_relaxed);
                s.funcStats[i].topCallerPc.store(0, std::memory_order_relaxed);
            }
        }
        s.callerEdges.clear();
        s.activePcHist.clear();
        s.schedPcHist.clear();
        s.missingFuncs.clear();
        s.nativeEeStats.clear();
        for (auto &a : s.eeWaitCount) a.store(0, std::memory_order_relaxed);
        for (auto &a : s.eeWaitNs) a.store(0, std::memory_order_relaxed);
        for (auto &a : s.hostWaitCount) a.store(0, std::memory_order_relaxed);
        for (auto &a : s.hostWaitNs) a.store(0, std::memory_order_relaxed);
        s.waitById.clear();
        s.vuStats.clear();
        s.uncompiledVu.clear();
        s.vu1CacheHits.store(0, std::memory_order_relaxed);
        s.vu1CacheMisses.store(0, std::memory_order_relaxed);
        s.vu0CacheHits.store(0, std::memory_order_relaxed);
        s.vu0CacheMisses.store(0, std::memory_order_relaxed);
        s.vuBinsSaved.store(0, std::memory_order_relaxed);
        for (auto &a : s.dmaCount) a.store(0, std::memory_order_relaxed);
        for (auto &a : s.dmaBytes) a.store(0, std::memory_order_relaxed);
        for (auto &a : s.dmaMaxBytes) a.store(0, std::memory_order_relaxed);
        for (auto &a : s.dmaStallNs) a.store(0, std::memory_order_relaxed);
        for (auto &a : s.vifOpCount) a.store(0, std::memory_order_relaxed);
        for (auto &a : s.vifOpBytes) a.store(0, std::memory_order_relaxed);
        for (auto &a : s.vifUnpackSimd) a.store(0, std::memory_order_relaxed);
        for (auto &a : s.vifUnpackScalar) a.store(0, std::memory_order_relaxed);
        for (auto &a : s.vifQueueBuckets) a.store(0, std::memory_order_relaxed);
        s.vifQueueMaxDepth.store(0, std::memory_order_relaxed);
        s.vifZeroCopyDetachCount.store(0, std::memory_order_relaxed);
        s.vifZeroCopyDetachBytes.store(0, std::memory_order_relaxed);
        s.iopModules.clear();
        s.iopMissingImports.clear();
        s.iopSteps.store(0, std::memory_order_relaxed);
        s.iopStepNs.store(0, std::memory_order_relaxed);
        s.iopJoinWaitCount.store(0, std::memory_order_relaxed);
        s.iopJoinWaitNs.store(0, std::memory_order_relaxed);
        s.iopJoinWaitMaxNs.store(0, std::memory_order_relaxed);
        s.cdvdReadCount.store(0, std::memory_order_relaxed);
        s.cdvdReadBytes.store(0, std::memory_order_relaxed);
        s.cdvdReadNs.store(0, std::memory_order_relaxed);
        s.cdvdReadMaxNs.store(0, std::memory_order_relaxed);
        s.mcOpCount.store(0, std::memory_order_relaxed);
        s.mcOpNs.store(0, std::memory_order_relaxed);
        s.mcOpMaxNs.store(0, std::memory_order_relaxed);
        s.audioCallbacks.store(0, std::memory_order_relaxed);
        s.audioFrames.store(0, std::memory_order_relaxed);
        s.audioTotalNs.store(0, std::memory_order_relaxed);
        s.audioMaxNs.store(0, std::memory_order_relaxed);
        s.audioUnderruns.store(0, std::memory_order_relaxed);
        s.audioOverruns.store(0, std::memory_order_relaxed);
        s.audioFillMin.store(100.0f, std::memory_order_relaxed);
        s.audioFillMax.store(0.0f, std::memory_order_relaxed);
        s.audioFillSum = 0.0;
        s.audioRatioMin.store(10.0f, std::memory_order_relaxed);
        s.audioRatioMax.store(0.0f, std::memory_order_relaxed);
        s.inCutscene.store(0, std::memory_order_relaxed);
        s.audioSubmits.store(0, std::memory_order_relaxed);
        s.audioSubmitZeroPeak.store(0, std::memory_order_relaxed);
        s.audioSubmitMaxGapMs.store(0, std::memory_order_relaxed);
        s.audioSubmitGaps150ms.store(0, std::memory_order_relaxed);
        s.audioInSilenceFrames.store(0, std::memory_order_relaxed);
        s.audioInSilenceMaxMs.store(0, std::memory_order_relaxed);
        s.audioOutSilenceFrames.store(0, std::memory_order_relaxed);
        s.audioOutSilenceMaxMs.store(0, std::memory_order_relaxed);
        s.audioDropoutEvents.store(0, std::memory_order_relaxed);
        s.audioDropoutInCutscene.store(0, std::memory_order_relaxed);
        s.audioOutInDropout.store(false, std::memory_order_relaxed);
        s.audioInSilenceReported.store(false, std::memory_order_relaxed);
        s.audioLastOutPeak.store(0, std::memory_order_relaxed);
        s.audioLastQueued.store(0, std::memory_order_relaxed);
        s.audioLastPrimed.store(0, std::memory_order_relaxed);
        s.audioLastMuted.store(0, std::memory_order_relaxed);
        s.esp07SkippedTotal.store(0, std::memory_order_relaxed);
        s.smokeFilteredTotal.store(0, std::memory_order_relaxed);
        s.anomalies.clear();
        s.anomalyDedupIdx.clear();
        s.totalAnomalyEvents.store(0, std::memory_order_relaxed);
        s.frameAnomalyFlags.store(0, std::memory_order_relaxed);
        s.secAnomalies.store(0, std::memory_order_relaxed);
        s.threads.clear();
        s.timeSeries.clear();
        s.lastProcTicks = 0;
        s.procCpuSum = 0.0f;
        s.procCpuSamples = 0;
        s.procCpuMax = 0.0f;
        s.minfltTotal = 0;
        s.majfltTotal = 0;
        s.lastMinflt = 0;
        s.lastMajflt = 0;
        s.minFreqKhz.fill(0);
        s.maxFreqKhz.fill(0);
        s.autoExportFired.store(false, std::memory_order_relaxed);
        if (s.gsReset)
            s.gsReset();
    }

    void recordMissingGuestFunc(uint32_t targetPc, uint32_t sourcePc, uint32_t kind, bool spun)
    {
        if (!active())
            return;
        ProfilerState &s = state();
        std::lock_guard<std::mutex> lk(s.mapMutex);
        auto &e = s.missingFuncs[targetPc];
        const bool isNew = (e.hits == 0);
        e.targetPc = targetPc;
        if (e.sourcePc == 0u) e.sourcePc = sourcePc;
        e.kind = kind;
        e.hits++;
        e.spun = e.spun || spun;
        if (isNew || spun)
        {
            char msg[128];
            std::snprintf(msg, sizeof(msg), "Missing guest fn 0x%08X from 0x%08X (kind=%u%s)",
                          targetPc, sourcePc, kind, spun ? ", SPINNING" : "");
            recordAnomaly(spun ? kSevError : kSevWarn, kAnomMissingGuestFunc, targetPc, e.hits, msg);
        }
    }

    void recordNativeEeCall(uint32_t address, const char *name, const char *subsys, uint64_t ns, bool accepted)
    {
        if (!active())
            return;
        ProfilerState &s = state();
        std::unique_lock<std::mutex> lk(s.mapMutex, std::try_to_lock);
        if (!lk.owns_lock())
            return;
        NativeEeEntry &e = s.nativeEeStats[address];
        if (e.address == 0u)
        {
            e.address = address;
            e.name = name ? name : "?";
            e.subsys = subsys ? subsys : "?";
        }
        e.calls++;
        if (!accepted)
            e.declines++;
        e.totalNs += ns;
        if (ns > e.maxNs)
            e.maxNs = ns;
    }

    void recordEeWait(int32_t tid, int32_t reason, int32_t waitId, uint64_t ns)
    {
        (void)tid;
        if (!active())
            return;
        ProfilerState &s = state();
        const size_t r = static_cast<size_t>((reason >= 0 && reason < static_cast<int32_t>(kMaxWaitReasons)) ? reason : 0);
        s.eeWaitCount[r].fetch_add(1u, std::memory_order_relaxed);
        s.eeWaitNs[r].fetch_add(ns, std::memory_order_relaxed);
        if (ns >= 50000u)
        {
            std::unique_lock<std::mutex> lk(s.mapMutex, std::try_to_lock);
            if (lk.owns_lock() && s.waitById.size() < 256u)
            {
                const uint64_t key = (static_cast<uint64_t>(r) << 32) | static_cast<uint32_t>(waitId);
                auto &p = s.waitById[key];
                p.first++;
                p.second += ns;
            }
        }
    }

    void recordEeIdleSkip(uint64_t skippedCycles)
    {
        if (!active())
            return;
        ProfilerState &s = state();
        s.totalEeIdleSkips.fetch_add(1u, std::memory_order_relaxed);
        s.totalSkippedCycles.fetch_add(skippedCycles, std::memory_order_relaxed);
    }

    void recordHostWait(uint8_t reason, uint64_t ns)
    {
        if (!active())
            return;
        ProfilerState &s = state();
        const size_t r = (reason < kMaxHostWaitReasons) ? reason : 0u;
        s.hostWaitCount[r].fetch_add(1u, std::memory_order_relaxed);
        s.hostWaitNs[r].fetch_add(ns, std::memory_order_relaxed);
    }

    struct LocalVuEntry
    {
        uint64_t key = 0;
        bool used = false;
        bool isVu1 = true;
        uint64_t hash = 0;
        uint32_t entryPc = 0;
        uint64_t nativeCalls = 0;
        uint64_t aotCalls = 0;
        uint64_t interpCalls = 0;
        uint64_t fallbackCalls = 0;
        uint64_t totalNs = 0;
        uint64_t maxNs = 0;
        uint64_t xgkicks = 0;
        uint64_t xgkickBytes = 0;
        uint64_t declines[16]{};
    };

    struct LocalVuCache
    {
        static constexpr size_t kSlots = 32u;
        LocalVuEntry slots[kSlots]{};
        uint32_t pending = 0u;
        uint64_t lastFlushNs = 0u;

        void flush(ProfilerState &s)
        {
            if (pending == 0u)
                return;
            std::unique_lock<std::mutex> lk(s.mapMutex, std::try_to_lock);
            if (!lk.owns_lock())
                return;
            for (auto &le : slots)
            {
                if (!le.used)
                    continue;
                if (s.vuStats.size() >= 512u && !s.vuStats.count(le.key))
                {
                    le = {};
                    continue;
                }
                VuImageEntry &e = s.vuStats[le.key];
                e.isVu1 = le.isVu1;
                e.hash = le.hash;
                e.entryPc = le.entryPc;
                e.nativeCalls += le.nativeCalls;
                e.aotCalls += le.aotCalls;
                e.interpCalls += le.interpCalls;
                e.fallbackCalls += le.fallbackCalls;
                e.totalNs += le.totalNs;
                if (le.maxNs > e.maxNs) e.maxNs = le.maxNs;
                e.xgkicks += le.xgkicks;
                e.xgkickBytes += le.xgkickBytes;
                for (int d = 0; d < 16; ++d)
                    e.declines[d] += le.declines[d];
                le = {};
            }
            pending = 0u;
        }
    };

    thread_local LocalVuCache t_vuCache;

    void recordVuRun(bool isVu1, uint64_t imageHash, uint32_t entryPc, uint8_t mode,
                     uint8_t declineReason, uint64_t ns, uint32_t xgkicks, uint32_t xgkickBytes)
    {
        if (!active())
            return;
        ProfilerState &s = state();
        if (isVu1 && ns > 0u)
            s.frameVu1Ns.fetch_add(ns, std::memory_order_relaxed);
        const uint64_t key = imageHash ^ (static_cast<uint64_t>(entryPc) * 0x9E3779B97F4A7C15ull) ^ (isVu1 ? 1ull : 0ull);
        size_t idx = static_cast<size_t>((key ^ (key >> 16)) & (LocalVuCache::kSlots - 1u));
        LocalVuEntry *target = nullptr;
        for (size_t probe = 0; probe < 4u; ++probe)
        {
            LocalVuEntry &cand = t_vuCache.slots[(idx + probe) & (LocalVuCache::kSlots - 1u)];
            if (!cand.used || cand.key == key)
            {
                target = &cand;
                break;
            }
        }
        if (!target)
        {
            t_vuCache.flush(s);
            target = &t_vuCache.slots[idx];
            if (target->used)
            {
                // Fallback direct insert under try_to_lock if cache is still full
                std::unique_lock<std::mutex> lk(s.mapMutex, std::try_to_lock);
                if (!lk.owns_lock())
                    return;
                VuImageEntry &e = s.vuStats[key];
                e.isVu1 = isVu1;
                e.hash = imageHash;
                e.entryPc = entryPc;
                if (mode == kVuModeNative) e.nativeCalls++;
                else if (mode == kVuModeAot) e.aotCalls++;
                else if (mode == kVuModeInterp) e.interpCalls++;
                else if (mode == kVuModeAotFallback) e.fallbackCalls++;
                e.totalNs += ns;
                if (ns > e.maxNs) e.maxNs = ns;
                e.xgkicks += xgkicks;
                e.xgkickBytes += xgkickBytes;
                if (declineReason != 0u && declineReason < 16u)
                    e.declines[declineReason]++;
                return;
            }
        }
        target->used = true;
        target->key = key;
        target->isVu1 = isVu1;
        target->hash = imageHash;
        target->entryPc = entryPc;
        if (mode == kVuModeNative) target->nativeCalls++;
        else if (mode == kVuModeAot) target->aotCalls++;
        else if (mode == kVuModeInterp) target->interpCalls++;
        else if (mode == kVuModeAotFallback) target->fallbackCalls++;
        target->totalNs += ns;
        if (ns > target->maxNs) target->maxNs = ns;
        target->xgkicks += xgkicks;
        target->xgkickBytes += xgkickBytes;
        if (declineReason != 0u && declineReason < 16u)
            target->declines[declineReason]++;
        if (++t_vuCache.pending >= 1024u)
            t_vuCache.flush(s);
    }

    void recordVuCacheLookup(bool isVu1, bool hit)
    {
        if (!active())
            return;
        ProfilerState &s = state();
        if (isVu1)
            (hit ? s.vu1CacheHits : s.vu1CacheMisses).fetch_add(1u, std::memory_order_relaxed);
        else
            (hit ? s.vu0CacheHits : s.vu0CacheMisses).fetch_add(1u, std::memory_order_relaxed);
    }

    void recordUncompiledVuImage(bool isVu1, uint64_t hash, const uint8_t *code, uint32_t codeSize, uint64_t interpNs)
    {
        if (!active())
            return;
        ProfilerState &s = state();
        bool saveBin = false;
        std::string binPath;
        std::string binName;
        {
            std::lock_guard<std::mutex> lk(s.mapMutex);
            auto &e = s.uncompiledVu[hash];
            const bool isNew = (e.hits == 0);
            e.isVu1 = isVu1;
            e.hash = hash;
            e.codeSize = codeSize;
            if (isNew)
                e.firstFrame = s.totalFrames.load(std::memory_order_relaxed);
            e.hits++;
            e.interpNs += interpNs;
            if (!e.binSaved && code && codeSize > 0u && codeSize <= 0x4000u &&
                (g_flags.load(std::memory_order_relaxed) & kProfFlagCaptureMissingVu1) &&
                !s.missingVuDumpDir.empty() && s.vuBinsSaved.load(std::memory_order_relaxed) < kMaxMissingVuBins)
            {
                char name[64];
                std::snprintf(name, sizeof(name), "%s_%016llx.bin", isVu1 ? "vu1" : "vu0", static_cast<unsigned long long>(hash));
                binName = name;
                binPath = s.missingVuDumpDir + "/" + name;
                e.binSaved = true;
                e.binName = name;
                s.vuBinsSaved.fetch_add(1u, std::memory_order_relaxed);
                saveBin = true;
            }
            if (isNew)
            {
                char msg[128];
                std::snprintf(msg, sizeof(msg), "Uncompiled %s image 0x%016llx (%u B, interpreter fallback)",
                              isVu1 ? "VU1" : "VU0", static_cast<unsigned long long>(hash), codeSize);
                recordAnomaly(kSevWarn, isVu1 ? kAnomUncompiledVu1 : kAnomUncompiledVu0,
                              static_cast<uint32_t>(hash & 0xFFFFFFFFu), codeSize, msg);
            }
        }
        if (saveBin)
        {
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::path(binPath).parent_path(), ec);
            if (std::FILE *fp = std::fopen(binPath.c_str(), "wb"))
            {
                std::fwrite(code, 1, codeSize, fp);
                std::fclose(fp);
            }
        }
    }

    void recordDmaTransfer(uint8_t channel, uint32_t bytes, uint64_t stallNs)
    {
        if (!active() || channel >= kMaxDmaChannels)
            return;
        ProfilerState &s = state();
        s.dmaCount[channel].fetch_add(1u, std::memory_order_relaxed);
        s.dmaBytes[channel].fetch_add(bytes, std::memory_order_relaxed);
        atomicMax(s.dmaMaxBytes[channel], bytes);
        if (stallNs > 0u)
            s.dmaStallNs[channel].fetch_add(stallNs, std::memory_order_relaxed);
    }

    void recordVifOp(uint8_t opGroup, uint32_t unpackFmt, bool simdUsed, uint32_t bytes)
    {
        if (!active())
            return;
        ProfilerState &s = state();
        const size_t g = (opGroup < kMaxVifOpGroups) ? opGroup : (kMaxVifOpGroups - 1u);
        s.vifOpCount[g].fetch_add(1u, std::memory_order_relaxed);
        s.vifOpBytes[g].fetch_add(bytes, std::memory_order_relaxed);
        if (unpackFmt < kMaxUnpackFmts)
            (simdUsed ? s.vifUnpackSimd[unpackFmt] : s.vifUnpackScalar[unpackFmt]).fetch_add(1u, std::memory_order_relaxed);
    }

    void recordAsyncVifQueue(uint32_t depth, uint32_t detachedBytes)
    {
        if (!active())
            return;
        ProfilerState &s = state();
        size_t b = 0;
        if (depth == 0u) b = 0;
        else if (depth == 1u) b = 1;
        else if (depth <= 3u) b = 2;
        else if (depth <= 7u) b = 3;
        else if (depth <= 15u) b = 4;
        else b = 5;
        s.vifQueueBuckets[b].fetch_add(1u, std::memory_order_relaxed);
        uint32_t cur = s.vifQueueMaxDepth.load(std::memory_order_relaxed);
        while (depth > cur && !s.vifQueueMaxDepth.compare_exchange_weak(cur, depth, std::memory_order_relaxed))
        {
        }
        if (detachedBytes > 0u)
        {
            s.vifZeroCopyDetachCount.fetch_add(1u, std::memory_order_relaxed);
            s.vifZeroCopyDetachBytes.fetch_add(detachedBytes, std::memory_order_relaxed);
            recordAnomaly(kSevInfo, kAnomZeroCopyDetach, depth, detachedBytes, "Zero-copy live packet detached under backpressure");
        }
    }

    void recordIopModule(const char *name, bool hle)
    {
        if (!active() || !name)
            return;
        ProfilerState &s = state();
        std::lock_guard<std::mutex> lk(s.mapMutex);
        const bool isNew = (s.iopModules.find(name) == s.iopModules.end());
        s.iopModules[name] = hle;
        if (isNew && !hle)
        {
            char msg[160];
            std::snprintf(msg, sizeof(msg), "IOP module '%s' using R3000A fallback", name);
            recordAnomaly(kSevInfo, kAnomIopFallback, 0u, 0u, msg);
        }
    }

    void recordIopMissingImport(const char *modName, uint32_t nid)
    {
        if (!active())
            return;
        ProfilerState &s = state();
        char key[128];
        std::snprintf(key, sizeof(key), "%s:0x%04X", modName ? modName : "?", nid);
        std::lock_guard<std::mutex> lk(s.mapMutex);
        const uint64_t cnt = ++s.iopMissingImports[key];
        if (cnt == 1u)
            recordAnomaly(kSevWarn, kAnomMissingIopImport, nid, 1u, key);
    }

    void recordIopStepBatch(uint64_t steps, uint64_t ns)
    {
        if (!active())
            return;
        ProfilerState &s = state();
        s.iopSteps.fetch_add(steps, std::memory_order_relaxed);
        s.iopStepNs.fetch_add(ns, std::memory_order_relaxed);
    }

    void recordIopJoinWait(uint64_t ns)
    {
        if (!active())
            return;
        ProfilerState &s = state();
        s.iopJoinWaitCount.fetch_add(1u, std::memory_order_relaxed);
        s.iopJoinWaitNs.fetch_add(ns, std::memory_order_relaxed);
        s.frameIopJoinWaitNs.fetch_add(ns, std::memory_order_relaxed);
        atomicMax(s.iopJoinWaitMaxNs, ns);
    }

    void recordCdvdRead(uint64_t ns, uint64_t bytes)
    {
        if (!active())
            return;
        ProfilerState &s = state();
        s.cdvdReadCount.fetch_add(1u, std::memory_order_relaxed);
        s.cdvdReadBytes.fetch_add(bytes, std::memory_order_relaxed);
        s.cdvdReadNs.fetch_add(ns, std::memory_order_relaxed);
        s.frameCdvdNs.fetch_add(ns, std::memory_order_relaxed);
        atomicMax(s.cdvdReadMaxNs, ns);
    }

    void recordMcOp(uint32_t op, uint64_t ns)
    {
        (void)op;
        if (!active())
            return;
        ProfilerState &s = state();
        s.mcOpCount.fetch_add(1u, std::memory_order_relaxed);
        s.mcOpNs.fetch_add(ns, std::memory_order_relaxed);
        s.frameMcNs.fetch_add(ns, std::memory_order_relaxed);
        atomicMax(s.mcOpMaxNs, ns);
    }

    void recordAudioCallback(uint32_t frames, uint32_t fillPct, float rateRatio, uint64_t cbNs, bool underrun, bool overrun)
    {
        if (!active())
            return;
        ProfilerState &s = state();
        s.audioCallbacks.fetch_add(1u, std::memory_order_relaxed);
        s.audioFrames.fetch_add(frames, std::memory_order_relaxed);
        s.audioTotalNs.fetch_add(cbNs, std::memory_order_relaxed);
        atomicMax(s.audioMaxNs, cbNs);
        atomicMinFloat(s.audioFillMin, static_cast<float>(fillPct));
        atomicMaxFloat(s.audioFillMax, static_cast<float>(fillPct));
        s.audioFillSum += static_cast<double>(fillPct);
        atomicMinFloat(s.audioRatioMin, rateRatio);
        atomicMaxFloat(s.audioRatioMax, rateRatio);
        if (underrun)
        {
            s.audioUnderruns.fetch_add(1u, std::memory_order_relaxed);
            recordAnomaly(kSevWarn, kAnomAudioUnderrun, fillPct, frames, "Audio callback underrun");
        }
        if (overrun)
        {
            s.audioOverruns.fetch_add(1u, std::memory_order_relaxed);
            recordAnomaly(kSevWarn, kAnomAudioOverrun, fillPct, frames, "Audio buffer overrun");
        }
    }

    void recordEspFilterFrame(uint32_t esp07Skipped, uint32_t smokeFiltered)
    {
        if (!active())
            return;
        ProfilerState &s = state();
        if (esp07Skipped > 0u) s.esp07SkippedTotal.fetch_add(esp07Skipped, std::memory_order_relaxed);
        if (smokeFiltered > 0u) s.smokeFilteredTotal.fetch_add(smokeFiltered, std::memory_order_relaxed);
    }

    void recordFrameEnd(const FrameRecord &inRec)
    {
        if (!active())
            return;
        ProfilerState &s = state();
        FrameRecord rec = inRec;
        rec.anomalyFlags |= s.frameAnomalyFlags.exchange(0u, std::memory_order_relaxed);
        if (rec.rssMb == 0u)
            rec.rssMb = s.rssLastMb;
        if (rec.vu1Ms <= 0.0f)
            rec.vu1Ms = static_cast<float>(s.frameVu1Ns.exchange(0u, std::memory_order_relaxed)) * 1e-6f;
        rec.cdvdReadMs = static_cast<float>(s.frameCdvdNs.exchange(0u, std::memory_order_relaxed)) * 1e-6f;
        rec.mcOpMs = static_cast<float>(s.frameMcNs.exchange(0u, std::memory_order_relaxed)) * 1e-6f;
        rec.iopJoinWaitMs = static_cast<float>(s.frameIopJoinWaitNs.exchange(0u, std::memory_order_relaxed)) * 1e-6f;
        const size_t idx = s.frameHead.fetch_add(1u, std::memory_order_relaxed) % kFrameRingCap;
        s.frameRing[idx] = rec;
        if (rec.frametimeMs >= 50.0f)
        {
            const size_t fidx = s.freezeHead.fetch_add(1u, std::memory_order_relaxed) % kFreezeRingCap;
            s.freezeRing[fidx] = rec;
        }
        s.totalFrames.fetch_add(1u, std::memory_order_relaxed);

        const int bucket = (rec.frametimeMs >= 1000.0f) ? 501
                           : (rec.frametimeMs >= 500.0f) ? 500
                           : (rec.frametimeMs < 0.0f) ? 0
                                                       : static_cast<int>(rec.frametimeMs);
        s.frameHistMs[static_cast<size_t>(bucket)].fetch_add(1u, std::memory_order_relaxed);
        atomicMaxFloat(s.worstMs, rec.frametimeMs);
        if (rec.gpuMs > 0.0f)
            s.lastGpuMs.store(rec.gpuMs, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(s.metaMutex);
            s.sumFrameMs += rec.frametimeMs;
            if (rec.gpuMs > 0.0f)
            {
                s.sumGpuMs += rec.gpuMs;
                s.gpuSamples++;
            }
        }
    }

    void recordAnomaly(uint8_t severity, uint16_t code, uint32_t pcOrKey, uint64_t value, const char *detail)
    {
        if (!active())
            return;
        ProfilerState &s = state();
        s.totalAnomalyEvents.fetch_add(1u, std::memory_order_relaxed);
        s.secAnomalies.fetch_add(1u, std::memory_order_relaxed);
        s.frameAnomalyFlags.fetch_or(1u << (code & 31u), std::memory_order_relaxed);
        bool triggerAutoExport = false;
        {
            std::lock_guard<std::mutex> lk(s.eventMutex);
            const uint64_t dedupKey = (static_cast<uint64_t>(code) << 32) | pcOrKey;
            if (severity < kSevFreeze && code != kAnomFrameDrop && code != kAnomNote)
            {
                auto it = s.anomalyDedupIdx.find(dedupKey);
                if (it != s.anomalyDedupIdx.end() && it->second < s.anomalies.size())
                {
                    AnomalyEvent &existing = s.anomalies[it->second];
                    existing.count++;
                    if (value > existing.value) existing.value = value;
                    return;
                }
            }
            if (s.anomalies.size() >= kAnomalyRingCap)
            {
                if (severity < kSevFreeze)
                    return;
                s.anomalies.erase(s.anomalies.begin());
            }
            AnomalyEvent ev{};
            ev.frame = s.totalFrames.load(std::memory_order_relaxed);
            ev.relMs = (s.startNs > 0) ? ((nowNs() - s.startNs) / 1000000LL) : 0;
            ev.severity = severity;
            ev.code = code;
            ev.pcOrKey = pcOrKey;
            ev.value = value;
            ev.count = 1;
            ev.detail = detail ? detail : "";
            const size_t pos = s.anomalies.size();
            if (severity >= kSevWarn)
            {
                constexpr size_t kEngineLogCap = 1000u;
                char lbuf[320];
                std::snprintf(lbuf, sizeof(lbuf), "[%.2fs f=%" PRIu64 " %s %s] %s",
                              static_cast<double>(ev.relMs) * 1e-3, ev.frame,
                              severityName(severity), anomalyCodeName(code), ev.detail.c_str());
                if (s.engineLogRing.size() < kEngineLogCap)
                    s.engineLogRing.emplace_back(lbuf);
                else
                {
                    s.engineLogRing[s.engineLogHead] = lbuf;
                    s.engineLogHead = (s.engineLogHead + 1u) % kEngineLogCap;
                }
            }
            s.anomalies.push_back(std::move(ev));
            if (severity < kSevFreeze && code != kAnomFrameDrop && code != kAnomNote)
                s.anomalyDedupIdx[dedupKey] = pos;
            if (severity == kSevFreeze && (g_flags.load(std::memory_order_relaxed) & kProfFlagAutoExportOnFreeze) &&
                !s.autoExportFired.exchange(true, std::memory_order_acq_rel) && s.autoExportCb)
            {
                triggerAutoExport = true;
            }
        }
        if (triggerAutoExport)
            s.autoExportCb();
    }

    void getLiveSummary(LiveSummary &out)
    {
        ProfilerState &s = state();
        out = {};
        const int64_t tNow = nowNs();
        out.elapsedSec = (s.startNs > 0 && tNow > s.startNs) ? static_cast<double>(tNow - s.startNs) * 1e-9 : 0.0;
        out.frames = s.totalFrames.load(std::memory_order_relaxed);
        out.worstMs = s.worstMs.load(std::memory_order_relaxed);
        out.lastGpuMs = s.lastGpuMs.load(std::memory_order_relaxed);
        out.pcSamples = s.totalPcSamples.load(std::memory_order_relaxed);
        out.funcCalls = s.totalFuncCalls.load(std::memory_order_relaxed);
        out.anomalies = static_cast<uint32_t>(s.totalAnomalyEvents.load(std::memory_order_relaxed));
        out.rssMb = s.rssLastMb;
        std::array<uint64_t, 502> hist{};
        uint64_t htot = 0;
        for (size_t i = 0; i < 502; ++i)
        {
            hist[i] = s.frameHistMs[i].load(std::memory_order_relaxed);
            htot += hist[i];
        }
        out.p95Ms = percentileFromHist(hist, htot, 0.95f);
        out.p99Ms = percentileFromHist(hist, htot, 0.99f);
        {
            std::lock_guard<std::mutex> lk(s.metaMutex);
            out.avgMs = (out.frames > 0u) ? static_cast<float>(s.sumFrameMs / static_cast<double>(out.frames)) : 0.0f;
        }
        {
            std::lock_guard<std::mutex> lk(s.mapMutex);
            out.missingFuncs = static_cast<uint32_t>(s.missingFuncs.size());
            for (const auto &[h, u] : s.uncompiledVu)
            {
                (void)h;
                if (u.isVu1) out.uncompiledVu1++;
                else out.uncompiledVu0++;
            }
            out.approxBytes = static_cast<uint32_t>(
                out.frames * sizeof(FrameRecord) + s.activePcHist.size() * 24 + s.vuStats.size() * 160 + s.anomalies.size() * 96);
        }
    }

    bool getLiveSummaryText(char *outBuf, size_t outSize)
    {
        if (!outBuf || outSize == 0)
            return false;
        LiveSummary ls{};
        getLiveSummary(ls);
        const char *stateStr = isEnabled() ? "ON" : "OFF (0% overhead)";
        std::snprintf(outBuf, outSize,
                      "Profiler: %s | %.1fs | Frames: %" PRIu64 " (Avg %.1f | P95 %.1f | P99 %.1f | Max %.1f ms | GPU %.1f ms)\n"
                      "PC Samples: %" PRIu64 " | Dispatched Calls: %" PRIu64 " | RSS: %u MB\n"
                      "Missing: %u EE funcs, %u VU1, %u VU0 | Anomalies: %u | ~%.0f KB",
                      stateStr, ls.elapsedSec, ls.frames, ls.avgMs, ls.p95Ms, ls.p99Ms, ls.worstMs, ls.lastGpuMs,
                      ls.pcSamples, ls.funcCalls, ls.rssMb,
                      ls.missingFuncs, ls.uncompiledVu1, ls.uncompiledVu0, ls.anomalies,
                      static_cast<double>(ls.approxBytes) / 1024.0);
        return true;
    }

    bool exportBundleToDir(const char *stagingDir,
                           const char *deviceInfoJson,
                           const char *symbolsCsvPath,
                           const char *logcatPath,
                           const char *spikeLogPath,
                           const char *crashLogPath)
    {
        if (!stagingDir || !stagingDir[0])
            return false;
        ProfilerState &s = state();
        std::error_code ec;
        const std::filesystem::path dir(stagingDir);
        std::filesystem::create_directories(dir, ec);

        const std::vector<SymbolRange> syms = loadSymbolsCsv(symbolsCsvPath);
        const std::string gsJson = [&]() -> std::string {
            uint32_t (*fn)(char *, uint32_t) = nullptr;
            {
                std::lock_guard<std::mutex> lk(s.metaMutex);
                fn = s.gsSnapshot;
            }
            if (!fn)
                return "{}";
            std::string buf(262144u, '\0');
            const uint32_t written = fn(buf.data(), static_cast<uint32_t>(buf.size()));
            buf.resize(std::min<size_t>(written, buf.size()));
            return buf.empty() ? "{}" : buf;
        }();

        // Snapshot frame histogram & rings
        std::array<uint64_t, 502> hist{};
        uint64_t htot = 0;
        for (size_t i = 0; i < 502u; ++i)
        {
            hist[i] = s.frameHistMs[i].load(std::memory_order_relaxed);
            htot += hist[i];
        }
        const float p50 = percentileFromHist(hist, htot, 0.50f);
        const float p95 = percentileFromHist(hist, htot, 0.95f);
        const float p99 = percentileFromHist(hist, htot, 0.99f);
        const float p999 = percentileFromHist(hist, htot, 0.999f);
        const uint64_t totalFrames = s.totalFrames.load(std::memory_order_relaxed);
        const float worstMs = s.worstMs.load(std::memory_order_relaxed);
        double avgMs = 0.0, avgGpuMs = 0.0;
        float procCpuAvg = 0.0f, procCpuMax = 0.0f;
        uint32_t rssStart = 0, rssPeak = 0, rssLast = 0;
        uint64_t minflt = 0, majflt = 0;
        bool cpufreqDenied = false;
        std::array<long, 8> cFreq{}, minFreq{}, maxFreq{};
        std::vector<ThreadSampleState> threadVec;
        std::vector<TimeSeriesPoint> tsVec;
        double elapsedSec = 0.0;
        {
            std::lock_guard<std::mutex> lk(s.metaMutex);
            const int64_t tNow = nowNs();
            elapsedSec = (s.startNs > 0 && tNow > s.startNs) ? static_cast<double>(tNow - s.startNs) * 1e-9 : 0.0;
            avgMs = (totalFrames > 0u) ? (s.sumFrameMs / static_cast<double>(totalFrames)) : 0.0;
            avgGpuMs = (s.gpuSamples > 0u) ? (s.sumGpuMs / static_cast<double>(s.gpuSamples)) : 0.0;
            procCpuAvg = (s.procCpuSamples > 0u) ? (s.procCpuSum / static_cast<float>(s.procCpuSamples)) : 0.0f;
            procCpuMax = s.procCpuMax;
            rssStart = s.rssStartMb;
            rssPeak = std::max(s.rssPeakMb, godhand_watchdog_get_peak_rss_mb());
            rssLast = s.rssLastMb;
            minflt = s.minfltTotal;
            majflt = s.majfltTotal;
            cpufreqDenied = s.cpufreqDenied;
            cFreq = s.curFreqKhz;
            minFreq = s.minFreqKhz;
            maxFreq = s.maxFreqKhz;
            for (const auto &[tid, st] : s.threads)
            {
                (void)tid;
                threadVec.push_back(st);
            }
            tsVec = s.timeSeries;
        }
        std::sort(threadVec.begin(), threadVec.end(), [](const ThreadSampleState &a, const ThreadSampleState &b) {
            return a.totalTicks > b.totalTicks;
        });

        // Snapshot exact function stats
        struct FuncRow
        {
            uint32_t pc = 0;
            uint64_t calls = 0;
            uint64_t inclNs = 0;
            uint64_t selfNs = 0;
            uint64_t maxNs = 0;
            uint32_t caller = 0;
            std::string name;
        };
        std::vector<FuncRow> funcRows;
        if (s.funcStats)
        {
            for (uint32_t i = 0; i < s.tableSlotCount; ++i)
            {
                const uint64_t c = s.funcStats[i].calls.load(std::memory_order_relaxed);
                if (c == 0u)
                    continue;
                FuncRow r;
                r.pc = s.tableBase + i * 4u;
                r.calls = c;
                r.inclNs = s.funcStats[i].inclusiveNs.load(std::memory_order_relaxed);
                r.selfNs = s.funcStats[i].selfNs.load(std::memory_order_relaxed);
                r.maxNs = s.funcStats[i].maxNs.load(std::memory_order_relaxed);
                r.caller = s.funcStats[i].topCallerPc.load(std::memory_order_relaxed);
                r.name = resolveSymbol(syms, r.pc);
                funcRows.push_back(std::move(r));
            }
            std::sort(funcRows.begin(), funcRows.end(), [](const FuncRow &a, const FuncRow &b) {
                return a.selfNs > b.selfNs;
            });
        }

        // Snapshot PC samples, missing funcs, natives, VU, IOP, caller edges
        std::vector<std::pair<uint32_t, uint64_t>> actSamples, schSamples;
        std::vector<std::pair<uint64_t, uint64_t>> edges;
        std::vector<MissingFuncEntry> missingVec;
        std::vector<NativeEeEntry> nativeVec;
        std::vector<VuImageEntry> vuVec;
        std::vector<UncompiledVuEntry> uncompVuVec;
        std::map<std::string, bool> iopMods;
        std::unordered_map<std::string, uint64_t> iopMiss;
        std::vector<std::pair<uint64_t, std::pair<uint64_t, uint64_t>>> waitIdVec;
        {
            std::lock_guard<std::mutex> lk(s.mapMutex);
            for (const auto &kv : s.activePcHist) actSamples.push_back(kv);
            for (const auto &kv : s.schedPcHist) schSamples.push_back(kv);
            for (const auto &kv : s.callerEdges) edges.push_back(kv);
            for (const auto &kv : s.missingFuncs) missingVec.push_back(kv.second);
            for (const auto &kv : s.nativeEeStats) nativeVec.push_back(kv.second);
            for (const auto &kv : s.vuStats) vuVec.push_back(kv.second);
            for (const auto &kv : s.uncompiledVu) uncompVuVec.push_back(kv.second);
            iopMods = s.iopModules;
            iopMiss = s.iopMissingImports;
            for (const auto &kv : s.waitById) waitIdVec.push_back(kv);
        }
        std::sort(actSamples.begin(), actSamples.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        std::sort(schSamples.begin(), schSamples.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        std::sort(edges.begin(), edges.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        std::sort(nativeVec.begin(), nativeVec.end(), [](const auto &a, const auto &b) { return a.totalNs > b.totalNs; });
        std::sort(vuVec.begin(), vuVec.end(), [](const auto &a, const auto &b) { return a.totalNs > b.totalNs; });
        std::sort(missingVec.begin(), missingVec.end(), [](const auto &a, const auto &b) { return a.hits > b.hits; });
        std::sort(waitIdVec.begin(), waitIdVec.end(), [](const auto &a, const auto &b) { return a.second.second > b.second.second; });

        // Group active PC samples by resolved function name
        std::unordered_map<std::string, uint64_t> fnSampleAgg;
        uint64_t totalActSamples = 0;
        for (const auto &[pc, cnt] : actSamples)
        {
            totalActSamples += cnt;
            std::string nm = resolveSymbol(syms, pc);
            const size_t plus = nm.find('+');
            if (plus != std::string::npos) nm.resize(plus);
            fnSampleAgg[nm] += cnt;
        }
        std::vector<std::pair<std::string, uint64_t>> fnSampleTop(fnSampleAgg.begin(), fnSampleAgg.end());
        std::sort(fnSampleTop.begin(), fnSampleTop.end(), [](const auto &a, const auto &b) { return a.second > b.second; });

        // Snapshot anomalies
        std::vector<AnomalyEvent> anomVec;
        {
            std::lock_guard<std::mutex> lk(s.eventMutex);
            anomVec = s.anomalies;
        }

        // Snapshot frame ring
        const size_t head = s.frameHead.load(std::memory_order_acquire);
        const size_t count = std::min(head, kFrameRingCap);
        const size_t start = head - count;

        // 1. Write frames.csv & permanent freeze_frames.csv (>= 50 ms)
        auto writeFrameCsv = [&](const std::filesystem::path &csvPath, const std::vector<FrameRecord> &ring, size_t ringCap, size_t ringHead) {
            if (std::FILE *f = std::fopen(csvPath.string().c_str(), "w"))
            {
                const size_t rCount = std::min(ringHead, ringCap);
                const size_t rStart = ringHead - rCount;
                std::fputs("frame,timestamp_ms,frametime_ms,present_ms,ee_work_ms,ee_idle_ms,host_wait_ms,raw_gif_ms,native_draw_ms,gpu_ms,vu1_ms,vu1_q,draw_calls,prims,render_passes,barriers,readbacks,tex_uploads,shader_compiles,shader_ms,esp07_skip,smoke_filt,audio_fill_pct,underruns,rss_mb,cdvd_read_ms,mc_op_ms,iop_join_wait_ms,top_pc,top_sym,anomaly_flags\n", f);
                for (size_t i = 0; i < rCount; ++i)
                {
                    const FrameRecord &fr = ring[(rStart + i) % ringCap];
                    const double tsMs = (s.startNs > 0 && fr.timestampNs > static_cast<uint64_t>(s.startNs))
                                            ? static_cast<double>(fr.timestampNs - static_cast<uint64_t>(s.startNs)) * 1e-6
                                            : 0.0;
                    const std::string sym = resolveSymbol(syms, fr.topGuestPc);
                    std::fprintf(f,
                                 "%" PRIu64 ",%.1f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%u,%u,%u,%u,%u,%u,%u,%u,%.2f,%u,%u,%u,%u,%u,%.2f,%.2f,%.2f,0x%08X,%s,0x%X\n",
                                 fr.frameNumber, tsMs, fr.frametimeMs, fr.presentMs, fr.eeWorkMs, fr.eeIdleMs,
                                 fr.hostWaitMs, fr.rawGifMs, fr.nativeDrawMs, fr.gpuMs, fr.vu1Ms,
                                 fr.vu1QueueDepth, fr.drawCalls, fr.prims, fr.renderPasses, fr.barriers,
                                 fr.readbacks, fr.textureUploads, fr.shaderCompiles, fr.shaderCompileMs,
                                 fr.esp07Skipped, fr.smokeFiltered, fr.audioFillPct, fr.audioUnderruns,
                                 fr.rssMb, fr.cdvdReadMs, fr.mcOpMs, fr.iopJoinWaitMs,
                                 fr.topGuestPc, sym.c_str(), fr.anomalyFlags);
                }
                std::fclose(f);
            }
        };
        writeFrameCsv(dir / "frames.csv", s.frameRing, kFrameRingCap, head);
        writeFrameCsv(dir / "freeze_frames.csv", s.freezeRing, kFreezeRingCap, s.freezeHead.load(std::memory_order_acquire));

        // 2. Write missing_items.txt
        if (std::FILE *f = std::fopen((dir / "missing_items.txt").string().c_str(), "w"))
        {
            std::fputs("=== MISSING / UNCOMPILED / DECLINED ITEMS ===\n\n", f);
            std::fprintf(f, "[1] Missing / Uncompiled EE Guest Functions (%zu unique)\n", missingVec.size());
            for (const auto &m : missingVec)
            {
                std::fprintf(f, "  PC=0x%08X (%s)  from=0x%08X (%s)  kind=%u  hits=%" PRIu64 "%s\n",
                             m.targetPc, resolveSymbol(syms, m.targetPc).c_str(),
                             m.sourcePc, resolveSymbol(syms, m.sourcePc).c_str(),
                             m.kind, m.hits, m.spun ? "  [SPINNING]" : "");
            }
            std::fprintf(f, "\n[2] Uncompiled VU1 / VU0 Microprograms (%zu unique)\n", uncompVuVec.size());
            for (const auto &u : uncompVuVec)
            {
                std::fprintf(f, "  %s hash=0x%016" PRIX64 "  size=%u  firstFrame=%" PRIu64 "  hits=%" PRIu64 "  interp=%.2f ms  bin=%s\n",
                             u.isVu1 ? "VU1" : "VU0", u.hash, u.codeSize, u.firstFrame, u.hits,
                             static_cast<double>(u.interpNs) * 1e-6, u.binSaved ? u.binName.c_str() : "not_saved");
            }
            std::fputs("\n[3] Declined Native EE Overrides\n", f);
            for (const auto &n : nativeVec)
            {
                if (n.declines == 0u) continue;
                std::fprintf(f, "  0x%08X %-28s (%s)  declines=%" PRIu64 " / %" PRIu64 " (%.1f%%)\n",
                             n.address, n.name.c_str(), n.subsys.c_str(), n.declines, n.calls,
                             n.calls ? (100.0 * n.declines / n.calls) : 0.0);
            }
            std::fprintf(f, "\n[4] Missing IOP Imports (%zu unique)\n", iopMiss.size());
            for (const auto &[k, cnt] : iopMiss)
                std::fprintf(f, "  %-36s hits=%" PRIu64 "\n", k.c_str(), cnt);
            std::fputs("\n[5] IOP Modules Using R3000A Fallback\n", f);
            for (const auto &[m, hle] : iopMods)
                if (!hle) std::fprintf(f, "  %s\n", m.c_str());
            std::fputs("\n[6] GS / Shader / Pipeline Anomalies\n", f);
            for (const auto &ev : anomVec)
            {
                if (ev.code == kAnomShaderCompile || ev.code == kAnomShaderError || ev.code == kAnomPipelineCompile || ev.code == kAnomGlError)
                    std::fprintf(f, "  [%s] frame=%" PRIu64 " key=0x%08X val=%" PRIu64 " count=%u %s\n",
                                 anomalyCodeName(ev.code), ev.frame, ev.pcOrKey, ev.value, ev.count, ev.detail.c_str());
            }
            std::fclose(f);
        }

        // 3. Write REPORT.md
        if (std::FILE *f = std::fopen((dir / "REPORT.md").string().c_str(), "w"))
        {
            const float avgFps = (avgMs > 0.01) ? static_cast<float>(1000.0 / avgMs) : 0.0f;
            std::fputs("# GodHandAndroid Deep Profile Report\n\n", f);
            std::fprintf(f, "- **Session Duration:** `%.2f s`\n", elapsedSec);
            std::fprintf(f, "- **Frames Captured:** `%" PRIu64 "` (CSV ring retains last `%zu`)\n", totalFrames, count);
            std::fprintf(f, "- **Frametime (ms):** avg `%.2f` (%.1f FPS) | p50 `%.1f` | p95 `%.1f` | p99 `%.1f` | p99.9 `%.1f` | max `%.2f`\n",
                         avgMs, avgFps, p50, p95, p99, p999, worstMs);
            std::fprintf(f, "- **GPU Hardware Frame Time (Vulkan):** avg `%.2f ms` (`%" PRIu64 "` samples)\n", avgGpuMs, s.gpuSamples);
            std::fprintf(f, "- **Process CPU:** avg `%.1f%%` | max `%.1f%%` (100%% = 1 core)\n", procCpuAvg, procCpuMax);
            std::fprintf(f, "- **Memory RSS:** start `%u MB` | last `%u MB` | peak `%u MB` | faults min=`%" PRIu64 "` maj=`%" PRIu64 "`\n",
                         rssStart, rssLast, rssPeak, minflt, majflt);
            std::fprintf(f, "- **Symbols Loaded:** `%zu` SLUS-21503 functions\n", syms.size());
            std::fprintf(f, "- **Game Hook Savings:** `esp07` blur skips=`%" PRIu64 "` | `smoke/heat-haze` filtered=`%" PRIu64 "`\n\n",
                         s.esp07SkippedTotal.load(), s.smokeFilteredTotal.load());

            std::fputs("## Device & Active Settings Snapshot\n```json\n", f);
            std::fputs(deviceInfoJson && deviceInfoJson[0] ? deviceInfoJson : "{}", f);
            std::fputs("\n```\n\n", f);

            // Auto Bottleneck Verdict
            std::fputs("## Executive Bottleneck Verdict\n", f);
            uint64_t totalHostWaitNs = 0;
            for (const auto &hw : s.hostWaitNs) totalHostWaitNs += hw.load();
            std::fprintf(f, "- **Avg CPU Frame vs GPU Frame:** CPU `%.2f ms` vs GPU `%.2f ms` (%s)\n",
                         avgMs, avgGpuMs,
                         (avgGpuMs <= 0.01) ? "GPU timestamps unavailable / GLES"
                         : (avgGpuMs > avgMs * 0.85) ? "GPU-bound or near GPU limit"
                                                     : "CPU-bound / pacing-limited");
            std::fprintf(f, "- **Total Host Waits:** `%.1f ms` across session\n", static_cast<double>(totalHostWaitNs) * 1e-6);
            std::fprintf(f, "- **Anomalies Recorded:** `%" PRIu64 "` total (`%zu` retained) | Missing EE funcs: `%zu` | Uncompiled VU: `%zu`\n",
                         s.totalAnomalyEvents.load(), anomVec.size(), missingVec.size(), uncompVuVec.size());
            {
                uint64_t skipCnt = 0, missRegs = 0, missWork = 0, missPrev = 0, missFps60 = 0;
                godhand_gs_get_idle_skip_stats(&skipCnt, &missRegs, &missWork, &missPrev, &missFps60);
                std::fprintf(f, "- **30 FPS Idle-VBlank Skip:** skipped=`%" PRIu64 "` | miss_regs=`%" PRIu64 "` | miss_work=`%" PRIu64 "` | miss_prev=`%" PRIu64 "` | miss_fps60=`%" PRIu64 "`\n",
                             skipCnt, missRegs, missWork, missPrev, missFps60);
                char ptBuf[256] = {};
                if (godhand_gs_get_pretransform_info(ptBuf, sizeof(ptBuf)) > 0u)
                    std::fprintf(f, "- **Swapchain Transform:** `%s`\n", ptBuf);
                std::fputs("\n", f);
            }

            // Threads
            std::fputs("## Per-Thread CPU Usage & Context Switches\n| Thread | TID | Avg% (ticks) | Peak% | Core | State | Vol Ctxt | NonVol Ctxt |\n|---|---:|---:|---:|---:|---|---:|---:|\n", f);
            for (size_t i = 0; i < threadVec.size() && i < 20; ++i)
            {
                const auto &t = threadVec[i];
                const double avgCpu = elapsedSec > 0.1 ? (static_cast<double>(t.totalTicks) / elapsedSec) : 0.0;
                std::fprintf(f, "| `%s` | %d | %.1f | %.1f | c%d | %c | %" PRIu64 " | %" PRIu64 " |\n",
                             t.comm.c_str(), t.tid, avgCpu, t.maxCpuPct, t.lastCpuId, t.lastState,
                             t.volCtxtDeltaTotal, t.nonVolCtxtDeltaTotal);
            }
            if (cpufreqDenied)
                std::fputs("\n*CPU frequencies: denied by SELinux policy on this device.*\n\n", f);
            else
            {
                std::fputs("\n### CPU Frequencies (MHz)\n| Core | Last | Min | Max |\n|---|---:|---:|---:|\n", f);
                for (int c = 0; c < 8; ++c)
                {
                    if (maxFreq[c] <= 0) continue;
                    std::fprintf(f, "| cpu%d | %ld | %ld | %ld |\n", c, cFreq[c] / 1000, minFreq[c] / 1000, maxFreq[c] / 1000);
                }
                std::fputs("\n", f);
            }

            // Top PC sampled functions (captures direct inner loops too!)
            std::fprintf(f, "## Top 30 EE Functions (1 kHz PC Sampling, %" PRIu64 " samples)\n| # | Function | Samples | Share %% |\n|---:|---|---:|---:|\n", totalActSamples);
            for (size_t i = 0; i < fnSampleTop.size() && i < 30; ++i)
            {
                const double pct = totalActSamples ? (100.0 * fnSampleTop[i].second / totalActSamples) : 0.0;
                std::fprintf(f, "| %zu | `%s` | %" PRIu64 " | %.2f%% |\n", i + 1, fnSampleTop[i].first.c_str(), fnSampleTop[i].second, pct);
            }
            std::fputs("\n", f);

            // Top exact dispatched functions
            if (!funcRows.empty())
            {
                std::fputs("## Top 30 Dispatched EE Functions (Exact Self Time)\n| # | Address | Name | Calls | Self ms | Incl ms | Max ms | Top Caller |\n|---:|---|---|---:|---:|---:|---:|---|\n", f);
                for (size_t i = 0; i < funcRows.size() && i < 30; ++i)
                {
                    const auto &r = funcRows[i];
                    std::fprintf(f, "| %zu | `0x%08X` | `%s` | %" PRIu64 " | %.2f | %.2f | %.3f | `%s` |\n",
                                 i + 1, r.pc, r.name.c_str(), r.calls,
                                 static_cast<double>(r.selfNs) * 1e-6,
                                 static_cast<double>(r.inclNs) * 1e-6,
                                 static_cast<double>(r.maxNs) * 1e-6,
                                 resolveSymbol(syms, r.caller).c_str());
                }
                std::fputs("\n", f);
            }

            // Native EE Overrides
            if (!nativeVec.empty())
            {
                std::fputs("## Native EE Overrides (Top 25 by Time)\n| Address | Name | Subsys | Calls | Declines | Total ms | Max ms |\n|---|---|---|---:|---:|---:|---:|\n", f);
                for (size_t i = 0; i < nativeVec.size() && i < 25; ++i)
                {
                    const auto &n = nativeVec[i];
                    std::fprintf(f, "| `0x%08X` | `%s` | `%s` | %" PRIu64 " | %" PRIu64 " | %.2f | %.3f |\n",
                                 n.address, n.name.c_str(), n.subsys.c_str(), n.calls, n.declines,
                                 static_cast<double>(n.totalNs) * 1e-6, static_cast<double>(n.maxNs) * 1e-6);
                }
                std::fputs("\n", f);
            }

            // EE Waits & Host Waits
            std::fputs("## EE Kernel Waits & Host Backpressure\n| Reason | Count | Total ms |\n|---|---:|---:|\n", f);
            for (size_t i = 0; i < kMaxWaitReasons; ++i)
            {
                const uint64_t cnt = s.eeWaitCount[i].load();
                if (!cnt) continue;
                std::fprintf(f, "| EE:%s | %" PRIu64 " | %.2f |\n", eeWaitName(static_cast<int32_t>(i)), cnt, static_cast<double>(s.eeWaitNs[i].load()) * 1e-6);
            }
            for (size_t i = 0; i < kMaxHostWaitReasons; ++i)
            {
                const uint64_t cnt = s.hostWaitCount[i].load();
                if (!cnt) continue;
                std::fprintf(f, "| Host:%s | %" PRIu64 " | %.2f |\n", hostWaitName(static_cast<uint8_t>(i)), cnt, static_cast<double>(s.hostWaitNs[i].load()) * 1e-6);
            }
            std::fprintf(f, "\n- **EE Idle Cycle Skips:** `%" PRIu64 "` skips (`%" PRIu64 "` cycles)\n\n",
                         s.totalEeIdleSkips.load(), s.totalSkippedCycles.load());

            // VU1 / VU0
            std::fputs("## VU1 / VU0 Microprograms\n", f);
            std::fprintf(f, "- **VU1 Cache:** hits=`%" PRIu64 "` misses=`%" PRIu64 "` | **VU0 Cache:** hits=`%" PRIu64 "` misses=`%" PRIu64 "`\n",
                         s.vu1CacheHits.load(), s.vu1CacheMisses.load(), s.vu0CacheHits.load(), s.vu0CacheMisses.load());
            std::fputs("| Unit | Image Hash | Entry PC | Native | AOT | Interp | Fallback | Total ms | Max ms | XGKICKs | KB |\n|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|\n", f);
            for (size_t i = 0; i < vuVec.size() && i < 30; ++i)
            {
                const auto &v = vuVec[i];
                std::fprintf(f, "| %s | `0x%016" PRIX64 "` | `0x%04X` | %" PRIu64 " | %" PRIu64 " | %" PRIu64 " | %" PRIu64 " | %.2f | %.3f | %" PRIu64 " | %.1f |\n",
                             v.isVu1 ? "VU1" : "VU0", v.hash, v.entryPc, v.nativeCalls, v.aotCalls, v.interpCalls,
                             v.fallbackCalls, static_cast<double>(v.totalNs) * 1e-6, static_cast<double>(v.maxNs) * 1e-6,
                             v.xgkicks, static_cast<double>(v.xgkickBytes) / 1024.0);
            }
            std::fputs("\n", f);

            // DMA & VIF
            std::fputs("## DMA Channels & Async VIF Queue\n| Channel | Transfers | MB | Max KB | Stall ms |\n|---|---:|---:|---:|---:|\n", f);
            for (uint8_t c = 0; c < kMaxDmaChannels; ++c)
            {
                const uint64_t cnt = s.dmaCount[c].load();
                if (!cnt) continue;
                std::fprintf(f, "| %s | %" PRIu64 " | %.2f | %.1f | %.2f |\n",
                             dmaChanName(c), cnt, static_cast<double>(s.dmaBytes[c].load()) / (1024.0 * 1024.0),
                             static_cast<double>(s.dmaMaxBytes[c].load()) / 1024.0,
                             static_cast<double>(s.dmaStallNs[c].load()) * 1e-6);
            }
            std::fprintf(f, "\n- **Async VIF Queue Max Depth:** `Q%u` | Buckets `[0, 1, 2-3, 4-7, 8-15, 16+]`: `[%" PRIu64 ", %" PRIu64 ", %" PRIu64 ", %" PRIu64 ", %" PRIu64 ", %" PRIu64 "]`\n",
                         s.vifQueueMaxDepth.load(), s.vifQueueBuckets[0].load(), s.vifQueueBuckets[1].load(),
                         s.vifQueueBuckets[2].load(), s.vifQueueBuckets[3].load(), s.vifQueueBuckets[4].load(),
                         s.vifQueueBuckets[5].load());
            std::fprintf(f, "- **Zero-Copy Detaches:** `%" PRIu64 "` (`%.2f MB` copied)\n",
                         s.vifZeroCopyDetachCount.load(), static_cast<double>(s.vifZeroCopyDetachBytes.load()) / (1024.0 * 1024.0));
            {
                uint64_t vifExecNs = 0, gifDrainNs = 0, gifPublishNs = 0, detachCopyNs = 0;
                uint64_t poolHits = 0, poolMisses = 0, queuedGifBytes = 0, ownedPoolBytes = 0;
                godhand_async_vif_get_prof_stats(&vifExecNs, &gifDrainNs, &gifPublishNs,
                                                 &detachCopyNs, &poolHits, &poolMisses,
                                                 &queuedGifBytes, &ownedPoolBytes);
                uint32_t gsPendingChunks = 0;
                uint64_t gsPendingBytes = 0;
                godhand_gs_get_queue_stats(&gsPendingChunks, &gsPendingBytes);
                bool stallActive = false;
                uint64_t stallCount = 0, stallForced = 0, stallBytes = 0, stallPeakBytes = 0;
                uint32_t stallPkts = 0;
                ps2xGsGetStallStats(&stallActive, &stallCount, &stallForced, &stallBytes, &stallPeakBytes, &stallPkts);
                std::fprintf(f, "- **VUThread Sub-Phases:** vif_exec=`%.1f ms` | gif_drain=`%.1f ms` | gif_publish=`%.1f ms` | detach_copy=`%.1f ms`\n",
                             static_cast<double>(vifExecNs) * 1e-6, static_cast<double>(gifDrainNs) * 1e-6,
                             static_cast<double>(gifPublishNs) * 1e-6, static_cast<double>(detachCopyNs) * 1e-6);
                std::fprintf(f, "- **Memory Queues & Pools:** owned_pool=`%.2f MB` (hits=%" PRIu64 ", misses=%" PRIu64 ") | gif_stage_q=`%.2f MB` | gs_pending=`%u` chunks (`%.2f MB`)\n",
                             static_cast<double>(ownedPoolBytes) / (1024.0 * 1024.0), poolHits, poolMisses,
                             static_cast<double>(queuedGifBytes) / (1024.0 * 1024.0),
                             gsPendingChunks, static_cast<double>(gsPendingBytes) / (1024.0 * 1024.0));
                std::fprintf(f, "- **GS SIGNAL Stall:** active=`%s` | stalls=`%" PRIu64 "` | forced_releases=`%" PRIu64 "` | cur=`%.2f MB` (%u pkts) | peak=`%.2f MB`\n\n",
                             stallActive ? "YES" : "no", stallCount, stallForced,
                             static_cast<double>(stallBytes) / (1024.0 * 1024.0), stallPkts,
                             static_cast<double>(stallPeakBytes) / (1024.0 * 1024.0));
            }

            // IOP & Audio
            const uint64_t acb = s.audioCallbacks.load();
            std::fputs("## IOP & Audio (SPU2 / Oboe)\n", f);
            std::fprintf(f, "- **IOP R3000A Interpreter:** `%" PRIu64 "` steps (`%.2f ms`) | Modules loaded: `%zu` | Missing imports: `%zu`\n",
                         s.iopSteps.load(), static_cast<double>(s.iopStepNs.load()) * 1e-6, iopMods.size(), iopMiss.size());
            std::fprintf(f, "- **IOP Join / Host I/O:** join_wait=`%" PRIu64 "` (`%.2f ms`, max `%.3f ms`) | cdvd_read=`%" PRIu64 "` (`%.2f MB`, `%.2f ms`, max `%.3f ms`) | mc_ops=`%" PRIu64 "` (`%.2f ms`, max `%.3f ms`)\n",
                         s.iopJoinWaitCount.load(), static_cast<double>(s.iopJoinWaitNs.load()) * 1e-6,
                         static_cast<double>(s.iopJoinWaitMaxNs.load()) * 1e-6,
                         s.cdvdReadCount.load(), static_cast<double>(s.cdvdReadBytes.load()) / (1024.0 * 1024.0),
                         static_cast<double>(s.cdvdReadNs.load()) * 1e-6, static_cast<double>(s.cdvdReadMaxNs.load()) * 1e-6,
                         s.mcOpCount.load(), static_cast<double>(s.mcOpNs.load()) * 1e-6,
                         static_cast<double>(s.mcOpMaxNs.load()) * 1e-6);
            std::fprintf(f, "- **Audio Callbacks:** `%" PRIu64 "` | Avg cb: `%.1f us` | Max cb: `%.1f us` | Fill min/avg/max: `%.0f%%/%.0f%%/%.0f%%` | Rate min/max: `%.3f/%.3f` | Underruns: `%" PRIu64 "` | Overruns: `%" PRIu64 "`\n",
                         acb, acb ? (static_cast<double>(s.audioTotalNs.load()) * 1e-3 / acb) : 0.0,
                         static_cast<double>(s.audioMaxNs.load()) * 1e-3,
                         s.audioFillMin.load(), acb ? (s.audioFillSum / acb) : 0.0, s.audioFillMax.load(),
                         s.audioRatioMin.load() > 5.0f ? 0.0f : s.audioRatioMin.load(), s.audioRatioMax.load(),
                         s.audioUnderruns.load(), s.audioOverruns.load());
            std::fprintf(f, "- **Audio Dropouts / Cutscene Audio:** submits=`%" PRIu64 "` (zero_peak=`%" PRIu64 "`) | submit_gaps>=150ms=`%" PRIu64 "` (max_gap=`%" PRIu64 " ms`) | in_silence_max=`%" PRIu64 " ms` | out_silence_max=`%" PRIu64 " ms` | dropouts>=500ms=`%" PRIu64 "` (in_cutscene=`%" PRIu64 "`) | last_state: muted=%d primed=%d queued=%u peak=%u vol=%.2f/%.2f/%.2f/%.2f\n\n",
                         s.audioSubmits.load(), s.audioSubmitZeroPeak.load(),
                         s.audioSubmitGaps150ms.load(), s.audioSubmitMaxGapMs.load(),
                         s.audioInSilenceMaxMs.load(), s.audioOutSilenceMaxMs.load(),
                         s.audioDropoutEvents.load(), s.audioDropoutInCutscene.load(),
                         s.audioLastMuted.load(), s.audioLastPrimed.load(),
                         s.audioLastQueued.load(), s.audioLastOutPeak.load(),
                         s.audioLastMaster.load(), s.audioLastBgm.load(),
                         s.audioLastVoice.load(), s.audioLastSfx.load());

            // GS / GPU / Shaders Snapshot
            std::fputs("## GS / GPU / Shaders / Render-Pass Snapshot\n```json\n", f);
            std::fputs(gsJson.c_str(), f);
            std::fputs("\n```\n\n", f);

            // Anomaly / Spike / Freeze Timeline (merged with old drop detector!)
            std::fprintf(f, "## Anomaly, Lag, Freeze & Glitch Timeline (%zu shown)\n", std::min<size_t>(anomVec.size(), 150));
            std::fputs("| Time (s) | Frame | Sev | Type | Key/PC | Value | Hits | Detail |\n|---:|---:|---|---|---|---:|---:|---|\n", f);
            const size_t aStart = anomVec.size() > 150 ? (anomVec.size() - 150) : 0;
            for (size_t i = aStart; i < anomVec.size(); ++i)
            {
                const auto &ev = anomVec[i];
                std::fprintf(f, "| %.2f | %" PRIu64 " | %s | %s | `0x%08X` | %" PRIu64 " | %u | %s |\n",
                             static_cast<double>(ev.relMs) * 1e-3, ev.frame, severityName(ev.severity),
                             anomalyCodeName(ev.code), ev.pcOrKey, ev.value, ev.count, ev.detail.c_str());
            }

            // Per-second time series
            if (!tsVec.empty())
            {
                std::fputs("\n## Per-Second Time Series\n| Sec | FPS | Avg ms | Max ms | GPU ms | EE ms | CPU% | RSS MB | VU Q | Freq MHz | Anoms |\n|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|---:|\n", f);
                for (const auto &pt : tsVec)
                {
                    std::fprintf(f, "| %u | %.1f | %.1f | %.1f | %.1f | %.1f | %.0f | %u | Q%u | %u-%u | %u |\n",
                                 pt.sec, pt.fps, pt.avgMs, pt.maxMs, pt.gpuMs, pt.eeMs, pt.procCpuPct,
                                 pt.rssMb, pt.vuQ, pt.curKhzMin, pt.curKhzMax, pt.anomalies);
                }
            }
            std::fclose(f);
        }

        // 4. Write profile_full.json
        if (std::FILE *f = std::fopen((dir / "profile_full.json").string().c_str(), "w"))
        {
            std::fputs("{\n", f);
            std::fprintf(f, "  \"elapsed_sec\": %.3f,\n", elapsedSec);
            std::fprintf(f, "  \"frames_total\": %" PRIu64 ",\n", totalFrames);
            std::fprintf(f, "  \"frametime_ms\": {\"avg\": %.3f, \"p50\": %.1f, \"p95\": %.1f, \"p99\": %.1f, \"p999\": %.1f, \"max\": %.3f},\n",
                         avgMs, p50, p95, p99, p999, worstMs);
            std::fprintf(f, "  \"gpu_avg_ms\": %.3f,\n", avgGpuMs);
            std::fprintf(f, "  \"cpu_proc_pct\": {\"avg\": %.2f, \"max\": %.2f},\n", procCpuAvg, procCpuMax);
            std::fprintf(f, "  \"rss_mb\": {\"start\": %u, \"last\": %u, \"peak\": %u, \"minflt\": %" PRIu64 ", \"majflt\": %" PRIu64 "},\n",
                         rssStart, rssLast, rssPeak, minflt, majflt);
            std::fprintf(f, "  \"hook_savings\": {\"esp07_skipped\": %" PRIu64 ", \"smoke_filtered\": %" PRIu64 "},\n",
                         s.esp07SkippedTotal.load(), s.smokeFilteredTotal.load());
            std::fprintf(f, "  \"iop_io\": {\"join_wait_cnt\": %" PRIu64 ", \"join_wait_ms\": %.3f, \"join_wait_max_ms\": %.3f, \"cdvd_read_cnt\": %" PRIu64 ", \"cdvd_read_bytes\": %" PRIu64 ", \"cdvd_read_ms\": %.3f, \"cdvd_read_max_ms\": %.3f, \"mc_op_cnt\": %" PRIu64 ", \"mc_op_ms\": %.3f, \"mc_op_max_ms\": %.3f},\n",
                         s.iopJoinWaitCount.load(), static_cast<double>(s.iopJoinWaitNs.load()) * 1e-6,
                         static_cast<double>(s.iopJoinWaitMaxNs.load()) * 1e-6,
                         s.cdvdReadCount.load(), s.cdvdReadBytes.load(),
                         static_cast<double>(s.cdvdReadNs.load()) * 1e-6, static_cast<double>(s.cdvdReadMaxNs.load()) * 1e-6,
                         s.mcOpCount.load(), static_cast<double>(s.mcOpNs.load()) * 1e-6,
                         static_cast<double>(s.mcOpMaxNs.load()) * 1e-6);
            std::fputs("  \"device\": ", f);
            std::fputs(deviceInfoJson && deviceInfoJson[0] ? deviceInfoJson : "{}", f);
            std::fputs(",\n  \"gs\": ", f);
            std::fputs(gsJson.c_str(), f);

            // Top 100 sampled functions
            std::fputs(",\n  \"top_pc_functions\": [\n", f);
            for (size_t i = 0; i < fnSampleTop.size() && i < 100; ++i)
            {
                std::fprintf(f, "%s    {\"name\": \"%s\", \"samples\": %" PRIu64 ", \"pct\": %.3f}",
                             i ? ",\n" : "", jsonEscape(fnSampleTop[i].first).c_str(), fnSampleTop[i].second,
                             totalActSamples ? (100.0 * fnSampleTop[i].second / totalActSamples) : 0.0);
            }
            std::fputs("\n  ],\n  \"top_dispatched_functions\": [\n", f);
            for (size_t i = 0; i < funcRows.size() && i < 100; ++i)
            {
                const auto &r = funcRows[i];
                std::fprintf(f, "%s    {\"pc\": \"0x%08X\", \"name\": \"%s\", \"calls\": %" PRIu64 ", \"self_ms\": %.3f, \"incl_ms\": %.3f, \"max_ms\": %.3f, \"caller\": \"0x%08X\"}",
                             i ? ",\n" : "", r.pc, jsonEscape(r.name).c_str(), r.calls,
                             static_cast<double>(r.selfNs) * 1e-6, static_cast<double>(r.inclNs) * 1e-6,
                             static_cast<double>(r.maxNs) * 1e-6, r.caller);
            }
            std::fputs("\n  ],\n  \"caller_edges\": [\n", f);
            for (size_t i = 0; i < edges.size() && i < 100; ++i)
            {
                const uint32_t from = static_cast<uint32_t>(edges[i].first >> 32);
                const uint32_t to = static_cast<uint32_t>(edges[i].first & 0xFFFFFFFFu);
                std::fprintf(f, "%s    {\"from\": \"0x%08X\", \"from_name\": \"%s\", \"to\": \"0x%08X\", \"to_name\": \"%s\", \"count\": %" PRIu64 "}",
                             i ? ",\n" : "", from, jsonEscape(resolveSymbol(syms, from)).c_str(),
                             to, jsonEscape(resolveSymbol(syms, to)).c_str(), edges[i].second);
            }
            std::fputs("\n  ],\n  \"vu_programs\": [\n", f);
            for (size_t i = 0; i < vuVec.size(); ++i)
            {
                const auto &v = vuVec[i];
                std::fprintf(f, "%s    {\"unit\": \"%s\", \"hash\": \"0x%016" PRIX64 "\", \"entry_pc\": \"0x%04X\", \"native\": %" PRIu64 ", \"aot\": %" PRIu64 ", \"interp\": %" PRIu64 ", \"fallback\": %" PRIu64 ", \"total_ms\": %.3f, \"max_ms\": %.3f, \"xgkicks\": %" PRIu64 ", \"xgkick_bytes\": %" PRIu64 "}",
                             i ? ",\n" : "", v.isVu1 ? "VU1" : "VU0", v.hash, v.entryPc,
                             v.nativeCalls, v.aotCalls, v.interpCalls, v.fallbackCalls,
                             static_cast<double>(v.totalNs) * 1e-6, static_cast<double>(v.maxNs) * 1e-6,
                             v.xgkicks, v.xgkickBytes);
            }
            std::fputs("\n  ],\n  \"missing_funcs\": [\n", f);
            for (size_t i = 0; i < missingVec.size(); ++i)
            {
                const auto &m = missingVec[i];
                std::fprintf(f, "%s    {\"pc\": \"0x%08X\", \"from\": \"0x%08X\", \"kind\": %u, \"hits\": %" PRIu64 ", \"spun\": %s}",
                             i ? ",\n" : "", m.targetPc, m.sourcePc, m.kind, m.hits, m.spun ? "true" : "false");
            }
            std::fputs("\n  ],\n  \"anomalies\": [\n", f);
            for (size_t i = 0; i < anomVec.size(); ++i)
            {
                const auto &ev = anomVec[i];
                std::fprintf(f, "%s    {\"frame\": %" PRIu64 ", \"rel_ms\": %lld, \"severity\": \"%s\", \"code\": \"%s\", \"key\": \"0x%08X\", \"value\": %" PRIu64 ", \"count\": %u, \"detail\": \"%s\"}",
                             i ? ",\n" : "", ev.frame, static_cast<long long>(ev.relMs),
                             severityName(ev.severity), anomalyCodeName(ev.code), ev.pcOrKey,
                             ev.value, ev.count, jsonEscape(ev.detail).c_str());
            }
            std::fputs("\n  ]\n}\n", f);
            std::fclose(f);
        }

        // 5. Copy persistent spike log, crash log, and logcat snapshot into staging dir
        copyFileIfPresent(spikeLogPath, dir / "session_spikes.log");
        copyFileIfPresent(crashLogPath, dir / "crash_log.txt");
        copyFileIfPresent(logcatPath, dir / "logcat.txt");
        // 5b. Write persistent boot lines + in-app circular engine_log.txt (never wraps out of logcat)
        if (std::FILE *ef = std::fopen((dir / "engine_log.txt").string().c_str(), "w"))
        {
            char ptBuf[256] = {};
            if (godhand_gs_get_pretransform_info(ptBuf, sizeof(ptBuf)) > 0u)
                std::fprintf(ef, "[boot NOTE] %s\n", ptBuf);
            std::lock_guard<std::mutex> lk(s.eventMutex);
            for (const std::string &ln : s.bootLogLines)
            {
                std::fwrite(ln.data(), 1, ln.size(), ef);
                std::fputc('\n', ef);
            }
            const size_t n = s.engineLogRing.size();
            const size_t base = (n < 1000u) ? 0u : s.engineLogHead;
            for (size_t i = 0; i < n; ++i)
            {
                const std::string &ln = s.engineLogRing[(base + i) % n];
                std::fwrite(ln.data(), 1, ln.size(), ef);
                std::fputc('\n', ef);
            }
            std::fclose(ef);
        }

        // 6. Copy any captured missing VU1/VU0 bins
        if (!s.missingVuDumpDir.empty())
        {
            const std::filesystem::path vuSrc(s.missingVuDumpDir);
            if (std::filesystem::exists(vuSrc, ec))
            {
                const std::filesystem::path vuDst = dir / "vu1_missing";
                std::filesystem::create_directories(vuDst, ec);
                for (const auto &entry : std::filesystem::directory_iterator(vuSrc, ec))
                {
                    if (entry.is_regular_file())
                        std::filesystem::copy_file(entry.path(), vuDst / entry.path().filename(),
                                                   std::filesystem::copy_options::overwrite_existing, ec);
                }
            }
        }
        return true;
    }

} // namespace godhand::deepprof

extern "C" {

void godhand_deep_prof_set_enabled(bool enabled, uint32_t flags)
{
    godhand::deepprof::setEnabled(enabled, flags);
}

bool godhand_deep_prof_is_enabled()
{
    return godhand::deepprof::isEnabled();
}

void godhand_deep_prof_reset()
{
    godhand::deepprof::reset();
}

void godhand_deep_prof_set_vu_dir(const char *dir)
{
    godhand::deepprof::setMissingVu1DumpDir(dir);
}

bool godhand_deep_prof_get_summary(char *outBuf, size_t outSize)
{
    return godhand::deepprof::getLiveSummaryText(outBuf, outSize);
}

bool godhand_deep_prof_export(const char *stagingDir,
                              const char *deviceInfoJson,
                              const char *symbolsCsvPath,
                              const char *logcatPath,
                              const char *spikeLogPath,
                              const char *crashLogPath)
{
    return godhand::deepprof::exportBundleToDir(stagingDir, deviceInfoJson, symbolsCsvPath,
                                                logcatPath, spikeLogPath, crashLogPath);
}

void godhand_deep_prof_register_table()
{
    godhand::deepprof::registerFunctionTableSnapshot();
}

void godhand_deep_prof_record_esp(uint32_t esp07Skipped, uint32_t smokeFiltered)
{
    godhand::deepprof::recordEspFilterFrame(esp07Skipped, smokeFiltered);
}

void godhand_deep_prof_record_anomaly(uint8_t severity, uint16_t code, uint32_t pcOrKey, uint64_t value, const char *detail)
{
    godhand::deepprof::recordAnomaly(severity, code, pcOrKey, value, detail);
}

void godhand_deep_prof_record_iop_module(const char *name, bool hle)
{
    godhand::deepprof::recordIopModule(name, hle);
}

void godhand_deep_prof_record_iop_missing_import(const char *modName, uint32_t nid)
{
    godhand::deepprof::recordIopMissingImport(modName, nid);
}

void godhand_deep_prof_record_iop_steps(uint64_t steps, uint64_t ns)
{
    godhand::deepprof::recordIopStepBatch(steps, ns);
}

extern "C" void kamite_spu2_log_cutscene_snapshot(const char *reason);

int godhand_deep_prof_is_active()
{
    return godhand::deepprof::active() ? 1 : 0;
}

void godhand_deep_prof_log_note(const char *line)
{
    if (!line || !*line)
        return;
    auto &s = godhand::deepprof::state();
    constexpr size_t kBootCap = 64u;
    constexpr size_t kEngineLogCap = 1000u;
    char lbuf[384];
    const int64_t relMs = (s.startNs > 0) ? ((godhand::deepprof::nowNs() - s.startNs) / 1000000LL) : 0;
    std::snprintf(lbuf, sizeof(lbuf), "[%.2fs NOTE] %s", static_cast<double>(relMs) * 1e-3, line);
    std::lock_guard<std::mutex> lk(s.eventMutex);
    if (s.bootLogLines.size() < kBootCap &&
        (std::strstr(line, "preTransform") != nullptr || std::strstr(line, "[native-audio]") != nullptr))
    {
        s.bootLogLines.emplace_back(lbuf);
    }
    if (s.engineLogRing.size() < kEngineLogCap)
        s.engineLogRing.emplace_back(lbuf);
    else
    {
        s.engineLogRing[s.engineLogHead] = lbuf;
        s.engineLogHead = (s.engineLogHead + 1u) % kEngineLogCap;
    }
}

int godhand_deep_prof_is_in_cutscene()
{
    return godhand::deepprof::state().inCutscene.load(std::memory_order_relaxed);
}

void godhand_deep_prof_set_in_cutscene(int inCutscene)
{
    auto &s = godhand::deepprof::state();
    s.inCutscene.store(inCutscene ? 1 : 0, std::memory_order_relaxed);
    if (!godhand::deepprof::active())
        return;
    kamite_spu2_log_cutscene_snapshot(inCutscene ? "cutscene_enter" : "cutscene_exit");
    godhand::deepprof::recordAnomaly(
        godhand::deepprof::kSevInfo,
        godhand::deepprof::kAnomNote,
        inCutscene ? 1u : 0u,
        0u,
        inCutscene ? "CUTSCENE_ENTER (kEvent=1)" : "CUTSCENE_EXIT (kEvent=0)");
}

void godhand_deep_prof_record_audio_submit(uint32_t frames, uint32_t peakAbs, uint64_t gapMs, uint32_t queuedSamples)
{
    if (!godhand::deepprof::active())
        return;
    auto &s = godhand::deepprof::state();
    s.audioSubmits.fetch_add(1u, std::memory_order_relaxed);
    s.audioLastQueued.store(queuedSamples, std::memory_order_relaxed);
    godhand::deepprof::atomicMax(s.audioSubmitMaxGapMs, gapMs);
    const int cs = s.inCutscene.load(std::memory_order_relaxed);
    if (gapMs >= 150u)
    {
        s.audioSubmitGaps150ms.fetch_add(1u, std::memory_order_relaxed);
        char detail[160];
        std::snprintf(detail, sizeof(detail),
                      "AUDIO_SUBMIT_GAP %llums cutscene=%d queued=%u (SPU2/CRI stopped feeding PCM)",
                      static_cast<unsigned long long>(gapMs), cs, queuedSamples);
        godhand::deepprof::recordAnomaly(godhand::deepprof::kSevWarn, godhand::deepprof::kAnomAudioUnderrun,
                                         static_cast<uint32_t>(gapMs), queuedSamples, detail);
    }
    if (peakAbs <= 1u)
    {
        s.audioSubmitZeroPeak.fetch_add(1u, std::memory_order_relaxed);
        const uint64_t silFrames = s.audioInSilenceFrames.fetch_add(frames, std::memory_order_relaxed) + frames;
        const uint64_t silMs = silFrames / 48u;
        godhand::deepprof::atomicMax(s.audioInSilenceMaxMs, silMs);
        if (silMs >= 500u && !s.audioInSilenceReported.exchange(true, std::memory_order_acq_rel))
        {
            if (cs != 0)
                kamite_spu2_log_cutscene_snapshot("cutscene_producer_silence");
            char detail[160];
            std::snprintf(detail, sizeof(detail),
                          "AUDIO_PRODUCER_SILENCE >=%llums cutscene=%d queued=%u (SPU2/CRI outputting zeros)",
                          static_cast<unsigned long long>(silMs), cs, queuedSamples);
            godhand::deepprof::recordAnomaly(godhand::deepprof::kSevWarn, godhand::deepprof::kAnomNote,
                                             static_cast<uint32_t>(silMs), queuedSamples, detail);
        }
    }
    else
    {
        s.audioInSilenceFrames.store(0u, std::memory_order_relaxed);
        s.audioInSilenceReported.store(false, std::memory_order_relaxed);
    }
}

void godhand_deep_prof_record_audio_output_state(
    uint32_t frames, uint32_t peakAbs, uint32_t queuedSamples,
    int primed, int muted, float master, float bgm, float voice, float sfx)
{
    if (!godhand::deepprof::active())
        return;
    auto &s = godhand::deepprof::state();
    s.audioLastOutPeak.store(peakAbs, std::memory_order_relaxed);
    s.audioLastQueued.store(queuedSamples, std::memory_order_relaxed);
    s.audioLastPrimed.store(primed, std::memory_order_relaxed);
    s.audioLastMuted.store(muted, std::memory_order_relaxed);
    s.audioLastMaster.store(master, std::memory_order_relaxed);
    s.audioLastBgm.store(bgm, std::memory_order_relaxed);
    s.audioLastVoice.store(voice, std::memory_order_relaxed);
    s.audioLastSfx.store(sfx, std::memory_order_relaxed);
    const int cs = s.inCutscene.load(std::memory_order_relaxed);
    if (peakAbs <= 1u)
    {
        const uint64_t silFrames = s.audioOutSilenceFrames.fetch_add(frames, std::memory_order_relaxed) + frames;
        const uint64_t silMs = silFrames / 48u;
        godhand::deepprof::atomicMax(s.audioOutSilenceMaxMs, silMs);
        if (silMs >= 500u && !s.audioOutInDropout.exchange(true, std::memory_order_acq_rel))
        {
            s.audioDropoutEvents.fetch_add(1u, std::memory_order_relaxed);
            if (cs != 0)
                s.audioDropoutInCutscene.fetch_add(1u, std::memory_order_relaxed);
            char detail[200];
            std::snprintf(detail, sizeof(detail),
                          "AUDIO_DROPOUT_START >=%llums cutscene=%d muted=%d primed=%d queued=%u vol=%.2f/%.2f/%.2f/%.2f",
                          static_cast<unsigned long long>(silMs), cs, muted, primed, queuedSamples,
                          master, bgm, voice, sfx);
            godhand::deepprof::recordAnomaly(godhand::deepprof::kSevWarn, godhand::deepprof::kAnomNote,
                                             static_cast<uint32_t>(silMs), queuedSamples, detail);
        }
    }
    else
    {
        const uint64_t prevFrames = s.audioOutSilenceFrames.exchange(0u, std::memory_order_relaxed);
        if (s.audioOutInDropout.exchange(false, std::memory_order_acq_rel))
        {
            const uint64_t durMs = prevFrames / 48u;
            char detail[160];
            std::snprintf(detail, sizeof(detail),
                          "AUDIO_DROPOUT_END dur=%llums cutscene=%d queued=%u peak=%u",
                          static_cast<unsigned long long>(durMs), cs, queuedSamples, peakAbs);
            godhand::deepprof::recordAnomaly(godhand::deepprof::kSevInfo, godhand::deepprof::kAnomNote,
                                             static_cast<uint32_t>(durMs), queuedSamples, detail);
        }
    }
}

} // extern "C"
