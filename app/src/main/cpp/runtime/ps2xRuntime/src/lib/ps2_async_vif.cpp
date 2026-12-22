#include "runtime/ps2_async_vif.h"
#include "runtime/deep_profiler.h"
#include "runtime/performance_profiler.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_memory.h"
#include "runtime/ee_scheduler.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "ThreadPriority.h"
#include "ThreadNaming.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>
#include <algorithm>
#include <xmmintrin.h>

void ps2xGsReleaseStall();
bool ps2xGsStallNeedsRelease();
bool ps2xGsStallActiveFast() noexcept;
bool ps2xGsStallTimedOut() noexcept;
extern thread_local int g_gsTracePath; // gs_frontend.cpp
extern "C" void godhand_set_thread_affinity_and_priority(const char* name, int primaryCore, int fallbackCore, int niceVal);

namespace ps2x::asyncvif
{
    namespace
    {
        constexpr uint64_t kNoLiveFrame = ~uint64_t(0);
#if defined(__ANDROID__)
        constexpr uint32_t kDefaultMaxQueuedJobs = 12u;
        constexpr uint32_t kDefaultMaxQueuedGifBytes = 6u * 1024u * 1024u;
#else
        constexpr uint32_t kDefaultMaxQueuedJobs = 64u;
        constexpr uint32_t kDefaultMaxQueuedGifBytes = 8u * 1024u * 1024u;
#endif
        std::atomic<uint32_t> g_maxQueuedJobs{kDefaultMaxQueuedJobs};
        std::atomic<uint32_t> g_maxQueuedGifBytes{kDefaultMaxQueuedGifBytes};
        std::atomic<uint32_t> s_queueDepth{0u};
        std::atomic<const char *> s_vuLiveStage{"idle"};
        std::atomic<uint64_t> s_currentGameFrame{0u};
        std::atomic<uint64_t> s_runningLiveFrame{kNoLiveFrame};
        std::atomic<uint64_t> s_oldestLiveListedFrame{kNoLiveFrame};
        std::atomic<ListedObserver> s_listedObserver{nullptr};
        std::atomic<const GifObservers *> s_gifObservers{nullptr};

        struct Job
        {
            std::vector<Item> items;
            uint32_t mxcsr = 0u;
            uint32_t fbrst = 0u;
            uint64_t enqueueFrameSeq = 0u;
            bool hasLiveListed = false;
        };

        inline void recomputeOldestLiveFrameLocked(const std::deque<Job> &jobs)
        {
            uint64_t oldest = s_runningLiveFrame.load(std::memory_order_relaxed);
            for (const Job &j : jobs)
            {
                if (j.hasLiveListed)
                {
                    if (j.enqueueFrameSeq < oldest)
                        oldest = j.enqueueFrameSeq;
                    break;
                }
            }
            s_oldestLiveListedFrame.store(oldest, std::memory_order_release);
        }

        void detachLiveListedJob(Job &j);
        void detachLiveListedJobLocked(Job &j);

        std::atomic<uint64_t> s_profVifExecNs{0u};
        std::atomic<uint64_t> s_profGifDrainNs{0u};
        std::atomic<uint64_t> s_profGifPublishNs{0u};
        std::atomic<uint64_t> s_profDetachCopyNs{0u};
        std::atomic<uint64_t> s_profDetachPoolHits{0u};
        std::atomic<uint64_t> s_profDetachPoolMisses{0u};
        std::atomic<uint64_t> s_profQueuedGifBytes{0u};

        struct GifPacketRef
        {
            uint32_t offset = 0u;
            uint32_t size = 0u;
            uint32_t mxcsr = 0u;
            int path = -1; // GIF path that produced it (g_gsTracePath), for PS2X_GS_TRACE and PS2X_MTVU_TRACE
        };

        struct GifChunk
        {
            ps2x::NoInitByteVector data;
            std::vector<GifPacketRef> packets;
        };

        struct SpinLock
        {
            std::atomic_flag flag = ATOMIC_FLAG_INIT;
            void lock() noexcept
            {
                while (flag.test_and_set(std::memory_order_acquire))
                {
#if defined(__aarch64__) || defined(_M_ARM64)
                    __asm__ __volatile__("yield" ::: "memory");
#endif
                }
            }
            void unlock() noexcept
            {
                flag.clear(std::memory_order_release);
            }
        };

        struct SpinLockGuard
        {
            SpinLock &l;
            explicit SpinLockGuard(SpinLock &lock) noexcept : l(lock) { l.lock(); }
            ~SpinLockGuard() { l.unlock(); }
            SpinLockGuard(const SpinLockGuard &) = delete;
            SpinLockGuard &operator=(const SpinLockGuard &) = delete;
        };

        // Reusable buffer pool for detached zero-copy listed packets (eliminates per-frame Bionic mmap/munmap storms).
        SpinLock s_ownedPoolLock;
        std::vector<std::vector<uint8_t>> s_ownedPool;
        size_t s_ownedPoolBytes = 0u;
        constexpr size_t kMaxOwnedPoolBuffers = 6u;
        constexpr size_t kMaxOwnedPoolBytes = 32u * 1024u * 1024u;
        constexpr size_t kMaxRetainedOwnedBuf = 8u * 1024u * 1024u;

        std::vector<uint8_t> takeOwnedBuffer(size_t neededBytes)
        {
            SpinLockGuard g(s_ownedPoolLock);
            size_t bestIdx = s_ownedPool.size();
            size_t bestCap = SIZE_MAX;
            for (size_t i = 0; i < s_ownedPool.size(); ++i)
            {
                const size_t cap = s_ownedPool[i].capacity();
                if (cap >= neededBytes && cap < bestCap)
                {
                    bestCap = cap;
                    bestIdx = i;
                }
            }
            if (bestIdx == s_ownedPool.size() && !s_ownedPool.empty())
                bestIdx = s_ownedPool.size() - 1u;
            if (bestIdx < s_ownedPool.size())
            {
                std::vector<uint8_t> buf = std::move(s_ownedPool[bestIdx]);
                s_ownedPool[bestIdx] = std::move(s_ownedPool.back());
                s_ownedPool.pop_back();
                const size_t cap = buf.capacity();
                s_ownedPoolBytes = (s_ownedPoolBytes >= cap) ? (s_ownedPoolBytes - cap) : 0u;
                buf.resize(neededBytes);
                s_profDetachPoolHits.fetch_add(1u, std::memory_order_relaxed);
                return buf;
            }
            s_profDetachPoolMisses.fetch_add(1u, std::memory_order_relaxed);
            std::vector<uint8_t> fresh;
            fresh.reserve(std::max<size_t>(neededBytes, 1024u * 1024u));
            fresh.resize(neededBytes);
            return fresh;
        }

