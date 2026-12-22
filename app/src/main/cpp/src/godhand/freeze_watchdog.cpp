 #include "godhand/freeze_watchdog.h"
#include "godhand/godhand_perf.h"
#include "godhand/hle_bindings.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"
#include "runtime/gs/gs_threaded_backend.h"
#include "runtime/performance_profiler.h"
#include "runtime/deep_profiler.h"
#include "runtime/ps2_async_vif.h"
#if defined(GODHAND_PGO_GEN)
#include <array>
#include <cerrno>
#endif

extern "C" void ps2_audio_get_stats(uint32_t *outQueuedPct, uint32_t *outUnderruns);
extern "C" const char *godhand_gs_live_stage();
extern "C" const char *godhand_vu_live_stage();
#if defined(__ANDROID__)
extern "C" bool godhand_perf_is_surface_valid();
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

#if defined(__ANDROID__)
#include <android/log.h>
#include <pthread.h>
#include <sys/resource.h>
#include <unistd.h>
#define LOG_PERF(fmt, ...) __android_log_print(ANDROID_LOG_INFO, "GodHandPerf", fmt, ##__VA_ARGS__)
#define LOG_FREEZE(fmt, ...) __android_log_print(ANDROID_LOG_ERROR, "GodHandFreeze", fmt, ##__VA_ARGS__)
#define LOG_FREEZE_WARN(fmt, ...) __android_log_print(ANDROID_LOG_WARN, "GodHandFreeze", fmt, ##__VA_ARGS__)
#else
#define LOG_PERF(fmt, ...) std::fprintf(stderr, "[GodHandPerf] " fmt "\n", ##__VA_ARGS__)
#define LOG_FREEZE(fmt, ...) std::fprintf(stderr, "[GodHandFreeze] " fmt "\n", ##__VA_ARGS__)
#define LOG_FREEZE_WARN(fmt, ...) std::fprintf(stderr, "[GodHandFreeze] " fmt "\n", ##__VA_ARGS__)
#endif

namespace godhand
{
    namespace
    {
        std::atomic<PS2Runtime *> g_runtime{nullptr};
        std::atomic<int64_t> g_lastHeartbeatNs{0};
        std::atomic<bool> g_watchdogRunning{false};
        std::thread g_watchdogThread;

        int64_t nowSteadyNs()
        {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }

        const char *statusName(EeThreadStatus status)
        {
            switch (status)
            {
            case EeThreadStatus::Running: return "RUN";
            case EeThreadStatus::Ready: return "READY";
            case EeThreadStatus::Waiting: return "WAIT";
            case EeThreadStatus::WaitingSuspended: return "WAIT+SUSP";
            case EeThreadStatus::Suspended: return "SUSP";
            case EeThreadStatus::Dormant: return "DORMANT";
            }
            return "?";
        }

        const char *waitName(EeWaitReason reason)
        {
            switch (reason)
            {
            case EeWaitReason::None: return "none";
            case EeWaitReason::Sleep: return "sleep";
            case EeWaitReason::Semaphore: return "sema";
            case EeWaitReason::EventFlag: return "evflag";
            case EeWaitReason::VSync: return "vsync";
            case EeWaitReason::External: return "external";
            case EeWaitReason::Mpeg: return "mpeg";
            }
            return "?";
        }

        std::string guestLabel(uint32_t pc)
        {
            char text[96];
            if (const SdkFunction *function = sdkFunctionAt(pc))
            {
                std::snprintf(text, sizeof(text), "0x%08X (%.*s)", pc,
                              static_cast<int>(function->name.size()), function->name.data());
            }
            else
            {
                std::snprintf(text, sizeof(text), "0x%08X", pc);
            }
            return text;
        }

        std::atomic<uint32_t> g_peakRssMb{0u};

