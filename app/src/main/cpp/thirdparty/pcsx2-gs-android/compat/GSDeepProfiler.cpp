#include "GSDeepProfiler.h"
#include "pcsx2gs_api.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace pcsx2gs::prof
{
    std::atomic<bool> g_enabled{false};
    std::atomic<uint32_t> g_flags{0};

    namespace
    {
        struct ShaderRow
        {
            uint32_t vsKey = 0;
            uint64_t psHi = 0;
            uint64_t psLo = 0;
            bool isGl = false;
            bool rtFeedback = false;
            bool date = false;
            bool failed = false;
            uint64_t hits = 0;
            uint64_t misses = 0;
            uint64_t compileNs = 0;
            uint64_t maxCompileNs = 0;
        };

        struct State
        {
            std::mutex mtx;
            std::string api = "Unknown";
            std::string deviceName;
            std::string driverInfo;
            uint32_t vendorId = 0;
            uint32_t deviceId = 0;
            bool fbFetch = false;
            bool timestamps = false;
            bool pipeStats = false;
            bool clipCtrl = false;
            bool vsExpand = false;

            double gpuMsSum = 0.0;
            double gpuMsMax = 0.0;
            uint64_t gpuSamples = 0;
            std::atomic<float> lastGpuMs{0.0f};

            std::atomic<uint64_t> vsInvSum{0};
            std::atomic<uint64_t> fsInvSum{0};
            std::atomic<uint64_t> clipInvSum{0};
            std::atomic<uint64_t> primInvSum{0};

            std::array<std::atomic<uint64_t>, kPhaseCount> phaseCount{};
            std::array<std::atomic<uint64_t>, kPhaseCount> phaseNs{};
            std::array<std::atomic<uint64_t>, kPhaseCount> phaseMaxNs{};

            std::array<std::atomic<uint64_t>, kRpReasonCount> rpCount{};
            std::atomic<uint64_t> rpLoadOpLoad{0};
            std::atomic<uint64_t> rpLoadOpClear{0};
            std::atomic<uint64_t> rpLoadOpDontCare{0};
            std::atomic<uint64_t> rpStoreOpStore{0};
            std::atomic<uint64_t> rpStoreOpDontCare{0};

            std::atomic<uint64_t> drawCalls{0};
            std::atomic<uint64_t> prims{0};
            std::atomic<uint64_t> draws{0};
            std::atomic<uint64_t> renderPasses{0};
            std::atomic<uint64_t> barriers{0};
            std::atomic<uint64_t> readbacks{0};
            std::atomic<uint64_t> texCopies{0};
            std::atomic<uint64_t> texUploads{0};
            std::atomic<uint64_t> swizzle{0};
            std::atomic<uint64_t> unswizzle{0};
            std::atomic<uint64_t> syncPoints{0};

            // Per-frame delta accumulators
            std::atomic<uint32_t> fDrawCalls{0};
            std::atomic<uint32_t> fPrims{0};
            std::atomic<uint32_t> fRenderPasses{0};
            std::atomic<uint32_t> fBarriers{0};
            std::atomic<uint32_t> fReadbacks{0};
            std::atomic<uint32_t> fTexUploads{0};
            std::atomic<uint32_t> fShaderCompiles{0};
            std::atomic<uint64_t> fShaderNs{0};

            std::atomic<uint64_t> vkPipeHits{0};
            std::atomic<uint64_t> vkPipeMisses{0};
            std::atomic<uint64_t> vkPipeCompileNs{0};
            std::atomic<uint64_t> vkPipeFails{0};
            std::atomic<uint64_t> vkShaderCompiles{0};
            std::atomic<uint64_t> vkShaderCompileNs{0};
            std::atomic<uint64_t> vkShaderFails{0};

            std::atomic<uint64_t> glProgHits{0};
            std::atomic<uint64_t> glProgMisses{0};
            std::atomic<uint64_t> glProgCompileNs{0};
            std::atomic<uint64_t> glProgFails{0};
            std::atomic<uint64_t> glErrors{0};
            std::atomic<uint32_t> lastGlError{0};

            std::atomic<uint64_t> swapchainIssues{0};
            std::atomic<uint64_t> descPoolExhaust{0};
            std::atomic<uint64_t> syncReadbackCount{0};
            std::atomic<uint64_t> syncReadbackNs{0};
            std::atomic<uint64_t> syncReadbackMaxNs{0};

            std::atomic<uint64_t> nativeDrawsLive{0};
            std::atomic<uint64_t> nativeDrawsFallback{0};
            std::array<std::atomic<uint64_t>, 32> nativeSkipReasons{};

            std::atomic<uint64_t> texSourceBytes{0};
            std::atomic<uint64_t> texTargetBytes{0};
            std::atomic<uint64_t> texHashBytes{0};
            std::atomic<uint64_t> texSourcePeak{0};
            std::atomic<uint64_t> texTargetPeak{0};
            std::atomic<uint64_t> vmaUsedBytes{0};
            std::atomic<uint64_t> vmaBudgetBytes{0};
            std::atomic<uint64_t> vmaAllocBytes{0};
            std::atomic<uint64_t> vmaAllocPeak{0};

            std::unordered_map<uint64_t, ShaderRow> pipelines;
            std::vector<std::string> recentEvents;
        };

        State &st()
        {
            static State s;
            return s;
        }

        void atomicMax(std::atomic<uint64_t> &target, uint64_t v) noexcept
        {
            uint64_t cur = target.load(std::memory_order_relaxed);
            while (v > cur && !target.compare_exchange_weak(cur, v, std::memory_order_relaxed))
            {
            }
        }

        const char *phaseName(uint8_t p) noexcept
        {
            static constexpr const char *kNames[kPhaseCount] = {
                "RenderHW", "BeginPresent", "QueueSubmit", "Present", "TexUpload", "Readback", "PostFX", "AcquireNextImage"};
            return p < kPhaseCount ? kNames[p] : "Other";
        }

        const char *rpReasonName(uint8_t r) noexcept
        {
            static constexpr const char *kNames[kRpReasonCount] = {
                "TFX", "RTFeedbackLoop", "StretchRect", "PrimIDSetup", "Present", "DescPoolExhaust", "ReadbackFlush"};
            return r < kRpReasonCount ? kNames[r] : "Other";
        }

        std::string jsonEscape(const std::string &s)
        {
            std::string out;
            out.reserve(s.size() + 4);
            for (unsigned char c : s)
            {
                if (c == '"') out += "\\\"";
                else if (c == '\\') out += "\\\\";
                else if (c == '\n') out += "\\n";
                else if (c >= 0x20u) out.push_back(static_cast<char>(c));
            }
            return out;
        }
    } // namespace

    void setEnabled(bool enabled, uint32_t flags)
    {
        g_flags.store(flags, std::memory_order_release);
        g_enabled.store(enabled, std::memory_order_release);
    }

    void reset()
    {
        State &s = st();
        std::lock_guard<std::mutex> lk(s.mtx);
        s.gpuMsSum = 0.0;
        s.gpuMsMax = 0.0;
        s.gpuSamples = 0;
        s.lastGpuMs.store(0.0f, std::memory_order_relaxed);
        s.vsInvSum.store(0); s.fsInvSum.store(0); s.clipInvSum.store(0); s.primInvSum.store(0);
        for (auto &a : s.phaseCount) a.store(0);
        for (auto &a : s.phaseNs) a.store(0);
        for (auto &a : s.phaseMaxNs) a.store(0);
        for (auto &a : s.rpCount) a.store(0);
        s.rpLoadOpLoad.store(0); s.rpLoadOpClear.store(0); s.rpLoadOpDontCare.store(0);
        s.rpStoreOpStore.store(0); s.rpStoreOpDontCare.store(0);
        s.drawCalls.store(0); s.prims.store(0); s.draws.store(0); s.renderPasses.store(0);
        s.barriers.store(0); s.readbacks.store(0); s.texCopies.store(0); s.texUploads.store(0);
        s.swizzle.store(0); s.unswizzle.store(0); s.syncPoints.store(0);
        s.fDrawCalls.store(0); s.fPrims.store(0); s.fRenderPasses.store(0);
        s.fBarriers.store(0); s.fReadbacks.store(0); s.fTexUploads.store(0);
        s.fShaderCompiles.store(0); s.fShaderNs.store(0);
        s.vkPipeHits.store(0); s.vkPipeMisses.store(0); s.vkPipeCompileNs.store(0); s.vkPipeFails.store(0);
        s.vkShaderCompiles.store(0); s.vkShaderCompileNs.store(0); s.vkShaderFails.store(0);
        s.glProgHits.store(0); s.glProgMisses.store(0); s.glProgCompileNs.store(0); s.glProgFails.store(0);
        s.glErrors.store(0); s.lastGlError.store(0);
        s.swapchainIssues.store(0); s.descPoolExhaust.store(0);
        s.syncReadbackCount.store(0); s.syncReadbackNs.store(0); s.syncReadbackMaxNs.store(0);
        s.nativeDrawsLive.store(0); s.nativeDrawsFallback.store(0);
        for (auto &a : s.nativeSkipReasons) a.store(0);
        s.texSourceBytes.store(0); s.texTargetBytes.store(0); s.texHashBytes.store(0);
        s.texSourcePeak.store(0); s.texTargetPeak.store(0);
        s.vmaUsedBytes.store(0); s.vmaBudgetBytes.store(0);
        s.vmaAllocBytes.store(0); s.vmaAllocPeak.store(0);
        s.pipelines.clear();
        s.recentEvents.clear();
    }

    void setRendererInfo(const char *api, const char *deviceName, const char *driverInfo,
                         uint32_t vendorId, uint32_t deviceId, bool fbFetch, bool timestamps,
                         bool pipeStats, bool clipCtrl, bool vsExpand)
    {
        State &s = st();
        std::lock_guard<std::mutex> lk(s.mtx);
        s.api = api ? api : "Unknown";
        s.deviceName = deviceName ? deviceName : "";
        s.driverInfo = driverInfo ? driverInfo : "";
        s.vendorId = vendorId;
        s.deviceId = deviceId;
        s.fbFetch = fbFetch;
        s.timestamps = timestamps;
        s.pipeStats = pipeStats;
        s.clipCtrl = clipCtrl;
        s.vsExpand = vsExpand;
    }

    void recordGpuFrameMs(double ms)
    {
        if (!active() || ms <= 0.0 || ms > 5000.0)
            return;
        State &s = st();
        s.lastGpuMs.store(static_cast<float>(ms), std::memory_order_relaxed);
        std::unique_lock<std::mutex> lk(s.mtx, std::try_to_lock);
        if (!lk.owns_lock())
            return;
        s.gpuMsSum += ms;
        s.gpuSamples++;
        if (ms > s.gpuMsMax)
            s.gpuMsMax = ms;
    }

    void recordPipelineStats(uint64_t vsInv, uint64_t fsInv, uint64_t clipInv, uint64_t primInv)
    {
        if (!active())
            return;
        State &s = st();
        s.vsInvSum.fetch_add(vsInv, std::memory_order_relaxed);
        s.fsInvSum.fetch_add(fsInv, std::memory_order_relaxed);
        s.clipInvSum.fetch_add(clipInv, std::memory_order_relaxed);
        s.primInvSum.fetch_add(primInv, std::memory_order_relaxed);
    }

    void recordPhaseNs(uint8_t phase, uint64_t ns)
    {
        if (!active() || phase >= kPhaseCount)
            return;
        State &s = st();
        s.phaseCount[phase].fetch_add(1u, std::memory_order_relaxed);
        s.phaseNs[phase].fetch_add(ns, std::memory_order_relaxed);
        atomicMax(s.phaseMaxNs[phase], ns);
    }

    void recordRenderPass(uint8_t reason, uint32_t loadOp, uint32_t storeOp)
    {
        if (!active())
            return;
        State &s = st();
        if (reason < kRpReasonCount)
            s.rpCount[reason].fetch_add(1u, std::memory_order_relaxed);
        if (loadOp == 0u) s.rpLoadOpLoad.fetch_add(1u, std::memory_order_relaxed);
        else if (loadOp == 1u) s.rpLoadOpClear.fetch_add(1u, std::memory_order_relaxed);
        else s.rpLoadOpDontCare.fetch_add(1u, std::memory_order_relaxed);
        if (storeOp == 0u) s.rpStoreOpStore.fetch_add(1u, std::memory_order_relaxed);
        else s.rpStoreOpDontCare.fetch_add(1u, std::memory_order_relaxed);
    }

    void recordPerfMonFrame(double drawCalls, double prims, double draws, double renderPasses,
                            double barriers, double readbacks, double texCopies, double texUploads,
                            double swizzle, double unswizzle, double syncPoint)
    {
        if (!active())
            return;
        State &s = st();
        const auto add = [](std::atomic<uint64_t> &a, double v) {
            if (v > 0.0) a.fetch_add(static_cast<uint64_t>(v), std::memory_order_relaxed);
        };
        add(s.drawCalls, drawCalls);
        add(s.prims, prims);
        add(s.draws, draws);
        add(s.renderPasses, renderPasses);
        add(s.barriers, barriers);
        add(s.readbacks, readbacks);
        add(s.texCopies, texCopies);
        add(s.texUploads, texUploads);
        add(s.swizzle, swizzle);
        add(s.unswizzle, unswizzle);
        add(s.syncPoints, syncPoint);
        s.fDrawCalls.fetch_add(static_cast<uint32_t>(std::max(0.0, drawCalls)), std::memory_order_relaxed);
        s.fPrims.fetch_add(static_cast<uint32_t>(std::max(0.0, prims)), std::memory_order_relaxed);
        s.fRenderPasses.fetch_add(static_cast<uint32_t>(std::max(0.0, renderPasses)), std::memory_order_relaxed);
        s.fBarriers.fetch_add(static_cast<uint32_t>(std::max(0.0, barriers)), std::memory_order_relaxed);
        s.fReadbacks.fetch_add(static_cast<uint32_t>(std::max(0.0, readbacks)), std::memory_order_relaxed);
        s.fTexUploads.fetch_add(static_cast<uint32_t>(std::max(0.0, texUploads)), std::memory_order_relaxed);
    }

    void recordVkPipeline(uint32_t vsKey, uint64_t psHi, uint64_t psLo, bool rtFeedback,
                          bool date, bool cacheHit, uint64_t compileNs, bool failed)
    {
        if (!active())
            return;
        State &s = st();
        if (cacheHit)
        {
            s.vkPipeHits.fetch_add(1u, std::memory_order_relaxed);
        }
        else
        {
            s.vkPipeMisses.fetch_add(1u, std::memory_order_relaxed);
            s.vkPipeCompileNs.fetch_add(compileNs, std::memory_order_relaxed);
            s.fShaderCompiles.fetch_add(1u, std::memory_order_relaxed);
            s.fShaderNs.fetch_add(compileNs, std::memory_order_relaxed);
            if (failed)
                s.vkPipeFails.fetch_add(1u, std::memory_order_relaxed);
        }
        const uint64_t key = psHi ^ (psLo * 0x9E3779B97F4A7C15ull) ^ (static_cast<uint64_t>(vsKey) << 17);
        std::unique_lock<std::mutex> lk(s.mtx, std::try_to_lock);
        if (!lk.owns_lock())
            return;
        if (s.pipelines.size() >= 1024u && !s.pipelines.count(key))
            return;
        ShaderRow &r = s.pipelines[key];
        r.vsKey = vsKey; r.psHi = psHi; r.psLo = psLo;
        r.isGl = false; r.rtFeedback = rtFeedback; r.date = date;
        r.failed = r.failed || failed;
        if (cacheHit) r.hits++;
        else
        {
            r.misses++;
            r.compileNs += compileNs;
            if (compileNs > r.maxCompileNs) r.maxCompileNs = compileNs;
            if ((compileNs >= 2000000u || failed) && s.recentEvents.size() < 256u)
            {
                char buf[192];
                std::snprintf(buf, sizeof(buf), "VK pipe %s vs=0x%08X ps=0x%016" PRIX64 "_%016" PRIX64 " fb=%d date=%d %.2f ms",
                              failed ? "FAIL" : "MISS", vsKey, psHi, psLo, rtFeedback ? 1 : 0, date ? 1 : 0,
                              static_cast<double>(compileNs) * 1e-6);
                s.recentEvents.emplace_back(buf);
            }
        }
    }

    void recordVkShaderCompile(uint32_t stage, uint64_t hashLo, uint64_t compileNs, bool failed)
    {
        if (!active())
            return;
        State &s = st();
        s.vkShaderCompiles.fetch_add(1u, std::memory_order_relaxed);
        s.vkShaderCompileNs.fetch_add(compileNs, std::memory_order_relaxed);
        s.fShaderCompiles.fetch_add(1u, std::memory_order_relaxed);
        s.fShaderNs.fetch_add(compileNs, std::memory_order_relaxed);
        if (failed)
            s.vkShaderFails.fetch_add(1u, std::memory_order_relaxed);
        if (compileNs >= 2000000u || failed)
        {
            std::unique_lock<std::mutex> lk(s.mtx, std::try_to_lock);
            if (lk.owns_lock() && s.recentEvents.size() < 256u)
            {
                char buf[160];
                std::snprintf(buf, sizeof(buf), "VK shader %s stage=%u hash=0x%016" PRIX64 " %.2f ms",
                              failed ? "FAIL" : "COMPILE", stage, hashLo, static_cast<double>(compileNs) * 1e-6);
                s.recentEvents.emplace_back(buf);
            }
        }
    }

    void recordGlProgramCompile(uint64_t hashLo, uint64_t compileNs, bool cacheHit, bool failed)
    {
        if (!active())
            return;
        State &s = st();
        if (cacheHit)
            s.glProgHits.fetch_add(1u, std::memory_order_relaxed);
        else
        {
            s.glProgMisses.fetch_add(1u, std::memory_order_relaxed);
            s.glProgCompileNs.fetch_add(compileNs, std::memory_order_relaxed);
            s.fShaderCompiles.fetch_add(1u, std::memory_order_relaxed);
            s.fShaderNs.fetch_add(compileNs, std::memory_order_relaxed);
            if (failed)
                s.glProgFails.fetch_add(1u, std::memory_order_relaxed);
        }
        std::unique_lock<std::mutex> lk(s.mtx, std::try_to_lock);
        if (!lk.owns_lock())
            return;
        if (s.pipelines.size() < 1024u || s.pipelines.count(hashLo))
        {
            ShaderRow &r = s.pipelines[hashLo];
            r.isGl = true; r.psLo = hashLo; r.failed = r.failed || failed;
            if (cacheHit) r.hits++;
            else
            {
                r.misses++;
                r.compileNs += compileNs;
                if (compileNs > r.maxCompileNs) r.maxCompileNs = compileNs;
            }
        }
        if (!cacheHit && (compileNs >= 2000000u || failed) && s.recentEvents.size() < 256u)
        {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "GL prog %s hash=0x%016" PRIX64 " %.2f ms",
                          failed ? "FAIL" : "MISS", hashLo, static_cast<double>(compileNs) * 1e-6);
            s.recentEvents.emplace_back(buf);
        }
    }

    void recordSwapchainIssue(const char *what, int32_t code)
    {
        if (!active())
            return;
        State &s = st();
        const uint64_t total = s.swapchainIssues.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (code == 1000001003 /* VK_SUBOPTIMAL_KHR */ && total > 3u)
            return;
        std::unique_lock<std::mutex> lk(s.mtx, std::try_to_lock);
        if (lk.owns_lock() && s.recentEvents.size() < 256u)
        {
            char buf[128];
            std::snprintf(buf, sizeof(buf), "Swapchain %s (code=%d)", what ? what : "issue", code);
            s.recentEvents.emplace_back(buf);
        }
    }

    void recordDescPoolExhaust()
    {
        if (!active())
            return;
        st().descPoolExhaust.fetch_add(1u, std::memory_order_relaxed);
    }

    void recordGlError(uint32_t err)
    {
        if (!active() || err == 0u)
            return;
        State &s = st();
        s.glErrors.fetch_add(1u, std::memory_order_relaxed);
        s.lastGlError.store(err, std::memory_order_relaxed);
    }

    void recordSyncReadback(uint64_t ns)
    {
        if (!active())
            return;
        State &s = st();
        s.syncReadbackCount.fetch_add(1u, std::memory_order_relaxed);
        s.syncReadbackNs.fetch_add(ns, std::memory_order_relaxed);
        atomicMax(s.syncReadbackMaxNs, ns);
    }

    void recordNativeRenderDraw(bool live, uint32_t skipReason)
    {
        if (!active())
            return;
        State &s = st();
        if (live)
            s.nativeDrawsLive.fetch_add(1u, std::memory_order_relaxed);
        else
        {
            s.nativeDrawsFallback.fetch_add(1u, std::memory_order_relaxed);
            if (skipReason < 32u)
                s.nativeSkipReasons[skipReason].fetch_add(1u, std::memory_order_relaxed);
        }
    }

    void recordMemoryStats(uint64_t texSourceBytes, uint64_t texTargetBytes, uint64_t texHashBytes,
                           uint64_t vmaUsedBytes, uint64_t vmaBudgetBytes, uint64_t vmaAllocBytes)
    {
        if (!active())
            return;
        State &s = st();
        s.texSourceBytes.store(texSourceBytes, std::memory_order_relaxed);
        s.texTargetBytes.store(texTargetBytes, std::memory_order_relaxed);
        s.texHashBytes.store(texHashBytes, std::memory_order_relaxed);
        atomicMax(s.texSourcePeak, texSourceBytes);
        atomicMax(s.texTargetPeak, texTargetBytes);
        s.vmaUsedBytes.store(vmaUsedBytes, std::memory_order_relaxed);
        s.vmaBudgetBytes.store(vmaBudgetBytes, std::memory_order_relaxed);
        s.vmaAllocBytes.store(vmaAllocBytes, std::memory_order_relaxed);
        atomicMax(s.vmaAllocPeak, vmaAllocBytes);
    }

    void getFrameDelta(float *outGpuMs, uint32_t *outDrawCalls, uint32_t *outPrims,
                       uint32_t *outRenderPasses, uint32_t *outBarriers, uint32_t *outReadbacks,
                       uint32_t *outTexUploads, uint32_t *outShaderCompiles, float *outShaderMs)
    {
        State &s = st();
        if (outGpuMs) *outGpuMs = s.lastGpuMs.load(std::memory_order_relaxed);
        if (outDrawCalls) *outDrawCalls = s.fDrawCalls.exchange(0u, std::memory_order_relaxed);
        if (outPrims) *outPrims = s.fPrims.exchange(0u, std::memory_order_relaxed);
        if (outRenderPasses) *outRenderPasses = s.fRenderPasses.exchange(0u, std::memory_order_relaxed);
        if (outBarriers) *outBarriers = s.fBarriers.exchange(0u, std::memory_order_relaxed);
        if (outReadbacks) *outReadbacks = s.fReadbacks.exchange(0u, std::memory_order_relaxed);
        if (outTexUploads) *outTexUploads = s.fTexUploads.exchange(0u, std::memory_order_relaxed);
        if (outShaderCompiles) *outShaderCompiles = s.fShaderCompiles.exchange(0u, std::memory_order_relaxed);
        if (outShaderMs) *outShaderMs = static_cast<float>(s.fShaderNs.exchange(0u, std::memory_order_relaxed)) * 1e-6f;
    }

    uint32_t writeSnapshotJson(char *dst, uint32_t size)
    {
        if (!dst || size < 16u)
            return 0u;
        State &s = st();
        std::string api, dev, drv;
        uint32_t vid = 0, did = 0;
        bool fbf = false, ts = false, ps = false, cc = false, ve = false;
        double gpuSum = 0.0, gpuMax = 0.0;
        uint64_t gpuN = 0;
        std::vector<ShaderRow> pipes;
        std::vector<std::string> evs;
        {
            std::lock_guard<std::mutex> lk(s.mtx);
            api = s.api; dev = s.deviceName; drv = s.driverInfo;
            vid = s.vendorId; did = s.deviceId;
            fbf = s.fbFetch; ts = s.timestamps; ps = s.pipeStats; cc = s.clipCtrl; ve = s.vsExpand;
            gpuSum = s.gpuMsSum; gpuMax = s.gpuMsMax; gpuN = s.gpuSamples;
            for (const auto &kv : s.pipelines) pipes.push_back(kv.second);
            evs = s.recentEvents;
        }
        std::sort(pipes.begin(), pipes.end(), [](const ShaderRow &a, const ShaderRow &b) {
            if (a.compileNs != b.compileNs) return a.compileNs > b.compileNs;
            return a.hits > b.hits;
        });

        std::string out;
        out.reserve(8192);
        char buf[2048];
        std::snprintf(buf, sizeof(buf),
                      "{\n    \"api\": \"%s\", \"device\": \"%s\", \"driver\": \"%s\", \"vendor_id\": \"0x%X\", \"device_id\": \"0x%X\",\n"
                      "    \"features\": {\"fb_fetch\": %s, \"gpu_timestamps\": %s, \"pipeline_stats\": %s, \"clip_control\": %s, \"vs_expand\": %s},\n"
                      "    \"gpu_frame_ms\": {\"avg\": %.3f, \"max\": %.3f, \"samples\": %" PRIu64 "},\n"
                      "    \"pipeline_stats\": {\"vs\": %" PRIu64 ", \"fs\": %" PRIu64 ", \"clip\": %" PRIu64 ", \"prim\": %" PRIu64 "},\n",
                      jsonEscape(api).c_str(), jsonEscape(dev).c_str(), jsonEscape(drv).c_str(), vid, did,
                      fbf ? "true" : "false", ts ? "true" : "false", ps ? "true" : "false",
                      cc ? "true" : "false", ve ? "true" : "false",
                      gpuN ? (gpuSum / gpuN) : 0.0, gpuMax, gpuN,
                      s.vsInvSum.load(), s.fsInvSum.load(), s.clipInvSum.load(), s.primInvSum.load());
        out += buf;

        out += "    \"phases\": {";
        for (uint8_t i = 0; i < kPhaseCount; ++i)
        {
            const uint64_t cnt = s.phaseCount[i].load();
            std::snprintf(buf, sizeof(buf), "%s\"%s\": {\"count\": %" PRIu64 ", \"total_ms\": %.2f, \"max_ms\": %.3f}",
                          i ? ", " : "", phaseName(i), cnt,
                          static_cast<double>(s.phaseNs[i].load()) * 1e-6,
                          static_cast<double>(s.phaseMaxNs[i].load()) * 1e-6);
            out += buf;
        }
        out += "},\n    \"render_pass_breaks\": {";
        for (uint8_t i = 0; i < kRpReasonCount; ++i)
        {
            std::snprintf(buf, sizeof(buf), "%s\"%s\": %" PRIu64, i ? ", " : "", rpReasonName(i), s.rpCount[i].load());
            out += buf;
        }
        std::snprintf(buf, sizeof(buf),
                      "},\n    \"tbdr_ops\": {\"load\": %" PRIu64 ", \"clear\": %" PRIu64 ", \"load_dont_care\": %" PRIu64 ", \"store\": %" PRIu64 ", \"store_dont_care\": %" PRIu64 "},\n"
                      "    \"perfmon\": {\"draw_calls\": %" PRIu64 ", \"prims\": %" PRIu64 ", \"draws\": %" PRIu64 ", \"render_passes\": %" PRIu64 ", \"barriers\": %" PRIu64 ", \"readbacks\": %" PRIu64 ", \"tex_copies\": %" PRIu64 ", \"tex_uploads\": %" PRIu64 ", \"swizzle\": %" PRIu64 ", \"unswizzle\": %" PRIu64 ", \"sync_points\": %" PRIu64 "},\n"
                      "    \"shaders\": {\"vk_pipe_hits\": %" PRIu64 ", \"vk_pipe_misses\": %" PRIu64 ", \"vk_pipe_ms\": %.2f, \"vk_pipe_fails\": %" PRIu64 ", \"vk_spv_compiles\": %" PRIu64 ", \"vk_spv_ms\": %.2f, \"vk_spv_fails\": %" PRIu64 ", \"gl_hits\": %" PRIu64 ", \"gl_misses\": %" PRIu64 ", \"gl_ms\": %.2f, \"gl_fails\": %" PRIu64 ", \"gl_errors\": %" PRIu64 ", \"last_gl_error\": \"0x%X\"},\n"
                      "    \"health\": {\"swapchain_issues\": %" PRIu64 ", \"desc_pool_exhaust\": %" PRIu64 ", \"sync_readbacks\": %" PRIu64 ", \"sync_readback_ms\": %.2f, \"sync_readback_max_ms\": %.3f},\n"
                      "    \"vram_mem\": {\"tex_src_mb\": %.2f, \"tex_src_peak_mb\": %.2f, \"tex_tgt_mb\": %.2f, \"tex_tgt_peak_mb\": %.2f, \"tex_hash_mb\": %.2f, \"vma_used_mb\": %.2f, \"vma_budget_mb\": %.2f, \"vma_alloc_mb\": %.2f, \"vma_alloc_peak_mb\": %.2f},\n"
                      "    \"native_render\": {\"live_draws\": %" PRIu64 ", \"fallback_draws\": %" PRIu64 "},\n",
                      s.rpLoadOpLoad.load(), s.rpLoadOpClear.load(), s.rpLoadOpDontCare.load(),
                      s.rpStoreOpStore.load(), s.rpStoreOpDontCare.load(),
                      s.drawCalls.load(), s.prims.load(), s.draws.load(), s.renderPasses.load(),
                      s.barriers.load(), s.readbacks.load(), s.texCopies.load(), s.texUploads.load(),
                      s.swizzle.load(), s.unswizzle.load(), s.syncPoints.load(),
                      s.vkPipeHits.load(), s.vkPipeMisses.load(), static_cast<double>(s.vkPipeCompileNs.load()) * 1e-6, s.vkPipeFails.load(),
                      s.vkShaderCompiles.load(), static_cast<double>(s.vkShaderCompileNs.load()) * 1e-6, s.vkShaderFails.load(),
                      s.glProgHits.load(), s.glProgMisses.load(), static_cast<double>(s.glProgCompileNs.load()) * 1e-6, s.glProgFails.load(),
                      s.glErrors.load(), s.lastGlError.load(),
                      s.swapchainIssues.load(), s.descPoolExhaust.load(),
                      s.syncReadbackCount.load(), static_cast<double>(s.syncReadbackNs.load()) * 1e-6,
                      static_cast<double>(s.syncReadbackMaxNs.load()) * 1e-6,
                      static_cast<double>(s.texSourceBytes.load()) / (1024.0 * 1024.0),
                      static_cast<double>(s.texSourcePeak.load()) / (1024.0 * 1024.0),
                      static_cast<double>(s.texTargetBytes.load()) / (1024.0 * 1024.0),
                      static_cast<double>(s.texTargetPeak.load()) / (1024.0 * 1024.0),
                      static_cast<double>(s.texHashBytes.load()) / (1024.0 * 1024.0),
                      static_cast<double>(s.vmaUsedBytes.load()) / (1024.0 * 1024.0),
                      static_cast<double>(s.vmaBudgetBytes.load()) / (1024.0 * 1024.0),
                      static_cast<double>(s.vmaAllocBytes.load()) / (1024.0 * 1024.0),
                      static_cast<double>(s.vmaAllocPeak.load()) / (1024.0 * 1024.0),
                      s.nativeDrawsLive.load(), s.nativeDrawsFallback.load());
        out += buf;

        out += "    \"top_pipelines\": [\n";
        for (size_t i = 0; i < pipes.size() && i < 30; ++i)
        {
            const auto &r = pipes[i];
            std::snprintf(buf, sizeof(buf),
                          "%s      {\"api\": \"%s\", \"vs\": \"0x%08X\", \"ps\": \"0x%016" PRIX64 "_%016" PRIX64 "\", \"fb\": %s, \"date\": %s, \"fail\": %s, \"hits\": %" PRIu64 ", \"misses\": %" PRIu64 ", \"compile_ms\": %.3f, \"max_ms\": %.3f}",
                          i ? ",\n" : "", r.isGl ? "GL" : "VK", r.vsKey, r.psHi, r.psLo,
                          r.rtFeedback ? "true" : "false", r.date ? "true" : "false", r.failed ? "true" : "false",
                          r.hits, r.misses, static_cast<double>(r.compileNs) * 1e-6, static_cast<double>(r.maxCompileNs) * 1e-6);
            out += buf;
        }
        out += "\n    ],\n    \"shader_events\": [\n";
        for (size_t i = 0; i < evs.size() && i < 64; ++i)
        {
            std::snprintf(buf, sizeof(buf), "%s      \"%s\"", i ? ",\n" : "", jsonEscape(evs[i]).c_str());
            out += buf;
        }
        out += "\n    ]\n  }";

        const uint32_t copyLen = static_cast<uint32_t>(std::min<size_t>(out.size(), size - 1u));
        std::memcpy(dst, out.data(), copyLen);
        dst[copyLen] = '\0';
        return copyLen;
    }
} // namespace pcsx2gs::prof