        void recycleOwnedBuffer(std::vector<uint8_t> &&buf)
        {
            const size_t cap = buf.capacity();
            if (cap == 0u || cap > kMaxRetainedOwnedBuf)
                return;
            buf.clear();
            SpinLockGuard g(s_ownedPoolLock);
            if (s_ownedPool.size() < kMaxOwnedPoolBuffers && s_ownedPoolBytes + cap <= kMaxOwnedPoolBytes)
            {
                s_ownedPoolBytes += cap;
                s_ownedPool.push_back(std::move(buf));
            }
        }

        struct WaiterCountGuard
        {
            uint32_t &count;
            explicit WaiterCountGuard(uint32_t &c) noexcept : count(c) { ++count; }
            ~WaiterCountGuard() { --count; }
        };

        struct GifStage
        {
            std::mutex mutex;
            std::condition_variable workCv;
            std::condition_variable idleCv;
            std::deque<GifChunk> chunks;
            std::vector<GifChunk> spare;
            size_t queuedBytes = 0u;
            uint32_t workWaiters = 0u;
            uint32_t idleWaiters = 0u;
            bool busy = false;
            bool stop = false;
            GifChunk current;
            std::thread thread;
        };

        constexpr size_t kGifChunkBytes = 512u * 1024u;

        void publishGif(GifStage &stage)
        {
            if (stage.current.packets.empty())
                return;
            GifChunk next;
            bool wakeWorker = false;
            {
                std::unique_lock<std::mutex> lock(stage.mutex);
                uint32_t maxGifBytes = g_maxQueuedGifBytes.load(std::memory_order_relaxed);
                if (maxGifBytes < 1024u)
                    maxGifBytes = 1024u;
                if (!stage.chunks.empty() && stage.queuedBytes >= maxGifBytes && !stage.stop)
                {
                    s_vuLiveStage.store("wait_gif", std::memory_order_relaxed);
                    WaiterCountGuard wg(stage.idleWaiters);
                    while (!stage.chunks.empty() && stage.queuedBytes >= maxGifBytes && !stage.stop)
                    {
                        stage.idleCv.wait_for(lock, std::chrono::milliseconds(5), [&]
                                              {
                                                  uint32_t limit = g_maxQueuedGifBytes.load(std::memory_order_relaxed);
                                                  if (limit < 1024u)
                                                      limit = 1024u;
                                                  return stage.stop || stage.chunks.empty() || stage.queuedBytes < limit;
                                              });
                        maxGifBytes = g_maxQueuedGifBytes.load(std::memory_order_relaxed);
                        if (maxGifBytes < 1024u)
                            maxGifBytes = 1024u;
                    }
                    s_vuLiveStage.store("busy", std::memory_order_relaxed);
                }
                stage.queuedBytes += stage.current.data.size();
                s_profQueuedGifBytes.store(stage.queuedBytes, std::memory_order_relaxed);
                stage.chunks.push_back(std::move(stage.current));
                wakeWorker = stage.workWaiters > 0u;
                if (!stage.spare.empty())
                {
                    next = std::move(stage.spare.back());
                    stage.spare.pop_back();
                }
            }
            if (wakeWorker)
                stage.workCv.notify_one();
            stage.current = std::move(next);
            stage.current.data.clear();
            stage.current.packets.clear();
        }

        struct Worker
        {
            PS2Memory *memory = nullptr;
            std::mutex mutex;
            std::condition_variable workCv;
            std::condition_variable idleCv;
            std::deque<Job> jobs;
            uint32_t workWaiters = 0u;
            uint32_t idleWaiters = 0u;
            bool busy = false;
            bool stop = false;
            alignas(64) SpinLock poolLock;
            std::vector<ps2x::NoInitByteVector> spareBuffers;
            size_t spareBufferBytes = 0u;
            std::vector<std::vector<Item>> spareItemBags;
            std::thread thread;
            GifStage gif;

            Worker()
            {
                spareBuffers.reserve(256u);
                spareItemBags.reserve(32u);
            }
        };

        std::function<void(const uint8_t *, uint32_t)> s_gifProcessor;
        thread_local bool t_onGifStage = false;
        std::atomic<bool> s_stallReleaseRequested{false}; // postGifStallRelease -> runGif

        std::atomic<bool> s_defaultEnabled{false};
        std::atomic<bool> s_hostPacingDefault{false};
        std::mutex s_bindMutex;
        std::atomic<Worker *> s_worker{nullptr};
        SpinLock s_fbrstLock;
        std::atomic<bool> s_fbrstReady{false};
        std::function<uint32_t()> s_fbrstProvider;
        thread_local bool t_onWorker = false;
        std::function<uint64_t()> s_vu1CycleReader;
        std::atomic<bool> s_vu1ReaderReady{false};
        std::atomic<uint64_t> s_vu1Completed{0u};
        thread_local uint32_t t_fbrst = 0u;

        bool enabled()
        {
            static const int fromEnvironment = []
            {
                const char *value = std::getenv("PS2X_MTVU");
                if (!value || !*value)
                    return -1;
                return *value != '0' ? 1 : 0;
            }();
            return fromEnvironment >= 0 ? fromEnvironment != 0 : s_defaultEnabled.load(std::memory_order_relaxed);
        }