        long getProcessRssMb()
        {
#if defined(__ANDROID__) || defined(__linux__)
            FILE *fp = std::fopen("/proc/self/statm", "r");
            if (!fp)
                return 0;
            long totalPages = 0, residentPages = 0;
            if (std::fscanf(fp, "%ld %ld", &totalPages, &residentPages) == 2)
            {
                std::fclose(fp);
                long pageSize = sysconf(_SC_PAGESIZE);
                const long mb = (residentPages * pageSize) / (1024 * 1024);
                uint32_t cur = g_peakRssMb.load(std::memory_order_relaxed);
                while (mb > 0 && static_cast<uint32_t>(mb) > cur &&
                       !g_peakRssMb.compare_exchange_weak(cur, static_cast<uint32_t>(mb), std::memory_order_relaxed))
                {
                }
                return mb;
            }
            std::fclose(fp);
#endif
            return 0;
        }

#if defined(GODHAND_PGO_GEN)
        extern "C" void godhand_perf_get_named_tids(int32_t outTids[5]);
        extern "C" void godhand_vu1_diag_consume(uint64_t *aotCalls, uint64_t *interpCalls, uint64_t *fallbackSteps, uint64_t *execNs);

        struct ProcStatSample
        {
            uint64_t totalTicks = 0;
            int cpuId = -1;
            char state = '?';
            bool valid = false;
        };

        ProcStatSample readProcStat(const char *path)
        {
            ProcStatSample out{};
#if defined(__ANDROID__) || defined(__linux__)
            std::FILE *fp = std::fopen(path, "r");
            if (!fp)
                return out;
            char buf[1024]{};
            const size_t n = std::fread(buf, 1, sizeof(buf) - 1, fp);
            std::fclose(fp);
            if (n == 0)
                return out;
            const char *rparen = std::strrchr(buf, ')');
            if (!rparen)
                return out;
            const char *p = rparen + 1;
            int idx = 0;
            uint64_t utime = 0;
            uint64_t stime = 0;
            while (*p)
            {
                while (*p == ' ' || *p == '\t')
                    ++p;
                if (!*p || *p == '\n')
                    break;
                const char *tok = p;
                while (*p && *p != ' ' && *p != '\t' && *p != '\n')
                    ++p;
                if (idx == 0)
                    out.state = *tok;
                else if (idx == 11)
                    utime = std::strtoull(tok, nullptr, 10);
                else if (idx == 12)
                    stime = std::strtoull(tok, nullptr, 10);
                else if (idx == 36)
                {
                    out.cpuId = std::atoi(tok);
                    break;
                }
                ++idx;
            }
            if (idx >= 12)
            {
                out.totalTicks = utime + stime;
                out.valid = true;
            }
#else
            (void)path;
#endif
            return out;
        }

        void readCpuFreqSummary(char *outBuf, size_t outSize)
        {
#if defined(__ANDROID__) || defined(__linux__)
            static bool s_cpufreqDenied = false;
            if (s_cpufreqDenied)
            {
                std::snprintf(outBuf, outSize, "denied");
                return;
            }
            long curKhz[8]{};
            int okCount = 0;
            for (int cpu = 0; cpu < 8; ++cpu)
            {
                char path[96];
                std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", cpu);
                std::FILE *fp = std::fopen(path, "r");
                if (!fp)
                {
                    if (errno == EACCES || errno == EPERM)
                    {
                        s_cpufreqDenied = true;
                        std::snprintf(outBuf, outSize, "denied");
                        return;
                    }
                    continue;
                }
                long khz = 0;
                if (std::fscanf(fp, "%ld", &khz) == 1 && khz > 0)
                {
                    curKhz[cpu] = khz;
                    ++okCount;
                }
                std::fclose(fp);
            }
            if (okCount == 0)
            {
                std::snprintf(outBuf, outSize, "na");
                return;
            }
            std::snprintf(outBuf, outSize, "S:%ld/%ld G:%ld/%ldMHz",
                          curKhz[0] / 1000, curKhz[5] / 1000, curKhz[6] / 1000, curKhz[7] / 1000);
#else
            std::snprintf(outBuf, outSize, "na");
#endif
        }
#endif