#if defined(_WIN32)
#define GH_GS_EXPORT __declspec(dllexport)
#else
#define GH_GS_EXPORT __attribute__((visibility("default")))
#endif

extern "C" {

GH_GS_EXPORT void pcsx2gs_profiler_set_enabled(int32_t enabled, uint32_t flags)
{
    pcsx2gs::prof::setEnabled(enabled != 0, flags);
}

GH_GS_EXPORT void pcsx2gs_profiler_reset(void)
{
    pcsx2gs::prof::reset();
}

GH_GS_EXPORT uint32_t pcsx2gs_profiler_snapshot(char *dst, uint32_t size)
{
    return pcsx2gs::prof::writeSnapshotJson(dst, size);
}

GH_GS_EXPORT void pcsx2gs_profiler_frame_delta(
    float *outGpuMs, uint32_t *outDrawCalls, uint32_t *outPrims,
    uint32_t *outRenderPasses, uint32_t *outBarriers, uint32_t *outReadbacks,
    uint32_t *outTexUploads, uint32_t *outShaderCompiles, float *outShaderMs)
{
    pcsx2gs::prof::getFrameDelta(outGpuMs, outDrawCalls, outPrims, outRenderPasses,
                                 outBarriers, outReadbacks, outTexUploads,
                                 outShaderCompiles, outShaderMs);
}

} // extern "C"