        void runGif(GifStage &stage)
        {
            ThreadNaming::SetCurrentThreadName("GIFThread");
            ThreadPriority::RaiseCurrentThread(ThreadPriority::Level::AboveNormal);
            godhand_set_thread_affinity_and_priority("GIFThread", 4, 3, -15);
            t_onGifStage = true;
            for (;;)
            {
                GifChunk chunk;
                bool wakeIdleAfterPop = false;
                {
                    std::unique_lock<std::mutex> lock(stage.mutex);
                    // Wake every 2 ms even without work: a SIGNAL stall whose release got lost between threads (the EE
                    // cleared CSR.SIGNAL while this thread was deferring the data) is replayed by the safety net below.
                    bool woke = stage.stop || !stage.chunks.empty() || s_stallReleaseRequested.load(std::memory_order_acquire);
                    if (!woke)
                    {
                        WaiterCountGuard wg(stage.workWaiters);
                        woke = stage.workCv.wait_for(lock, std::chrono::milliseconds(2), [&]
                                                     { return stage.stop || !stage.chunks.empty() || s_stallReleaseRequested.load(std::memory_order_acquire); });
                    }
                    if (!woke)
                    {
                        lock.unlock();
                        const bool lost = ps2xGsStallNeedsRelease() || ps2xGsStallTimedOut();
                        lock.lock();
                        if (lost)
                        {
                            static std::atomic<uint32_t> s_lostReleases{0u};
                            if (s_lostReleases.fetch_add(1u) < 20u)
                                std::fprintf(stderr, "[mtvu] lost SIGNAL stall release recovered\n");
                            stage.busy = true;
                            lock.unlock();
                            ps2xGsReleaseStall();
                            lock.lock();
                            stage.busy = false;
                            const bool wakeIdle = stage.idleWaiters > 0u;
                            lock.unlock();
                            if (wakeIdle)
                                stage.idleCv.notify_all();
                        }
                        continue;
                    }
                    if (s_stallReleaseRequested.exchange(false, std::memory_order_acq_rel))
                    {
                        // Replay outside the lock, on this thread, before any chunk queued after the clear.
                        stage.busy = true;
                        lock.unlock();
                        ps2xGsReleaseStall();
                        lock.lock();
                        stage.busy = false;
                        const bool wakeIdle = stage.idleWaiters > 0u;
                        lock.unlock();
                        if (wakeIdle)
                            stage.idleCv.notify_all();
                        continue;
                    }
                    if (stage.stop && stage.chunks.empty())
                        return;
                    chunk = std::move(stage.chunks.front());
                    stage.chunks.pop_front();
                    stage.queuedBytes -= chunk.data.size();
                    s_profQueuedGifBytes.store(stage.queuedBytes, std::memory_order_relaxed);
                    stage.busy = true;
                    wakeIdleAfterPop = stage.idleWaiters > 0u;
                }
                if (wakeIdleAfterPop)
                    stage.idleCv.notify_all();
                // Always check for a lost GS SIGNAL stall release on every loop iteration so sustained Q12
                // streams can never starve recovery behind the 2 ms idle timeout.
                if (__builtin_expect(ps2xGsStallActiveFast(), 0) &&
                    (ps2xGsStallNeedsRelease() || ps2xGsStallTimedOut()))
                {
                    ps2xGsReleaseStall();
                }
                traceEvent('g', static_cast<uint32_t>(chunk.packets.size()));
                for (const GifPacketRef &packet : chunk.packets)
                {
#if !defined(__aarch64__) && !defined(_M_ARM64)
                    _mm_setcsr(packet.mxcsr);
#endif
                    g_gsTracePath = packet.path;
                    if (s_gifProcessor)
                        s_gifProcessor(chunk.data.data() + packet.offset, packet.size);
                }
                g_gsTracePath = -1;
                traceEvent('G');
                bool wakeIdleAfterDone = false;
                {
                    std::lock_guard<std::mutex> lock(stage.mutex);
                    if (stage.spare.size() < 16u)
                        stage.spare.push_back(std::move(chunk));
                    stage.busy = false;
                    wakeIdleAfterDone = stage.idleWaiters > 0u;
                }
                if (wakeIdleAfterDone)
                    stage.idleCv.notify_all();
            }
        }