        void dumpFreezeDiagnostics(PS2Runtime *runtime, int64_t stallDurationMs)
        {
            LOG_FREEZE("================================================================================");
            LOG_FREEZE("!!! GAME FREEZE / STALL DETECTED: No frame heartbeat for %lld ms !!!",
                       static_cast<long long>(stallDurationMs));
            LOG_FREEZE("================================================================================");

            if (!runtime)
            {
                LOG_FREEZE("PS2Runtime handle is null!");
                return;
            }

            // 1. Guest EE Kernel & Thread Snapshot
            const EeKernelSnapshot snapshot = runtime->eeScheduler().snapshot();
            const int32_t liveTid = g_perfCurrentEeThreadId.load(std::memory_order_relaxed);
            const uint32_t liveSchedPc = g_perfLastSchedulerPc.load(std::memory_order_relaxed);
            const uint32_t liveActivePc = g_perfLastActiveGuestPc.load(std::memory_order_relaxed);
            LOG_FREEZE("EE Kernel State: Seq=%llu, Cycle=%llu, RunningThreadId=%d (live=%d), SchedPC=0x%08X, ActivePC=0x%08X, RSS=%ld MB",
                       static_cast<unsigned long long>(snapshot.sequence),
                       static_cast<unsigned long long>(snapshot.eeCycle),
                       snapshot.runningThreadId, liveTid, liveSchedPc, liveActivePc, getProcessRssMb());

            LOG_FREEZE("Active Guest Threads (%zu total):", snapshot.threads.size());
            for (const EeThreadSnapshot &t : snapshot.threads)
            {
                LOG_FREEZE("  Thread %2d: %-9s wait=%-8s (waitId=%d, prio=%d) PC=%s RA=%s SP=0x%08X",
                           t.id, statusName(t.status), waitName(t.waitReason), t.waitId,
                           t.currentPriority, guestLabel(t.pc).c_str(), guestLabel(t.ra).c_str(), t.sp);
            }

            // 2. DMA Channel Inspection (identifying channels stuck with STR bit 0x100 active)
            static constexpr struct { const char *name; uint32_t base; } kDmaChannels[] = {
                {"VIF0", 0x10008000u}, {"VIF1", 0x10009000u}, {"GIF", 0x1000A000u},
                {"IPUfrom", 0x1000B000u}, {"IPUto", 0x1000B400u}, {"SIF0", 0x1000C000u},
                {"SIF1", 0x1000C400u}, {"SIF2", 0x1000C800u}, {"SPRfrom", 0x1000D000u},
                {"SPRto", 0x1000D400u},
            };

            LOG_FREEZE("DMA Controller Status:");
            char busyDma[64]{};
            size_t busyDmaOff = 0;
            for (const auto &channel : kDmaChannels)
            {
                const uint32_t chcr = runtime->memory().readIORegister(channel.base);
                const uint32_t madr = runtime->memory().readIORegister(channel.base + 0x10u);
                const uint32_t qwc = runtime->memory().readIORegister(channel.base + 0x20u);
                const bool isBusy = (chcr & 0x100u) != 0;
                if (isBusy && busyDmaOff + 1 < sizeof(busyDma))
                {
                    const int n = std::snprintf(busyDma + busyDmaOff, sizeof(busyDma) - busyDmaOff,
                                                "%s%s", (busyDmaOff > 0 ? "," : ""), channel.name);
                    if (n > 0)
                        busyDmaOff = std::min(sizeof(busyDma) - 1, busyDmaOff + static_cast<size_t>(n));
                }
                LOG_FREEZE("  DMA %-7s @0x%08X: CHCR=0x%08X %s MADR=0x%08X QWC=0x%04X",
                           channel.name, channel.base, chcr,
                           isBusy ? ">>> STUCK BUSY (STR=1) <<<" : "      IDLE", madr, qwc);
            }

            // 3. Timers & Interrupt Controller
            LOG_FREEZE("INTC & GS Status:");
            LOG_FREEZE("  INTC STAT=0x%08X MASK=0x%08X",
                       runtime->memory().readIORegister(0x1000F000u),
                       runtime->memory().readIORegister(0x1000F010u));
            const GSRegisters &gs = runtime->memory().gs();
            LOG_FREEZE("  GS CSR=0x%016llX IMR=0x%016llX PMODE=0x%016llX SMODE2=0x%016llX",
                       static_cast<unsigned long long>(gs.csr.load(std::memory_order_relaxed)),
                       static_cast<unsigned long long>(gs.imr),
                       static_cast<unsigned long long>(gs.pmode),
                       static_cast<unsigned long long>(gs.smode2));

            // 4. Live PC Sampling (100 samples across 50ms) to pinpoint exact loop / spinlock safely via atomics
            LOG_FREEZE("Sampling Live EE PC over 50ms to detect spinlock location...");
            std::map<uint32_t, int> samples;
            for (int i = 0; i < 100; ++i)
            {
                const uint32_t sampledPc = g_perfLastSchedulerPc.load(std::memory_order_relaxed);
                if (sampledPc != 0u)
                {
                    ++samples[sampledPc];
                }
                std::this_thread::sleep_for(std::chrono::microseconds(500));
            }

            std::vector<std::pair<int, uint32_t>> hot;
            hot.reserve(samples.size());
            for (const auto &[pc, count] : samples)
            {
                hot.emplace_back(count, pc);
            }
            std::sort(hot.begin(), hot.end(), std::greater<>());

            LOG_FREEZE("Top Hotspot PCs during Freeze:");
            for (size_t i = 0; i < hot.size() && i < 6; ++i)
            {
                const float pct = static_cast<float>(hot[i].first) * 1.0f;
                LOG_FREEZE("  #%zu: %3d%% at %s", i + 1, static_cast<int>(pct), guestLabel(hot[i].second).c_str());
            }

            {
                const uint32_t topHotPc = hot.empty() ? liveSchedPc : hot[0].second;
                uint32_t runPc = 0u;
                uint32_t runRa = 0u;
                char thrSummary[384]{};
                size_t thrOff = 0;
                for (const EeThreadSnapshot &t : snapshot.threads)
                {
                    if (t.status == EeThreadStatus::Running)
                    {
                        runPc = t.pc;
                        runRa = t.ra;
                    }
                    if (t.status == EeThreadStatus::Dormant)
                        continue;
                    const int n = std::snprintf(thrSummary + thrOff, sizeof(thrSummary) - thrOff,
                                                "%sT%d:%s(%s/%d)", (thrOff > 0 ? " " : ""),
                                                t.id, statusName(t.status), waitName(t.waitReason), t.waitId);
                    if (n <= 0 || thrOff + static_cast<size_t>(n) >= sizeof(thrSummary))
                        break;
                    thrOff += static_cast<size_t>(n);
                }
                const uint32_t vbCur = runtime->memory().read32(0x753D80u);
                const uint32_t vbReq = runtime->memory().read8(0x747A09u);
                const uint32_t intcMask = runtime->memory().readIORegister(0x1000F010u);
                char persistNote[768];
                std::snprintf(persistNote, sizeof(persistNote),
                              "[FREEZE-DIAG >= %lld ms] RSS:%ldMB Thr:%d TopPC:0x%08X RunPC:0x%08X/0x%08X VB:%u/%u IM:0x%X GS:%s VU:%s DMA:%s | %s",
                              static_cast<long long>(stallDurationMs),
                              getProcessRssMb(),
                              liveTid,
                              topHotPc,
                              runPc, runRa,
                              vbCur, vbReq, intcMask,
                              godhand_gs_live_stage(),
                              godhand_vu_live_stage(),
                              (busyDma[0] ? busyDma : "idle"),
                              (thrSummary[0] ? thrSummary : "no-thr"));
                godhand_perf_log_note(persistNote);
            }

            LOG_FREEZE("================================================================================");
        }

