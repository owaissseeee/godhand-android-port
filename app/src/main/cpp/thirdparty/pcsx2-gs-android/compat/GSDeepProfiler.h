#pragma once

#include <atomic>
#include <cstdint>

namespace pcsx2gs::prof
{
    enum PhaseBucket : uint8_t
    {
        kPhaseRenderHw = 0,
        kPhaseBeginPresent = 1,
        kPhaseQueueSubmit = 2,
        kPhasePresent = 3,
        kPhaseTexUpload = 4,
        kPhaseReadback = 5,
        kPhasePostFx = 6,
        kPhaseAcquireNextImage = 7,
        kPhaseCount = 8,
    };

    enum RpBreakReason : uint8_t
    {
        kRpTfx = 0,
        kRpRtFeedback = 1,
        kRpStretchRect = 2,
        kRpPrimIdSetup = 3,
        kRpPresent = 4,
        kRpDescPoolExhaust = 5,
        kRpReadbackFlush = 6,
        kRpReasonCount = 7,
    };

    extern std::atomic<bool> g_enabled;
    extern std::atomic<uint32_t> g_flags;

    inline bool active() noexcept
    {
        return __builtin_expect(g_enabled.load(std::memory_order_relaxed), 0);
    }

    void setEnabled(bool enabled, uint32_t flags);
    void reset();
    void setRendererInfo(const char *api, const char *deviceName, const char *driverInfo,
                         uint32_t vendorId, uint32_t deviceId, bool fbFetch, bool timestamps,
                         bool pipeStats, bool clipCtrl, bool vsExpand);

    void recordGpuFrameMs(double ms);
    void recordPipelineStats(uint64_t vsInv, uint64_t fsInv, uint64_t clipInv, uint64_t primInv);
    void recordPhaseNs(uint8_t phase, uint64_t ns);
    void recordRenderPass(uint8_t reason, uint32_t loadOp, uint32_t storeOp);
    void recordPerfMonFrame(double drawCalls, double prims, double draws, double renderPasses,
                            double barriers, double readbacks, double texCopies, double texUploads,
                            double swizzle, double unswizzle, double syncPoint);

    void recordVkPipeline(uint32_t vsKey, uint64_t psHi, uint64_t psLo, bool rtFeedback,
                          bool date, bool cacheHit, uint64_t compileNs, bool failed);
    void recordVkShaderCompile(uint32_t stage, uint64_t hashLo, uint64_t compileNs, bool failed);
    void recordGlProgramCompile(uint64_t hashLo, uint64_t compileNs, bool cacheHit, bool failed);
    void recordSwapchainIssue(const char *what, int32_t code);
    void recordDescPoolExhaust();
    void recordGlError(uint32_t err);
    void recordSyncReadback(uint64_t ns);
    void recordNativeRenderDraw(bool live, uint32_t skipReason);
    void recordMemoryStats(uint64_t texSourceBytes, uint64_t texTargetBytes, uint64_t texHashBytes,
                           uint64_t vmaUsedBytes, uint64_t vmaBudgetBytes, uint64_t vmaAllocBytes);

    void getFrameDelta(float *outGpuMs, uint32_t *outDrawCalls, uint32_t *outPrims,
                       uint32_t *outRenderPasses, uint32_t *outBarriers, uint32_t *outReadbacks,
                       uint32_t *outTexUploads, uint32_t *outShaderCompiles, float *outShaderMs);

    uint32_t writeSnapshotJson(char *dst, uint32_t size);
}

