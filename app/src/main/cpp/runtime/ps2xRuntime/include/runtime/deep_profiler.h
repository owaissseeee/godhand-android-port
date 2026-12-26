#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace godhand::deepprof
{
    enum ProfilerFlags : uint32_t
    {
        kProfFlagExactFuncs = 1u << 0,
        kProfFlagCaptureMissingVu1 = 1u << 1,
        kProfFlagAutoExportOnFreeze = 1u << 2,
    };

    enum HostWaitReason : uint8_t
    {
        kHostWaitUnknown = 0,
        kHostWaitVu1QueueFull = 1,
        kHostWaitZeroCopyLiveFrame = 2,
        kHostWaitGifRingFull = 3,
        kHostWaitVSyncBackpressure = 4,
        kHostWaitSwapchainFence = 5,
        kHostWaitDmaStr = 6,
    };

    enum VuExecMode : uint8_t
    {
        kVuModeNative = 0,
        kVuModeAot = 1,
        kVuModeInterp = 2,
        kVuModeAotFallback = 3,
    };

    enum AnomalySeverity : uint8_t
    {
        kSevInfo = 0,
        kSevWarn = 1,
        kSevError = 2,
        kSevFreeze = 3,
    };

    enum AnomalyCode : uint16_t
    {
        kAnomFrameDrop = 1,
        kAnomFrameFreeze = 2,
        kAnomWatchdogStall = 3,
        kAnomWatchdogResume = 4,
        kAnomVblankUnstick = 5,
        kAnomMissingGuestFunc = 6,
        kAnomUncompiledVu1 = 7,
        kAnomUncompiledVu0 = 8,
        kAnomVu1NativeDecline = 9,
        kAnomNativeEeDecline = 10,
        kAnomShaderCompile = 11,
        kAnomShaderError = 12,
        kAnomPipelineCompile = 13,
        kAnomBadClothPtr = 14,
        kAnomAudioUnderrun = 15,
        kAnomAudioOverrun = 16,
        kAnomMissingIopImport = 17,
        kAnomIopFallback = 18,
        kAnomSwapchainIssue = 19,
        kAnomDescPoolExhaust = 20,
        kAnomGlError = 21,
        kAnomSyncReadback = 22,
        kAnomZeroCopyDetach = 23,
        kAnomMemoryGrowth = 24,
        kAnomNote = 25,
    };

    struct FrameRecord
    {
        uint64_t frameNumber = 0;
        uint64_t timestampNs = 0;
        float frametimeMs = 0.0f;
        float presentMs = 0.0f;
        float eeWorkMs = 0.0f;
        float eeIdleMs = 0.0f;
        float hostWaitMs = 0.0f;
        float rawGifMs = 0.0f;
        float nativeDrawMs = 0.0f;
        float gpuMs = 0.0f;
        float vu1Ms = 0.0f;
        uint32_t vu1QueueDepth = 0;
        uint32_t drawCalls = 0;
        uint32_t prims = 0;
        uint32_t renderPasses = 0;
        uint32_t barriers = 0;
        uint32_t readbacks = 0;
        uint32_t textureUploads = 0;
        uint32_t shaderCompiles = 0;
        float shaderCompileMs = 0.0f;
        uint32_t esp07Skipped = 0;
        uint32_t smokeFiltered = 0;
        uint32_t audioFillPct = 0;
        uint32_t audioUnderruns = 0;
        uint32_t rssMb = 0;
        uint32_t topGuestPc = 0;
        uint32_t anomalyFlags = 0;
        float cdvdReadMs = 0.0f;
        float mcOpMs = 0.0f;
        float iopJoinWaitMs = 0.0f;
    };

    struct LiveSummary
    {
        double elapsedSec = 0.0;
        uint64_t frames = 0;
        float avgMs = 0.0f;
        float p95Ms = 0.0f;
        float p99Ms = 0.0f;
        float worstMs = 0.0f;
        float lastGpuMs = 0.0f;
        uint64_t pcSamples = 0;
        uint64_t funcCalls = 0;
        uint32_t missingFuncs = 0;
        uint32_t uncompiledVu1 = 0;
        uint32_t uncompiledVu0 = 0;
        uint32_t shaderMisses = 0;
        uint32_t anomalies = 0;
        uint32_t rssMb = 0;
        uint32_t approxBytes = 0;
    };

    extern std::atomic<bool> g_enabled;
    extern std::atomic<uint32_t> g_flags;

    inline bool active() noexcept
    {
        return __builtin_expect(g_enabled.load(std::memory_order_relaxed), 0);
    }

    inline uint32_t flags() noexcept
    {
        return g_flags.load(std::memory_order_relaxed);
    }

    // Lifecycle
    void setEnabled(bool enabled, uint32_t flagsMask);
    bool isEnabled() noexcept;
    void reset();
    void registerFunctionTableSnapshot();
    void setMissingVu1DumpDir(const char *dir);
    void setGsSnapshotProvider(uint32_t (*fn)(char *dst, uint32_t size));
    void setGsControlProvider(void (*setEnabledFn)(int32_t enabled, uint32_t flags), void (*resetFn)());
    void setAutoExportCallback(void (*fn)());
    void getLiveSummary(LiveSummary &out);
    bool getLiveSummaryText(char *outBuf, size_t outSize);

    // EE & guest function instrumentation
    void recordMissingGuestFunc(uint32_t targetPc, uint32_t sourcePc, uint32_t kind, bool spun);
    void recordNativeEeCall(uint32_t address, const char *name, const char *subsys, uint64_t ns, bool accepted);
    void recordEeWait(int32_t tid, int32_t reason, int32_t waitId, uint64_t ns);
    void recordEeIdleSkip(uint64_t skippedCycles);
    void recordHostWait(uint8_t reason, uint64_t ns);

    // VU1 / VU0
    void recordVuRun(bool isVu1, uint64_t imageHash, uint32_t entryPc, uint8_t mode,
                     uint8_t declineReason, uint64_t ns, uint32_t xgkicks, uint32_t xgkickBytes);
    void recordVuCacheLookup(bool isVu1, bool hit);
    void recordUncompiledVuImage(bool isVu1, uint64_t hash, const uint8_t *code, uint32_t codeSize, uint64_t interpNs);

    // VIF / DMA / Async queue
    void recordDmaTransfer(uint8_t channel, uint32_t bytes, uint64_t stallNs);
    void recordVifOp(uint8_t opGroup, uint32_t unpackFmt, bool simdUsed, uint32_t bytes);
    void recordAsyncVifQueue(uint32_t depth, uint32_t detachedBytes);

    // IOP & Audio
    void recordIopModule(const char *name, bool hle);
    void recordIopMissingImport(const char *modName, uint32_t nid);
    void recordIopStepBatch(uint64_t steps, uint64_t ns);
    void recordIopJoinWait(uint64_t ns);
    void recordCdvdRead(uint64_t ns, uint64_t bytes);
    void recordMcOp(uint32_t op, uint64_t ns);
    void recordAudioCallback(uint32_t frames, uint32_t fillPct, float rateRatio, uint64_t cbNs, bool underrun, bool overrun);

    // Game-specific hook counters
    void recordEspFilterFrame(uint32_t esp07Skipped, uint32_t smokeFiltered);

    // Frame & merged spike/freeze/anomaly log
    void recordFrameEnd(const FrameRecord &rec);
    void recordAnomaly(uint8_t severity, uint16_t code, uint32_t pcOrKey, uint64_t value, const char *detail);

    // Full export (writes REPORT.md, profile_full.json, frames.csv, missing_items.txt, optional vu1_missing/*.bin)
    bool exportBundleToDir(const char *stagingDir,
                           const char *deviceInfoJson,
                           const char *symbolsCsvPath,
                           const char *logcatPath,
                           const char *spikeLogPath,
                           const char *crashLogPath);

} // namespace godhand::deepprof

extern "C" {
void godhand_deep_prof_set_enabled(bool enabled, uint32_t flags);
bool godhand_deep_prof_is_enabled();
void godhand_deep_prof_reset();
bool godhand_deep_prof_get_summary(char *outBuf, size_t outSize);
bool godhand_deep_prof_export(const char *stagingDir,
                              const char *deviceInfoJson,
                              const char *symbolsCsvPath,
                              const char *logcatPath,
                              const char *spikeLogPath,
                              const char *crashLogPath);
void godhand_deep_prof_register_table();
void godhand_deep_prof_record_esp(uint32_t esp07Skipped, uint32_t smokeFiltered);
void godhand_deep_prof_record_anomaly(uint8_t severity, uint16_t code, uint32_t pcOrKey, uint64_t value, const char *detail);
void godhand_deep_prof_record_iop_module(const char *name, bool hle);
void godhand_deep_prof_record_iop_missing_import(const char *modName, uint32_t nid);
void godhand_deep_prof_record_iop_steps(uint64_t steps, uint64_t ns);
}