        void watchdogLoop()
        {
#if defined(__ANDROID__)
            pthread_setname_np(pthread_self(), "GH_Watchdog");
            setpriority(PRIO_PROCESS, 0, 10); // Low priority, never starves EE/GS
#endif
            // Initial grace period for ELF load and boot initialization
            std::this_thread::sleep_for(std::chrono::seconds(4));

            bool isStalled = false;
            bool dumpedFullDiag = false;
            int64_t lastDumpedStamp = 0;
            int64_t stallStartTimeMs = 0;

#if defined(GODHAND_PGO_GEN)
#if defined(__ANDROID__) || defined(__linux__)
            const long clkTck = std::max(1L, sysconf(_SC_CLK_TCK));
#else
            const long clkTck = 100L;
#endif
            ProcStatSample prevProc = readProcStat("/proc/self/stat");
            ProcStatSample prevThreads[5]{};
            int64_t prevDiagNs = nowSteadyNs();
            uint32_t samplePcs[20]{};
            uint16_t sampleCounts[20]{};
            int uniquePcs = 0;
            int totalSamples = 0;
            int diagTick = 0;
#else
            int perfReportCounter = 0;
#endif

            while (g_watchdogRunning.load(std::memory_order_relaxed))
            {
#if defined(GODHAND_PGO_GEN)
                for (int s = 0; s < 10; ++s)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    if (!g_watchdogRunning.load(std::memory_order_relaxed))
                        break;
                    const uint32_t pc = g_perfLastActiveGuestPc.load(std::memory_order_relaxed);
                    if (pc != 0u)
                    {
                        ++totalSamples;
                        bool found = false;
                        for (int i = 0; i < uniquePcs; ++i)
                        {
                            if (samplePcs[i] == pc)
                            {
                                ++sampleCounts[i];
                                found = true;
                                break;
                            }
                        }
                        if (!found && uniquePcs < 20)
                        {
                            samplePcs[uniquePcs] = pc;
                            sampleCounts[uniquePcs] = 1;
                            ++uniquePcs;
                        }
                    }
                }
#else
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
#endif
                if (!g_watchdogRunning.load(std::memory_order_relaxed))
                    break;

#if defined(__ANDROID__)
                if (!godhand_perf_is_surface_valid() || g_perfEmulationPaused.load(std::memory_order_acquire))
                {
                    notifyFrameHeartbeat();
                    isStalled = false;
                    dumpedFullDiag = false;
                    continue;
                }
#endif

                const int64_t lastNs = g_lastHeartbeatNs.load(std::memory_order_relaxed);
                if (lastNs == 0)
                {
                    // Game loop has not produced its first frame yet
                    continue;
                }

                const int64_t nowNs = nowSteadyNs();
                const int64_t stallMs = (nowNs - lastNs) / 1000000;

                // Record any >= 450 ms EE stall directly into the persistent session log so audio/video freezes never vanish.
                if (stallMs >= 450)
                {
                    PS2Runtime *rt = g_runtime.load(std::memory_order_relaxed);
                    if (!isStalled)
                    {
                        isStalled = true;
                        dumpedFullDiag = false;
                        stallStartTimeMs = (nowNs / 1000000) - stallMs;
                        uint32_t eePc = g_perfLastSchedulerPc.load(std::memory_order_relaxed);
                        if (eePc == 0u)
                            eePc = g_perfLastActiveGuestPc.load(std::memory_order_relaxed);
                        int runningId = g_perfCurrentEeThreadId.load(std::memory_order_relaxed);
                        const char *waitStr = "?";
                        int waitId = -1;
                        if (rt)
                        {
                            const EeKernelSnapshot snap = rt->eeScheduler().snapshot();
                            if (snap.runningThreadId != 0)
                                runningId = snap.runningThreadId;
                            for (const EeThreadSnapshot &t : snap.threads)
                            {
                                if (t.id == runningId || t.status == EeThreadStatus::Running)
                                {
                                    waitStr = (t.status == EeThreadStatus::Running) ? "RUN" : waitName(t.waitReason);
                                    waitId = t.waitId;
                                    if (eePc == 0u)
                                        eePc = t.pc;
                                    break;
                                }
                            }
                            if (std::strcmp(waitStr, "?") == 0 && !snap.threads.empty())
                            {
                                // All EE threads waiting/idle: surface first waiting thread so waitId/reason is visible
                                for (const EeThreadSnapshot &t : snap.threads)
                                {
                                    if (t.status == EeThreadStatus::Waiting || t.status == EeThreadStatus::WaitingSuspended)
                                    {
                                        waitStr = waitName(t.waitReason);
                                        waitId = t.waitId;
                                        if (eePc == 0u)
                                            eePc = t.pc;
                                        break;
                                    }
                                }
                            }
                        }
                        const uint32_t vuQ = ps2_async_vif_get_queue_depth();
                        const uint32_t vsyncQ = GSThreadedBackend::PendingVSyncCount();
                        uint32_t audFill = 0, audUnderruns = 0;
                        ps2_audio_get_stats(&audFill, &audUnderruns);
                        char note[256];
                        std::snprintf(note, sizeof(note),
                                      "[WATCHDOG] EE/Audio Stall >= %lld ms | PC: 0x%08X | Thr:%d(%s/%d) | VU1:Q%u VSyncQ:%u | Aud:%u%% U:%u | RSS:%ldMB",
                                      static_cast<long long>(stallMs), eePc, runningId, waitStr, waitId,
                                      vuQ, vsyncQ, audFill, audUnderruns, getProcessRssMb());
                        LOG_FREEZE_WARN("%s", note);
                        godhand_perf_log_note(note);
                        if (godhand::deepprof::active())
                            godhand::deepprof::recordAnomaly(godhand::deepprof::kSevFreeze, godhand::deepprof::kAnomWatchdogStall,
                                                             eePc, static_cast<uint64_t>(stallMs), note);
                    }

                    if (stallMs >= 2500)
                    {
                        if (!dumpedFullDiag)
                        {
                            dumpedFullDiag = true;
                            lastDumpedStamp = lastNs;
                            dumpFreezeDiagnostics(rt, stallMs);
                        }
                        else if ((stallMs >= 5000 && stallMs < 5300) ||
                                 (stallMs >= 10000 && stallMs < 10300) ||
                                 (stallMs % 15000 < 300))
                        {
                            LOG_FREEZE_WARN("Game remains FROZEN: Stalled for %lld ms (no EE frame progress)",
                                            static_cast<long long>(stallMs));
                        }

                        // Spinlock Unstick Safeguard: If EE is spinning in func_0030AC40 waiting on VBlank counter (no movie)
                        if (rt)
                        {
                            const uint32_t schedPc = g_perfLastSchedulerPc.load(std::memory_order_relaxed);
                            const uint8_t moviePolls = rt->memory().read8(0x5E79D0u + 0x90u);
                            if (schedPc != 0u && moviePolls == 0u &&
                                ((schedPc >= 0x0030AD98u && schedPc <= 0x0030ADF0u) || schedPc == 0x002B4BC0u))
                            {
                                uint32_t currentVblank = rt->memory().read32(0x753D80u);
                                rt->memory().write32(0x753D80u, currentVblank + 2);
                                LOG_FREEZE_WARN(">>> Watchdog auto-unsticking EE VBlank spinlock at 0x%08X (advanced vblank %u -> %u) <<<",
                                                schedPc, currentVblank, currentVblank + 2);
                                godhand_perf_log_note("[WATCHDOG] Auto-unstuck VBlank spinlock >= 2500 ms");
                                if (godhand::deepprof::active())
                                    godhand::deepprof::recordAnomaly(godhand::deepprof::kSevWarn, godhand::deepprof::kAnomVblankUnstick,
                                                                     schedPc, static_cast<uint64_t>(currentVblank), "Auto-unstuck VBlank spinlock");
                                notifyFrameHeartbeat();
                            }
                        }
                    }
                }
                else if (isStalled)
                {
                    // Heartbeat recovered!
                    const int64_t totalStallMs = (nowNs / 1000000) - stallStartTimeMs;
                    char recNote[160];
                    std::snprintf(recNote, sizeof(recNote),
                                  "[WATCHDOG] Game resumed after %lld ms EE stall",
                                  static_cast<long long>(totalStallMs));
                    LOG_FREEZE_WARN("%s", recNote);
                    godhand_perf_log_note(recNote);
                    if (godhand::deepprof::active())
                        godhand::deepprof::recordAnomaly(godhand::deepprof::kSevInfo, godhand::deepprof::kAnomWatchdogResume,
                                                         0u, static_cast<uint64_t>(totalStallMs), recNote);
                    isStalled = false;
                    dumpedFullDiag = false;
                }

                // Periodic Performance Logging
#if defined(GODHAND_PGO_GEN)
                if (++diagTick % 2 == 0)
                {
                    const int64_t diagNowNs = nowSteadyNs();
                    const double elapsedSec = std::max(0.2, static_cast<double>(diagNowNs - prevDiagNs) / 1e9);
                    prevDiagNs = diagNowNs;

                    const ProcStatSample curProc = readProcStat("/proc/self/stat");
                    double procCpuPct = 0.0;
                    if (curProc.valid && prevProc.valid && curProc.totalTicks >= prevProc.totalTicks)
                    {
                        procCpuPct = (static_cast<double>(curProc.totalTicks - prevProc.totalTicks) / static_cast<double>(clkTck) / elapsedSec) * 100.0;
                    }
                    prevProc = curProc;

                    int32_t tids[5]{};
                    godhand_perf_get_named_tids(tids);
                    static constexpr const char *kNames[5] = {"EE", "VU", "GS", "GIF", "IOP"};
                    char thrSummary[220]{};
                    size_t thrOff = 0;
                    for (int i = 0; i < 5; ++i)
                    {
                        if (tids[i] <= 0)
                            continue;
                        char tpath[64];
                        std::snprintf(tpath, sizeof(tpath), "/proc/self/task/%d/stat", tids[i]);
                        const ProcStatSample curT = readProcStat(tpath);
                        double tPct = 0.0;
                        if (curT.valid && prevThreads[i].valid && curT.totalTicks >= prevThreads[i].totalTicks)
                        {
                            tPct = (static_cast<double>(curT.totalTicks - prevThreads[i].totalTicks) / static_cast<double>(clkTck) / elapsedSec) * 100.0;
                        }
                        prevThreads[i] = curT;
                        const int nW = std::snprintf(thrSummary + thrOff, sizeof(thrSummary) - thrOff,
                                                     "%s%s:%.0f%%@c%d(%c)",
                                                     (thrOff > 0 ? " " : ""), kNames[i], tPct, curT.cpuId, curT.state);
                        if (nW > 0)
                            thrOff = std::min(sizeof(thrSummary) - 1, thrOff + static_cast<size_t>(nW));
                    }

                    char clkSummary[64]{};
                    readCpuFreqSummary(clkSummary, sizeof(clkSummary));

                    float stats[6] = {0.0f};
                    (void)godhand_perf_get_stats(stats, 6, nullptr, 0);
                    const float presentFps = stats[0];
                    const float avgMs = stats[1];
                    const float worstMs = stats[2];
                    const float eeFps = stats[3];
                    const float eeSpeed = stats[4];
                    const long rssMb = getProcessRssMb();

                    uint64_t vuAot = 0, vuInterp = 0, vuFallback = 0, vuExecNs = 0;
                    godhand_vu1_diag_consume(&vuAot, &vuInterp, &vuFallback, &vuExecNs);
                    const double vuExecMsPerSec = (static_cast<double>(vuExecNs) / 1e6) / elapsedSec;
                    const double hostWaitMsPerSec = (static_cast<double>(g_perfHostWaitNs.exchange(0u, std::memory_order_relaxed)) / 1e6) / elapsedSec;
                    const uint32_t vuQ = ps2_async_vif_get_queue_depth();
                    const uint32_t vsyncQ = GSThreadedBackend::PendingVSyncCount();
                    const float eeWorkMs = g_perfLastEeWorkMs.load(std::memory_order_relaxed);
                    const float eeIdleMs = g_perfLastEeIdleMs.load(std::memory_order_relaxed);
                    uint32_t audFill = 0, audUnderruns = 0;
                    ps2_audio_get_stats(&audFill, &audUnderruns);

                    // Top 3 sampled Guest PCs
                    int order[20];
                    for (int i = 0; i < uniquePcs; ++i)
                        order[i] = i;
                    std::sort(order, order + uniquePcs, [&](int a, int b) {
                        return sampleCounts[a] > sampleCounts[b];
                    });
                    char pcSummary[220]{};
                    size_t pcOff = 0;
                    const int topN = std::min(3, uniquePcs);
                    for (int i = 0; i < topN; ++i)
                    {
                        const int idx = order[i];
                        const int pct = (totalSamples > 0) ? ((static_cast<int>(sampleCounts[idx]) * 100) / totalSamples) : 0;
                        const std::string lbl = guestLabel(samplePcs[idx]);
                        const int nW = std::snprintf(pcSummary + pcOff, sizeof(pcSummary) - pcOff,
                                                     "%s%s(%d%%)", (pcOff > 0 ? ", " : ""), lbl.c_str(), pct);
                        if (nW > 0)
                            pcOff = std::min(sizeof(pcSummary) - 1, pcOff + static_cast<size_t>(nW));
                    }
                    uniquePcs = 0;
                    totalSamples = 0;

                    char diagLine[768];
                    std::snprintf(diagLine, sizeof(diagLine),
                                  "[DIAG%s] Pres:%4.1f(%5.1f/%5.1fms) EE:%4.1f(%4.1f%%) Work:%.1fms Idle:%.1fms Wait:%.1fms/s RSS:%ldMB\n"
                                  "  CPU Proc:%4.0f%% | %s | Clk:%s\n"
                                  "  VU1 AOT:%llu Int:%llu FB:%llu Time:%.1fms/s | Q:%u VSync:%u | Aud:%u%% U:%u\n"
                                  "  HotPCs: %s",
                                  isStalled ? " STALL" : "",
                                  presentFps, avgMs, worstMs, eeFps, eeSpeed, eeWorkMs, eeIdleMs, hostWaitMsPerSec, rssMb,
                                  procCpuPct, thrSummary[0] ? thrSummary : "tids:pending", clkSummary,
                                  static_cast<unsigned long long>(vuAot),
                                  static_cast<unsigned long long>(vuInterp),
                                  static_cast<unsigned long long>(vuFallback),
                                  vuExecMsPerSec, vuQ, vsyncQ, audFill, audUnderruns,
                                  pcSummary[0] ? pcSummary : "none");

                    LOG_PERF("%s", diagLine);
                    godhand_perf_log_note(diagLine);
                }
#else
                if (!isStalled && (++perfReportCounter % 3 == 0))
                {
                    float stats[6] = {0.0f};
                    if (godhand_perf_get_stats(stats, 6, nullptr, 0))
                    {
                        const float screenFps = stats[0];
                        const float avgMs = stats[1];
                        const float worstMs = stats[2];
                        const float gameFps = stats[3];
                        const float gameSpeed = stats[4];
                        const uint64_t presents = static_cast<uint64_t>(stats[5]);
                        const long rssMb = getProcessRssMb();

                        LOG_PERF("Present: %4.1f FPS (avg %5.2f ms, spike %5.2f ms) | EE: %4.1f FPS (%5.1f%%) | Frames: %llu | RAM: %ld MB",
                                 screenFps, avgMs, worstMs, gameFps, gameSpeed,
                                 static_cast<unsigned long long>(presents), rssMb);
                    }
                }
#endif
            }
        }
    } // namespace

    void startFreezeAndPerfWatchdog(PS2Runtime *runtime)
    {
        g_runtime.store(runtime, std::memory_order_release);
        if (!g_watchdogRunning.exchange(true))
        {
            g_watchdogThread = std::thread(watchdogLoop);
            g_watchdogThread.detach();
        }
    }

    void stopFreezeAndPerfWatchdog()
    {
        g_watchdogRunning.store(false, std::memory_order_release);
    }

    void notifyFrameHeartbeat()
    {
        g_lastHeartbeatNs.store(nowSteadyNs(), std::memory_order_relaxed);
    }

} // namespace godhand

extern "C" uint32_t godhand_watchdog_get_peak_rss_mb()
{
    return godhand::g_peakRssMb.load(std::memory_order_relaxed);
}