        void run(Worker &worker)
        {
            ThreadNaming::SetCurrentThreadName("VUThread");
            ThreadPriority::RaiseCurrentThread(ThreadPriority::Level::Highest);
            godhand_set_thread_affinity_and_priority("VUThread", 6, 6, -20);
            ps2_enable_arm64_fast_fpcr();
            t_onWorker = true;
            const char *statsValue = std::getenv("PS2X_MTVU_STATS");
            const bool stats = statsValue && *statsValue && *statsValue != '0';
            using Clock = std::chrono::steady_clock;
            Clock::duration busyTime{};
            Clock::time_point windowStart = Clock::now();
            uint64_t windowField = worker.memory->gs().vsyncTick.load();
            uint64_t windowCycles = 0u;
            for (;;)
            {
                Job job;
                bool wakeIdleAfterPop = false;
                {
                    std::unique_lock<std::mutex> lock(worker.mutex);
                    if (!worker.stop && worker.jobs.empty())
                    {
                        WaiterCountGuard wg(worker.workWaiters);
                        worker.workCv.wait(lock, [&]
                                           { return worker.stop || !worker.jobs.empty(); });
                    }
                    if (worker.stop && worker.jobs.empty())
                    {
                        s_queueDepth.store(0u, std::memory_order_release);
                        return;
                    }
                    job = std::move(worker.jobs.front());
                    worker.jobs.pop_front();
                    s_queueDepth.store(static_cast<uint32_t>(worker.jobs.size()), std::memory_order_release);
                    s_runningLiveFrame.store(job.hasLiveListed ? job.enqueueFrameSeq : kNoLiveFrame, std::memory_order_release);
                    recomputeOldestLiveFrameLocked(worker.jobs);
                    worker.busy = true;
                    s_vuLiveStage.store("busy", std::memory_order_relaxed);
                    wakeIdleAfterPop = worker.idleWaiters > 0u;
                }
                if (wakeIdleAfterPop)
                    worker.idleCv.notify_all();
                const Clock::time_point jobStart = Clock::now();
                traceEvent('S');
#if !defined(__aarch64__) && !defined(_M_ARM64)
                _mm_setcsr(job.mxcsr);
#endif
                t_fbrst = job.fbrst;
                PS2Memory &memory = *worker.memory;
                const ListedObserver listedObserver = s_listedObserver.load(std::memory_order_relaxed);
                if (listedObserver)
                    for (const Item &item : job.items)
                        if (item.kind == ItemKind::Vif1 && (!item.listed.empty() || !item.data.empty()))
                            listedObserver(item.listed, item.data.data(), item.data.size(), 0);
                const bool dpVu = godhand::deepprof::active();
                const Clock::time_point vifStart = dpVu ? Clock::now() : Clock::time_point{};
                for (Item &item : job.items)
                {
                    if (item.data.empty() && !item.listed.live)
                        continue;
                    if (item.kind == ItemKind::GifPath3)
                        memory.submitGifPacket(GifPathId::Path3, item.data.data(), static_cast<uint32_t>(item.data.size()), false);
                    else if (item.listed.live)
                        memory.processVIF1Listed(item.data.data(), static_cast<uint32_t>(item.data.size()), item.listed);
                    else
                        memory.processVIF1Data(item.data.data(), static_cast<uint32_t>(item.data.size()));
                }
                const Clock::time_point drainStart = dpVu ? Clock::now() : Clock::time_point{};
                if (dpVu)
                    s_profVifExecNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(drainStart - vifStart).count()), std::memory_order_relaxed);
                if (memory.m_gifArbiter)
                    memory.m_gifArbiter->drain();
                if (dpVu)
                    s_profGifDrainNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - drainStart).count()), std::memory_order_relaxed);
                if (s_vu1ReaderReady.load(std::memory_order_acquire))
                    s_vu1Completed.store(s_vu1CycleReader(), std::memory_order_release);
                if (job.hasLiveListed)
                {
                    bool wakeBeforePublish = false;
                    {
                        std::lock_guard<std::mutex> lock(worker.mutex);
                        s_runningLiveFrame.store(kNoLiveFrame, std::memory_order_release);
                        recomputeOldestLiveFrameLocked(worker.jobs);
                        wakeBeforePublish = worker.idleWaiters > 0u;
                    }
                    if (wakeBeforePublish)
                        worker.idleCv.notify_all();
                }
                const Clock::time_point pubStart = dpVu ? Clock::now() : Clock::time_point{};
                publishGif(worker.gif);
                if (dpVu)
                    s_profGifPublishNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - pubStart).count()), std::memory_order_relaxed);
                traceEvent('E');
                if (stats)
                {
                    const Clock::time_point now = Clock::now();
                    busyTime += now - jobStart;
                    if (now - windowStart >= std::chrono::seconds(2))
                    {
                        const uint64_t field = worker.memory->gs().vsyncTick.load();
                        const double window = std::chrono::duration<double>(now - windowStart).count();
                        const double busy = std::chrono::duration<double>(busyTime).count();
                        const uint64_t fields = field > windowField ? field - windowField : 1u;
                        const uint64_t cycles = s_vu1Completed.load(std::memory_order_acquire);
                        std::fprintf(stderr, "[mtvu] field %llu: %.1f fields/s, VU busy %.0f%%, %.2f ms VU work per field, %.2f M VU cycles per field\n",
                                     static_cast<unsigned long long>(field), fields / window, 100.0 * busy / window, 1000.0 * busy / fields,
                                     static_cast<double>(cycles >= windowCycles ? cycles - windowCycles : cycles) / fields / 1000000.0);
                        std::fflush(stderr);
                        busyTime = {};
                        windowStart = now;
                        windowField = field;
                        windowCycles = cycles;
                    }
                }
                {
                    constexpr size_t kMaxSpareBuffers = 256u;
                    constexpr size_t kMaxSpareBufferBytes = 4u * 1024u * 1024u;
                    SpinLockGuard poolGuard(worker.poolLock);
                    for (Item &item : job.items)
                    {
                        if (!item.listed.ownedBytes.empty())
                            recycleOwnedBuffer(std::move(item.listed.ownedBytes));
                        item.listed.clear();
                        const size_t cap = item.data.capacity();
                        if (cap != 0u && worker.spareBuffers.size() < kMaxSpareBuffers &&
                            worker.spareBufferBytes + cap <= kMaxSpareBufferBytes)
                        {
                            item.data.clear();
                            worker.spareBufferBytes += cap;
                            worker.spareBuffers.push_back(std::move(item.data));
                        }
                    }
                    job.items.clear();
                    if (worker.spareItemBags.size() < 32u && job.items.capacity() != 0u)
                        worker.spareItemBags.push_back(std::move(job.items));
                }
                bool wakeIdleDone = false;
                {
                    std::lock_guard<std::mutex> lock(worker.mutex);
                    worker.busy = false;
                    s_vuLiveStage.store("idle", std::memory_order_relaxed);
                    s_runningLiveFrame.store(kNoLiveFrame, std::memory_order_release);
                    recomputeOldestLiveFrameLocked(worker.jobs);
                    wakeIdleDone = worker.idleWaiters > 0u;
                }
                if (wakeIdleDone)
                    worker.idleCv.notify_all();
            }
        }
    }

    void setDefaultEnabled(bool value)
    {
        s_defaultEnabled.store(value, std::memory_order_relaxed);
    }

    void setHostPacingDefault(bool value)
    {
        s_hostPacingDefault.store(value, std::memory_order_relaxed);
    }

    void setFbrstProvider(std::function<uint32_t()> provider)
    {
        SpinLockGuard guard(s_fbrstLock);
        s_fbrstProvider = std::move(provider);
        s_fbrstReady.store(static_cast<bool>(s_fbrstProvider), std::memory_order_release);
    }

    bool onWorker()
    {
        return t_onWorker;
    }

    bool onAsyncThread()
    {
        return t_onWorker || t_onGifStage;
    }

    void traceEvent(char code, uint32_t arg) noexcept
    {
        struct Record
        {
            int64_t us;
            uint32_t arg;
            char code;
            char thread;
        };
        constexpr size_t kCapacity = 200000u;
        static const double delay = [] { const char *v = std::getenv("PS2X_MTVU_TRACE"); return v && *v ? std::atof(v) : -1.0; }();
        if (delay < 0.0)
            return;
        static const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        static Record *records = new Record[kCapacity];
        static std::atomic<size_t> next{0u};
        static std::atomic<size_t> written{0u};
        const auto now = std::chrono::steady_clock::now();
        const int64_t us = std::chrono::duration_cast<std::chrono::microseconds>(now - start).count();
        if (us < static_cast<int64_t>(delay * 1e6))
            return;
        const size_t index = next.fetch_add(1u, std::memory_order_relaxed);
        if (index >= kCapacity)
            return;
        // Thread letters: v = VUThread, g = GIFThread, e = any other (in practice the game thread).
        const char thread = t_onWorker ? 'v' : t_onGifStage ? 'g' : 'e';
        records[index] = Record{us, arg, code, thread};
        if (written.fetch_add(1u, std::memory_order_acq_rel) + 1u != kCapacity)
            return;
        if (FILE *out = std::fopen("mtvu_trace.txt", "w"))
        {
            for (size_t i = 0; i < kCapacity; ++i)
                std::fprintf(out, "%lld %c %x %c\n", static_cast<long long>(records[i].us), records[i].code, records[i].arg,
                             records[i].thread);
            std::fclose(out);
            std::fprintf(stderr, "[mtvu] trace written to mtvu_trace.txt\n");
        }
    }

    void setListedObserver(ListedObserver observer)
    {
        s_listedObserver.store(observer, std::memory_order_relaxed);
    }

    void setGifObservers(const GifObservers *observers)
    {
        s_gifObservers.store(observers, std::memory_order_relaxed);
    }

    void setGifProcessor(std::function<void(const uint8_t *, uint32_t)> processor)
    {
        std::lock_guard<std::mutex> lock(s_bindMutex);
        s_gifProcessor = std::move(processor);
    }

    bool postGifStallRelease()
    {
        Worker *worker = s_worker;
        if (!worker)
            return false;
        bool wakeWorker = false;
        {
            std::lock_guard<std::mutex> lock(worker->gif.mutex);
            s_stallReleaseRequested.store(true, std::memory_order_release);
            wakeWorker = worker->gif.workWaiters > 0u;
        }
        if (wakeWorker)
            worker->gif.workCv.notify_one();
        return true;
    }

    bool submitGif(const uint8_t *data, uint32_t sizeBytes)
    {
        if (!t_onWorker)
            return false;
        Worker *worker = s_worker;
        if (!worker)
            return false;
        GifStage &stage = worker->gif;
        GifChunk &chunk = stage.current;
        GifPacketRef packet;
        packet.offset = static_cast<uint32_t>(chunk.data.size());
        packet.size = sizeBytes;
#if !defined(__aarch64__) && !defined(_M_ARM64)
        packet.mxcsr = _mm_getcsr();
#endif
        packet.path = g_gsTracePath;
        if (chunk.data.capacity() < kGifChunkBytes)
            chunk.data.reserve(kGifChunkBytes);
        const size_t oldSize = chunk.data.size();
        chunk.data.resize(oldSize + sizeBytes);
        std::memcpy(chunk.data.data() + oldSize, data, sizeBytes);
        chunk.packets.push_back(packet);
        // PATH1 (XGKICK) output goes to the GIF thread while the VU1 job still runs, instead of after it: the GS front
        // end overlaps the microprogram. Order is unchanged (chunks are processed in sequence). PS2X_MTVU_STREAM=0 off.
        static const bool stream = [] { const char *v = std::getenv("PS2X_MTVU_STREAM"); return !(v && *v == '0'); }();
        if (chunk.data.size() >= kGifChunkBytes || (stream && packet.path == 1 && chunk.data.size() >= 32u * 1024u))
            publishGif(stage);
        return true;
    }

    uint32_t currentFbrst()
    {
        return t_fbrst;
    }

    bool active(PS2Memory &memory)
    {
        if (t_onWorker)
            return false;
        Worker *worker = s_worker;
        if (worker)
            return worker->memory == &memory;
        if (!enabled())
            return false;
        std::lock_guard<std::mutex> lock(s_bindMutex);
        if (!s_worker)
        {
            auto *created = new Worker();
            created->memory = &memory;
            created->gif.thread = std::thread([created]
                                              { runGif(created->gif); });
            created->thread = std::thread([created]
                                          { run(*created); });
            s_worker.store(created);
        }
        return s_worker.load()->memory == &memory;
    }

    ps2x::NoInitByteVector takeBuffer()
    {
        Worker *worker = s_worker.load(std::memory_order_acquire);
        if (!worker)
            return {};
        SpinLockGuard guard(worker->poolLock);
        if (worker->spareBuffers.empty())
            return {};
        ps2x::NoInitByteVector buffer = std::move(worker->spareBuffers.back());
        worker->spareBuffers.pop_back();
        const size_t cap = buffer.capacity();
        worker->spareBufferBytes = worker->spareBufferBytes >= cap ? (worker->spareBufferBytes - cap) : 0u;
        return buffer;
    }

    std::vector<Item> takeItemBag()
    {
        Worker *worker = s_worker.load(std::memory_order_acquire);
        if (!worker)
            return {};
        SpinLockGuard guard(worker->poolLock);
        if (worker->spareItemBags.empty())
            return {};
        std::vector<Item> bag = std::move(worker->spareItemBags.back());
        worker->spareItemBags.pop_back();
        bag.clear();
        return bag;
    }

    void recycleItemBag(std::vector<Item> &&items)
    {
        Worker *worker = s_worker.load(std::memory_order_acquire);
        if (!worker)
            return;
        items.clear();
        if (items.capacity() == 0u)
            return;
        SpinLockGuard guard(worker->poolLock);
        if (worker->spareItemBags.size() < 32u)
            worker->spareItemBags.push_back(std::move(items));
    }

    void enqueue(PS2Memory &memory, std::vector<Item> &&items)
    {
        Worker *worker = s_worker.load(std::memory_order_acquire);
        if (!worker || worker->memory != &memory || items.empty())
            return;
        Job job;
        job.items = std::move(items);
#if !defined(__aarch64__) && !defined(_M_ARM64)
        job.mxcsr = _mm_getcsr();
#endif
        if (s_fbrstReady.load(std::memory_order_acquire))
        {
            SpinLockGuard guard(s_fbrstLock);
            job.fbrst = s_fbrstProvider ? s_fbrstProvider() : 0u;
        }
        traceEvent('K', static_cast<uint32_t>(job.items.size()));
        for (const Item &item : job.items)
        {
            if (item.listed.live)
            {
                job.hasLiveListed = true;
                break;
            }
        }
        job.enqueueFrameSeq = s_currentGameFrame.load(std::memory_order_acquire);
        // Under queue backpressure (2+ jobs already waiting), snapshot zero-copy listed pieces into a pooled
        // ownedBytes buffer *outside* worker->mutex so VUThread is never blocked behind a multi-MB memcpy/mmap.
        if (job.hasLiveListed && s_queueDepth.load(std::memory_order_relaxed) >= 2u)
            detachLiveListedJob(job);
        bool wakeWorker = false;
        {
            std::unique_lock<std::mutex> lock(worker->mutex);
            uint32_t maxJobs = g_maxQueuedJobs.load(std::memory_order_relaxed);
            if (maxJobs == 0u)
                maxJobs = 1u;
            if (worker->jobs.size() >= maxJobs && !worker->stop)
            {
                const auto waitStart = std::chrono::steady_clock::now();
                WaiterCountGuard wg(worker->idleWaiters);
                while (worker->jobs.size() >= maxJobs && !worker->stop)
                {
                    worker->idleCv.wait_for(lock, std::chrono::milliseconds(5), [&]
                                            {
                                                uint32_t limit = g_maxQueuedJobs.load(std::memory_order_relaxed);
                                                if (limit == 0u)
                                                    limit = 1u;
                                                return worker->stop || worker->jobs.size() < limit;
                                            });
                    maxJobs = g_maxQueuedJobs.load(std::memory_order_relaxed);
                    if (maxJobs == 0u)
                        maxJobs = 1u;
                }
                const auto waitedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now() - waitStart).count();
                if (waitedNs > 0)
                {
                    g_perfHostWaitNs.fetch_add(static_cast<uint64_t>(waitedNs), std::memory_order_relaxed);
                    if (godhand::deepprof::active())
                        godhand::deepprof::recordHostWait(godhand::deepprof::kHostWaitVu1QueueFull, static_cast<uint64_t>(waitedNs));
                }
            }
            // Under queue backpressure (2+ jobs already waiting), snapshot zero-copy listed pieces into
            // ownedBytes immediately so EE frame flips never stall on or race with queued guest RDRAM pointers.
            if (job.hasLiveListed && worker->jobs.size() >= 2u)
                detachLiveListedJobLocked(job);
            worker->jobs.push_back(std::move(job));
            const uint32_t newDepth = static_cast<uint32_t>(worker->jobs.size());
            s_queueDepth.store(newDepth, std::memory_order_release);
            if (godhand::deepprof::active())
                godhand::deepprof::recordAsyncVifQueue(newDepth, 0u);
            recomputeOldestLiveFrameLocked(worker->jobs);
            wakeWorker = worker->workWaiters > 0u;
        }
        if (wakeWorker)
            worker->workCv.notify_one();
    }

    void setQueueLimits(uint32_t maxQueuedJobs, uint32_t maxQueuedGifBytes)
    {
        if (maxQueuedJobs < 1u)
            maxQueuedJobs = 1u;
        if (maxQueuedGifBytes < 64u * 1024u)
            maxQueuedGifBytes = 64u * 1024u;
        g_maxQueuedJobs.store(maxQueuedJobs, std::memory_order_release);
        g_maxQueuedGifBytes.store(maxQueuedGifBytes, std::memory_order_release);
        if (Worker *worker = s_worker.load(std::memory_order_acquire))
        {
            worker->idleCv.notify_all();
            worker->gif.idleCv.notify_all();
        }
    }

    void getQueueLimits(uint32_t &outMaxQueuedJobs, uint32_t &outMaxQueuedGifBytes)
    {
        outMaxQueuedJobs = g_maxQueuedJobs.load(std::memory_order_acquire);
        outMaxQueuedGifBytes = g_maxQueuedGifBytes.load(std::memory_order_acquire);
    }

    namespace
    {
        void detachLiveListedJob(Job &j)
        {
            if (!j.hasLiveListed)
                return;
            const bool dp = godhand::deepprof::active();
            const auto t0 = dp ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            for (Item &item : j.items)
            {
                if (!item.listed.live)
                    continue;
                size_t totalBytes = 0u;
                for (const ps2x::listed::Piece &p : item.listed.pieces)
                    totalBytes += p.len;
                item.listed.ownedBytes = takeOwnedBuffer(totalBytes);
                if (dp && totalBytes > 0u)
                    godhand::deepprof::recordAsyncVifQueue(s_queueDepth.load(std::memory_order_relaxed), static_cast<uint32_t>(totalBytes));
                size_t off = 0u;
                for (ps2x::listed::Piece &p : item.listed.pieces)
                {
                    if (p.len > 0u && p.src)
                        std::memcpy(item.listed.ownedBytes.data() + off, p.src, p.len);
                    p.src = item.listed.ownedBytes.data() + off;
                    off += p.len;
                }
            }
            j.hasLiveListed = false;
            if (dp)
                s_profDetachCopyNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
        }

        void detachLiveListedJobLocked(Job &j)
        {
            detachLiveListedJob(j);
        }
    }

    void notifyGameFrame()
    {
        const uint64_t cur = s_currentGameFrame.fetch_add(1u, std::memory_order_acq_rel) + 1u;
        if (cur < 2u)
            return;
        const uint64_t oldest = s_oldestLiveListedFrame.load(std::memory_order_acquire);
        if (oldest == kNoLiveFrame || (cur - oldest) < 2u)
            return;
        Worker *worker = s_worker.load(std::memory_order_acquire);
        if (!worker)
            return;
        std::unique_lock<std::mutex> lock(worker->mutex);
        const uint64_t cutoffFrame = cur - 2u;
        bool detachedAny = false;
        for (Job &j : worker->jobs)
        {
            if (j.hasLiveListed && j.enqueueFrameSeq <= cutoffFrame)
            {
                detachLiveListedJobLocked(j);
                detachedAny = true;
            }
        }
        if (detachedAny)
            recomputeOldestLiveFrameLocked(worker->jobs);
        const uint64_t running = s_runningLiveFrame.load(std::memory_order_acquire);
        if (!worker->stop && running != kNoLiveFrame && running <= cutoffFrame)
        {
            const auto waitStart = std::chrono::steady_clock::now();
            WaiterCountGuard wg(worker->idleWaiters);
            // Never return while VUThread is actively reading un-copied guest RDRAM pointers from this
            // frame half; returning early allows EE to overwrite live DMA/vertex data and corrupts VU1.
            worker->idleCv.wait(lock, [&]
                                {
                                    if (worker->stop)
                                        return true;
                                    const uint64_t curRun = s_runningLiveFrame.load(std::memory_order_acquire);
                                    return curRun == kNoLiveFrame || curRun > cutoffFrame;
                                });
            const auto waitedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now() - waitStart).count();
            if (waitedNs > 0)
            {
                g_perfHostWaitNs.fetch_add(static_cast<uint64_t>(waitedNs), std::memory_order_relaxed);
                if (godhand::deepprof::active())
                    godhand::deepprof::recordHostWait(godhand::deepprof::kHostWaitZeroCopyLiveFrame, static_cast<uint64_t>(waitedNs));
            }
        }
    }

    bool safeForZeroCopyListed()
    {
        const uint64_t oldest = s_oldestLiveListedFrame.load(std::memory_order_acquire);
        if (oldest == kNoLiveFrame)
            return true;
        const uint64_t cur = s_currentGameFrame.load(std::memory_order_acquire);
        return cur <= oldest || (cur - oldest) < 2u;
    }

    extern "C" uint32_t ps2_async_vif_get_queue_depth()
    {
        return s_queueDepth.load(std::memory_order_acquire);
    }

    extern "C" const char *godhand_vu_live_stage()
    {
        return s_vuLiveStage.load(std::memory_order_relaxed);
    }

    extern "C" void ps2_async_vif_set_queue_limits(uint32_t maxQueuedJobs, uint32_t maxQueuedGifBytes)
    {
        ps2x::asyncvif::setQueueLimits(maxQueuedJobs, maxQueuedGifBytes);
    }

    extern "C" void ps2_async_vif_get_queue_limits(uint32_t *outMaxQueuedJobs, uint32_t *outMaxQueuedGifBytes)
    {
        if (outMaxQueuedJobs)
            *outMaxQueuedJobs = g_maxQueuedJobs.load(std::memory_order_acquire);
        if (outMaxQueuedGifBytes)
            *outMaxQueuedGifBytes = g_maxQueuedGifBytes.load(std::memory_order_acquire);
    }

    extern "C" void godhand_async_vif_get_prof_stats(
        uint64_t *vifExecNs, uint64_t *gifDrainNs, uint64_t *gifPublishNs,
        uint64_t *detachCopyNs, uint64_t *poolHits, uint64_t *poolMisses,
        uint64_t *queuedGifBytes, uint64_t *ownedPoolBytes)
    {
        if (vifExecNs) *vifExecNs = s_profVifExecNs.load(std::memory_order_relaxed);
        if (gifDrainNs) *gifDrainNs = s_profGifDrainNs.load(std::memory_order_relaxed);
        if (gifPublishNs) *gifPublishNs = s_profGifPublishNs.load(std::memory_order_relaxed);
        if (detachCopyNs) *detachCopyNs = s_profDetachCopyNs.load(std::memory_order_relaxed);
        if (poolHits) *poolHits = s_profDetachPoolHits.load(std::memory_order_relaxed);
        if (poolMisses) *poolMisses = s_profDetachPoolMisses.load(std::memory_order_relaxed);
        if (queuedGifBytes) *queuedGifBytes = s_profQueuedGifBytes.load(std::memory_order_relaxed);
        if (ownedPoolBytes)
        {
            SpinLockGuard g(s_ownedPoolLock);
            *ownedPoolBytes = s_ownedPoolBytes;
        }
    }

    namespace
    {
        struct Vu1Timing
        {
            Vu1TimingHooks hooks;
            bool enabled = false;
            double scale = 1.0;
            bool primed = false;
            uint64_t accounted = 0;
            uint64_t busyUntil = 0;
            bool kickPending = false;
            uint64_t kickCycle = 0;
            bool blocking = false;
            bool hostPacing = false;
            uint64_t hostKickCycle = 0u;
            std::chrono::steady_clock::time_point hostKickTime{};
        };

        Vu1Timing &vu1Timing()
        {
            static Vu1Timing timing;
            return timing;
        }

        void syncVu(PS2Memory &memory)
        {
            if (t_onWorker)
                return;
            Worker *worker = s_worker;
            if (!worker || worker->memory != &memory)
                return;
            std::unique_lock<std::mutex> lock(worker->mutex);
            if (!(worker->jobs.empty() && !worker->busy))
            {
                WaiterCountGuard wg(worker->idleWaiters);
                worker->idleCv.wait_for(lock, std::chrono::milliseconds(100), [&]
                                    { return worker->jobs.empty() && !worker->busy; });
            }
        }
    }

    void setVu1Timing(Vu1TimingHooks hooks)
    {
        Vu1Timing &timing = vu1Timing();
        timing = Vu1Timing{};
        timing.hooks = std::move(hooks);
        double scale = 1.0;
        if (const char *value = std::getenv("PS2X_VU1_TIMING"))
            scale = std::atof(value);
        timing.scale = scale;
        timing.enabled = scale > 0.0 && timing.hooks.eeCycle && timing.hooks.vu1Cycles && timing.hooks.consumeEeCycles;
        const char *blocking = std::getenv("PS2X_VU1_TIMING_SYNC");
        timing.blocking = blocking && *blocking && *blocking != '0';
        const char *hostPacing = std::getenv("PS2X_VU1_HOST_PACING");
        timing.hostPacing = hostPacing && *hostPacing ? *hostPacing != '0' : s_hostPacingDefault.load(std::memory_order_relaxed);
        if (timing.enabled && !s_vu1ReaderReady.load(std::memory_order_acquire))
        {
            s_vu1CycleReader = timing.hooks.vu1Cycles;
            s_vu1ReaderReady.store(true, std::memory_order_release);
        }
    }

    void vu1Kick()
    {
        Vu1Timing &timing = vu1Timing();
        if (!timing.enabled || t_onWorker)
            return;
        if (timing.hostPacing)
        {
            timing.hostKickCycle = timing.hooks.eeCycle();
            timing.hostKickTime = std::chrono::steady_clock::now();
        }
        if (timing.kickPending)
            return;
        timing.kickPending = true;
        timing.kickCycle = timing.hooks.eeCycle();
    }

    bool vblankWaitEnabled()
    {
#if defined(__ANDROID__)
        // On Android, enqueue() already bounds the MTVU queue and GS downloads sync explicitly.
        // Returning false here stops EEThread from stalling up to 12ms at every VBlank waiting for
        // VUThread and GIFThread to drain, enabling true 3-core parallel pipeline overlap!
        static const bool enabled = [] { const char *v = std::getenv("PS2X_MTVU_VBLANK_WAIT"); return v && *v == '1'; }();
        return enabled;
#else
        static const bool enabled = [] { const char *v = std::getenv("PS2X_MTVU_VBLANK_WAIT"); return !(v && *v == '0'); }();
        return enabled;
#endif
    }

    bool pipelineBusy(PS2Memory &memory)
    {
        Worker *worker = s_worker;
        if (!worker || worker->memory != &memory)
            return false;
        {
            std::lock_guard<std::mutex> lock(worker->mutex);
            if (worker->busy || !worker->jobs.empty())
                return true;
        }
        std::lock_guard<std::mutex> lock(worker->gif.mutex);
        return worker->gif.busy || !worker->gif.chunks.empty();
    }

    bool waitPipelineIdle(PS2Memory &memory, std::chrono::microseconds timeout)
    {
        Worker *worker = s_worker;
        if (!worker || worker->memory != &memory)
            return false;
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        {
            std::unique_lock<std::mutex> lock(worker->mutex);
            if (!(worker->jobs.empty() && !worker->busy))
            {
                WaiterCountGuard wg(worker->idleWaiters);
                if (!worker->idleCv.wait_until(lock, deadline, [&] { return worker->jobs.empty() && !worker->busy; }))
                    return true;
            }
        }
        {
            GifStage &stage = worker->gif;
            std::unique_lock<std::mutex> lock(stage.mutex);
            if (!(stage.chunks.empty() && !stage.busy))
            {
                WaiterCountGuard wg(stage.idleWaiters);
                if (!stage.idleCv.wait_until(lock, deadline, [&] { return stage.chunks.empty() && !stage.busy; }))
                    return true;
            }
        }
        return pipelineBusy(memory);
    }

    bool waitQueueBelow(PS2Memory &memory, uint32_t maxJobs, std::chrono::microseconds timeout)
    {
        if (s_queueDepth.load(std::memory_order_acquire) < maxJobs)
            return false;
        Worker *worker = s_worker;
        if (!worker || worker->memory != &memory)
            return false;
        std::unique_lock<std::mutex> lock(worker->mutex);
        if (worker->jobs.size() < maxJobs || worker->stop)
            return false;
        WaiterCountGuard wg(worker->idleWaiters);
        return !worker->idleCv.wait_for(lock, timeout, [&]
                                        { return worker->stop || worker->jobs.size() < maxJobs; });
    }

    bool waitVuIdle(std::chrono::microseconds timeout)
    {
        Worker *worker = s_worker;
        if (!worker || t_onWorker)
            return true;
        std::unique_lock<std::mutex> lock(worker->mutex);
        if (worker->jobs.empty() && !worker->busy)
            return true;
        WaiterCountGuard wg(worker->idleWaiters);
        return worker->idleCv.wait_for(lock, timeout, [&]
                                        { return worker->jobs.empty() && !worker->busy; });
    }

    bool vu1Busy(PS2Memory &memory)
    {
#if defined(__ANDROID__)
        // CRITICAL PERFORMANCE FIX:
        // With MTVU enabled on Android, VUThread runs on a dedicated CPU core in parallel with EEThread.
        // Calling timing.hooks.consumeEeCycles(timing.busyUntil - now) here was adding 8M-15M VU1 cycles
        // directly onto m_eeCycle in 3D scenes, blowing past the 4,915,298 VBlank budget after just 3ms
        // of real EE work and putting EEThread to sleep for 12ms per VBlank (causing 7-8 Game EE FPS)!
        // Because function_hooks.cpp locks 0x00747A09 = 0x02 (2 VBlanks/frame) and 0x00747A14 = 1.0f,
        // returning false here keeps Game EE capped at an authentic 30.0 FPS with zero cycle theft!
        (void)memory;
        return false;
#else
        Vu1Timing &timing = vu1Timing();
        if (!timing.enabled || t_onWorker)
            return false;
        Worker *worker = s_worker;
        const bool async = !timing.blocking && timing.primed && worker && worker->memory == &memory;
        if (!async)
            syncVu(memory);
        const uint64_t total = async ? std::max(timing.accounted, s_vu1Completed.load(std::memory_order_acquire)) : timing.hooks.vu1Cycles();
        uint64_t now = timing.hooks.eeCycle();
        if (!timing.primed)
        {
            timing.primed = true;
            timing.accounted = total;
            timing.busyUntil = now;
            timing.kickPending = false;
            return false;
        }
        if (total > timing.accounted)
        {
            const uint64_t work = static_cast<uint64_t>(static_cast<double>(total - timing.accounted) * timing.scale);
            const uint64_t start = timing.kickPending ? std::max(timing.busyUntil, timing.kickCycle) : timing.busyUntil;
            timing.busyUntil = start + work;
            timing.accounted = total;
            timing.kickPending = false;
        }
        if (now >= timing.busyUntil)
            return false;
        timing.hooks.consumeEeCycles(timing.busyUntil - now);
        now = timing.hooks.eeCycle();
        return now < timing.busyUntil;
#endif
    }

    void sync(PS2Memory &memory)
    {
        if (t_onWorker)
            return;
        Worker *worker = s_worker;
        if (!worker || worker->memory != &memory)
            return;
        traceEvent('W', vu1Timing().hooks.eeCycle ? static_cast<uint32_t>(vu1Timing().hooks.eeCycle() >> 10) : 0u); // EE cycle / 1024
        {
            std::unique_lock<std::mutex> lock(worker->mutex);
            if (!(worker->jobs.empty() && !worker->busy))
            {
                WaiterCountGuard wg(worker->idleWaiters);
                worker->idleCv.wait_for(lock, std::chrono::milliseconds(100), [&]
                                    { return worker->jobs.empty() && !worker->busy; });
            }
        }
        GifStage &stage = worker->gif;
        std::unique_lock<std::mutex> lock(stage.mutex);
        if (!(stage.chunks.empty() && !stage.busy))
        {
            WaiterCountGuard wg(stage.idleWaiters);
            stage.idleCv.wait_for(lock, std::chrono::milliseconds(100), [&]
                              { return stage.chunks.empty() && !stage.busy; });
        }
        traceEvent('w');
    }

    void stop(PS2Memory &memory)
    {
        Worker *worker = nullptr;
        {
            std::lock_guard<std::mutex> lock(s_bindMutex);
            if (!s_worker.load() || s_worker.load()->memory != &memory)
                return;
            worker = s_worker;
            s_worker.store(nullptr);
        }
        {
            std::lock_guard<std::mutex> lock(worker->mutex);
            worker->stop = true;
        }
        worker->idleCv.notify_all();
        worker->workCv.notify_all();
        if (worker->thread.joinable())
            worker->thread.join();
        s_queueDepth.store(0u, std::memory_order_release);
        s_queueDepth.store(0u, std::memory_order_release);
        s_runningLiveFrame.store(kNoLiveFrame, std::memory_order_release);
        s_oldestLiveListedFrame.store(kNoLiveFrame, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(worker->gif.mutex);
            worker->gif.stop = true;
        }
        worker->gif.workCv.notify_all();
        worker->gif.idleCv.notify_all();
        if (worker->gif.thread.joinable())
            worker->gif.thread.join();
        delete worker;
    }

    void saveTimingState(ps2x::state::Writer &out)
    {
        Vu1Timing &timing = vu1Timing();
        ps2x::state::fields(out, timing.primed, timing.accounted, timing.busyUntil, timing.kickPending, timing.kickCycle);
    }

    void loadTimingState(ps2x::state::Reader &in)
    {
        Vu1Timing &timing = vu1Timing();
        ps2x::state::fields(in, timing.primed, timing.accounted, timing.busyUntil, timing.kickPending, timing.kickCycle);
        timing.hostKickCycle = timing.hooks.eeCycle ? timing.hooks.eeCycle() : 0u;
        timing.hostKickTime = std::chrono::steady_clock::now();
        if (s_vu1ReaderReady.load(std::memory_order_acquire))
            s_vu1Completed.store(s_vu1CycleReader(), std::memory_order_release);
    }
}
