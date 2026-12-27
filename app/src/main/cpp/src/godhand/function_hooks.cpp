#include "godhand/function_hooks.h"
#include "godhand/azel_character.h"
#include "godhand/frame_patches.h"
#include "kamite/audio/spu2.h"
#include "godhand/godhand_perf.h"
#include "godhand/freeze_watchdog.h"
#include "godhand/log.h"
#include "godhand/module_registry.h"
#include "godhand/sha256.h"
#include "cheats_engine.h"
#include "godhand_patches_mobile.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_save_state.h"
#include "runtime/ee_scheduler.h"
#include "runtime/deep_profiler.h"
#include "runtime/ps2_async_vif.h"
#include "ps2_runtime.h"
// Guest RAM ranges the runtime reserves for itself (RPC/TLS/boot-mode pools, callback stacks, legacy pools); only
// constants, checked against the DLL slot hole below.
#include "../../runtime/ps2xRuntime/src/lib/Kernel/GuestKernelMemory.h"
#include "../../runtime/ps2xRuntime/src/lib/Kernel/Stubs/GS.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <iomanip>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>
#if defined(__ANDROID__)
#include <android/log.h>
#endif

extern "C" float godhand_get_bgm_volume();
extern "C" void godhand_reassert_thread_affinities();

extern "C" void ps2x_ee_begin_cheap_guest_work() noexcept;
extern "C" void ps2x_ee_end_cheap_guest_work() noexcept;
extern "C" void godhand_deep_prof_log_note(const char *line);
extern "C" int godhand_deep_prof_is_in_cutscene();

namespace godhand
{
    namespace
    {
        constexpr uint32_t kBgmPool = 0x5FEE00u + 0x2380u;
        constexpr uint32_t kBgmNodeSize = 0xDCu;
        constexpr uint32_t kBgmNodeCount = 16u;
        constexpr uint32_t kStreamVolume1 = 0x00373FF0u;
        constexpr uint32_t kStreamVolumeN = 0x003745C0u;

        static GuestFunction s_origStreamVolume1 = nullptr;
        static GuestFunction s_origStreamVolumeN = nullptr;

        std::atomic<float> s_musicGain{1.0f};
        std::atomic<float> s_voicesGain{1.0f};
        std::atomic<bool> s_streamVolumesDirty{false};

        struct StreamCall
        {
            uint32_t node = 0;
            uint32_t category = 0;
            int32_t channel = -1;
            float volume = 1.0f;
        };

        std::mutex s_streamMutex;
        std::vector<StreamCall> s_streamCalls;

        void recordStreamCall(uint32_t node, uint32_t category, int32_t channel, float volume)
        {
            std::lock_guard<std::mutex> lock(s_streamMutex);
            auto it = std::find_if(s_streamCalls.begin(), s_streamCalls.end(),
                                   [&](const StreamCall &c) { return c.node == node && c.channel == channel; });
            if (it == s_streamCalls.end())
                s_streamCalls.push_back({node, category, channel, volume});
            else
                *it = {node, category, channel, volume};
        }

        bool isMusicNode(const uint8_t *rdram, uint32_t node)
        {
            if (!rdram || node < kBgmPool || node >= kBgmPool + kBgmNodeSize * kBgmNodeCount ||
                (node - kBgmPool) % kBgmNodeSize != 0u)
                return false;
            int32_t bank = 0;
            std::memcpy(&bank, rdram + node + 0x8Cu, sizeof(bank));
            return (bank - 0x80) != 1; // Bank 0 = BGM; Bank 1 = cutscene dialogue/voices
        }

        float gainOf(float percent)
        {
            float v = std::clamp(percent, 0.0f, 1.0f);
            return v * v;
        }

        struct Hook
        {
            FunctionBinding binding;
            GuestFunction original = nullptr;
            GuestFunction behind = nullptr; // replaceBehindObservers: runs in original's place, after observers
            std::vector<EntryObserver> observers;
            bool under = false; // keepUnderHooks: trampoline stays under every later replace()
        };

        std::mutex g_mutex;
        std::unordered_map<uint32_t, Hook> g_hooks;

        // Lock-free reader snapshot: rebuilt under g_mutex whenever observers/behind change and published via one
        // atomic release store so calls cost an atomic load + binary search instead of locking g_mutex.
        struct ObservedEntry
        {
            uint32_t address = 0;
            GuestFunction original = nullptr;
            std::vector<EntryObserver> observers;
        };
        using ObservedTable = std::vector<ObservedEntry>;
        std::atomic<const ObservedTable *> g_observed{nullptr};
        std::vector<std::unique_ptr<const ObservedTable>> g_retiredTables; // protected by g_mutex

        void publishObservedTable()
        {
            auto table = std::make_unique<ObservedTable>();
            for (const auto &[address, hook] : g_hooks)
            {
                if (!hook.observers.empty() || hook.under)
                    table->push_back(ObservedEntry{address, hook.behind ? hook.behind : hook.original, hook.observers});
            }
            std::sort(table->begin(), table->end(),
                      [](const ObservedEntry &a, const ObservedEntry &b) { return a.address < b.address; });
            g_observed.store(table.get(), std::memory_order_release);
            g_retiredTables.push_back(std::move(table));
        }

        const ObservedEntry *findObserved(uint32_t address)
        {
            const ObservedTable *table = g_observed.load(std::memory_order_acquire);
            if (!table)
                return nullptr;
            const auto it = std::lower_bound(table->begin(), table->end(), address,
                                             [](const ObservedEntry &entry, uint32_t value) { return entry.address < value; });
            return (it != table->end() && it->address == address) ? &*it : nullptr;
        }

        const char *statusName(ReplacementStatus status)
        {
            switch (status)
            {
            case ReplacementStatus::Recompiled:
                return "recomp";
            case ReplacementStatus::Observed:
                return "recomp+observed";
            case ReplacementStatus::Native:
                return "native";
            case ReplacementStatus::Hle:
                return "hle";
            case ReplacementStatus::TemporaryStub:
                return "TEMPORARY-STUB";
            }
            return "?";
        }
    }

    void setStreamVolumes(float bgm, float voice)
    {
        s_musicGain.store(gainOf(bgm), std::memory_order_relaxed);
        const float voiceGain = gainOf(voice);
        s_voicesGain.store(voiceGain, std::memory_order_relaxed);
        kamite::audio::setVoicesGain(voiceGain);
        s_streamVolumesDirty.store(true, std::memory_order_release);
    }

    bool checkStreamVolumesDirty()
    {
        return s_streamVolumesDirty.exchange(false, std::memory_order_acq_rel);
    }

    void reapplyStreamVolumes(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!rdram || !ctx || !runtime) return;
        std::vector<StreamCall> calls;
        {
            std::lock_guard<std::mutex> lock(s_streamMutex);
            s_streamCalls.erase(
                std::remove_if(s_streamCalls.begin(), s_streamCalls.end(),
                    [&](const StreamCall &c) {
                        if (c.node < 0x100000u || c.node >= 0x02000000u) return true;
                        uint32_t adxt = 0;
                        std::memcpy(&adxt, rdram + c.node, sizeof(adxt));
                        return adxt == 0u;
                    }),
                s_streamCalls.end());
            calls = s_streamCalls;
        }

        for (const StreamCall &c : calls)
        {
            const R5900Context keepCtx = *ctx;

            const bool music = isMusicNode(rdram, c.node);
            const float gain = (music ? s_musicGain : s_voicesGain).load(std::memory_order_relaxed);

            ctx->f[12] = c.volume * gain;
            SET_GPR_U32(ctx, 4, c.node);
            SET_GPR_U32(ctx, 5, c.category);
            if (c.channel < 0)
            {
                if (s_origStreamVolume1)
                    s_origStreamVolume1(rdram, ctx, runtime);
                if (rdram && c.node >= 0x100000u && c.node < 0x02000000u - 0x20u)
                    std::memcpy(rdram + c.node + 0x14u, &c.volume, sizeof(c.volume));
            }
            else
            {
                SET_GPR_U32(ctx, 6, static_cast<uint32_t>(c.channel));
                if (s_origStreamVolumeN)
                    s_origStreamVolumeN(rdram, ctx, runtime);
                if (rdram && c.node >= 0x100000u && c.node < 0x02000000u - 0x100u) {
                    const uint32_t offset = 0x14u + static_cast<uint32_t>(c.channel >= 0 ? c.channel : 0) * 4u;
                    std::memcpy(rdram + c.node + offset, &c.volume, sizeof(c.volume));
                }
            }

            *ctx = keepCtx;
        }
    }

    FunctionHooks &FunctionHooks::instance()
    {
        static FunctionHooks hooks;
        return hooks;
    }

    void FunctionHooks::attach(PS2Runtime &runtime)
    {
        m_runtime = &runtime;
    }

    GuestFunction FunctionHooks::original(uint32_t address) const
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto it = g_hooks.find(address);
        return it == g_hooks.end() ? nullptr : it->second.original;
    }

    bool FunctionHooks::observeEntry(uint32_t address, std::string name, EntryObserver observer)
    {
        if (!m_runtime)
            return false;
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_hooks.find(address);
        if (it == g_hooks.end())
        {
            if (!m_runtime->hasFunction(address))
            {
                GH_ERROR(Hook, "cannot observe 0x" << std::hex << address << " (" << name << "): no recompiled function");
                return false;
            }
            GuestFunction original = m_runtime->lookupFunction(address);
            if (!original)
            {
                GH_ERROR(Hook, "cannot observe 0x" << std::hex << address << " (" << name << "): no recompiled function");
                return false;
            }
            Hook hook;
            hook.binding = FunctionBinding{address, name, ReplacementStatus::Observed, "entry observer"};
            hook.original = original;
            it = g_hooks.emplace(address, std::move(hook)).first;
            if (!m_runtime->replaceFunction(address, &FunctionHooks::observedTrampoline))
            {
                g_hooks.erase(it);
                return false;
            }
        }
        else if (it->second.behind && it->second.observers.empty() && !it->second.under)
        {
            // A function replaced behind its observers before it had any: place trampoline in front of it now.
            if (!m_runtime->replaceFunction(address, &FunctionHooks::observedTrampoline))
                return false;
        }
        it->second.observers.push_back(std::move(observer));
        publishObservedTable();
        return true;
    }

    bool FunctionHooks::replace(uint32_t address, std::string name, GuestFunction implementation, ReplacementStatus status, std::string reason)
    {
        if (!m_runtime)
            return false;
        std::lock_guard<std::mutex> lock(g_mutex);
        // Addresses the recompiler did not see as function entries have an empty slot; lookupFunction would log an error.
        GuestFunction original = m_runtime->hasFunction(address) ? m_runtime->lookupFunction(address) : nullptr;
        auto &hook = g_hooks[address];
        if (!hook.original)
            hook.original = original;
        hook.binding = FunctionBinding{address, std::move(name), status, std::move(reason)};
        return m_runtime->replaceFunction(address, implementation);
    }

    GuestFunction FunctionHooks::replaceBehindObservers(uint32_t address, std::string name, GuestFunction implementation,
                                                        ReplacementStatus status, std::string reason)
    {
        if (!m_runtime || !m_runtime->hasFunction(address))
            return nullptr;
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_hooks.find(address);
        if (it == g_hooks.end())
        {
            Hook hook;
            hook.original = m_runtime->lookupFunction(address);
            it = g_hooks.emplace(address, std::move(hook)).first;
        }
        Hook &hook = it->second;
        GuestFunction fallback = nullptr;
        if (!hook.observers.empty() || hook.under)
        {
            fallback = hook.behind ? hook.behind : hook.original;
            hook.behind = implementation;
            publishObservedTable();
            reason += " (behind its entry observers)";
        }
        else
        {
            fallback = m_runtime->lookupFunction(address);
            hook.behind = implementation;
            if (!m_runtime->replaceFunction(address, implementation))
            {
                hook.behind = nullptr;
                return nullptr;
            }
        }
        hook.binding = FunctionBinding{address, std::move(name), status, std::move(reason)};
        return fallback;
    }

    bool FunctionHooks::keepUnderHooks(uint32_t address, std::string name, GuestFunction entry)
    {
        if (!m_runtime || !m_runtime->hasFunction(address))
            return false;
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_hooks.count(address))
        {
            GH_ERROR(Hook, "0x" << std::hex << address << " (" << name << "): hooked already, cannot keep under hooks");
            return false;
        }
        Hook hook;
        hook.original = m_runtime->lookupFunction(address);
        hook.under = true;
        hook.binding = FunctionBinding{address, name, ReplacementStatus::Observed, "observers and natives under hooks"};
        g_hooks.emplace(address, std::move(hook));
        if (!m_runtime->replaceFunction(address, entry))
        {
            g_hooks.erase(address);
            return false;
        }
        publishObservedTable();
        return true;
    }

    void FunctionHooks::runUnder(uint32_t address, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = address;
        observedTrampoline(rdram, ctx, runtime);
    }

    void FunctionHooks::runEntryObservers(uint32_t address, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (const ObservedEntry *entry = findObserved(address))
            for (const EntryObserver &observer : entry->observers)
                observer(rdram, ctx, runtime);
    }

    void FunctionHooks::observedTrampoline(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // The dispatcher stores the called address in ctx->pc before invoking the slot.
        const uint32_t address = ctx->pc;
        const ObservedEntry *entry = findObserved(address);
        if (!entry)
        {
            GH_ERROR(Hook, "trampoline entered with unknown pc 0x" << std::hex << address);
            runtime->requestStop();
            return;
        }
        for (const EntryObserver &observer : entry->observers)
            observer(rdram, ctx, runtime);
        entry->original(rdram, ctx, runtime);
    }

    void FunctionHooks::logBindings() const
    {
        std::map<uint32_t, FunctionBinding> sorted;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            for (const auto &[address, hook] : g_hooks)
                sorted.emplace(address, hook.binding);
        }
        for (const auto &[address, binding] : sorted)
        {
            GH_INFO(Hook, "0x" << std::hex << std::setw(8) << std::setfill('0') << address << std::dec << " " << binding.name << " ["
                               << statusName(binding.status) << "] " << binding.reason);
        }
    }

    // ---------------------------------------------------------------------------------------------------------------
    // God Hand: SNR2 DLL load logger (observe only).
    // ---------------------------------------------------------------------------------------------------------------
    namespace
    {
        constexpr uint32_t kSnr2LinkEntry = 0x00394DD8u;     // func_00394DD8(image, out)
        constexpr uint32_t kSnr2RegisterEntry = 0x00394C18u; // (a0 = image name, a1 = image), after relocation
        // func_00394D00(a0 = image): removes the image from the 0x3F5520 registry. Only caller: the unlink step
        // func_00394F20 (jal at 0x394F90), right after the image's destructor runner (header+0x1C, jalr at 0x394F88).
        // Unlink callers: cMc_DllRelease (jal at 0x2AE614), func_002BE6C8 (jal at 0x2BE6D0). Not 0x394328: that is
        // a patch(a0, a1, 0) wrapper.
        constexpr uint32_t kSnr2UnregisterEntry = 0x00394D00u;
        constexpr uint32_t kSnr2Magic24 = 0x00524E53u;       // "SNR": func_00393F80 lui 0x52 / ori 0x4E53, masked 0xFFFFFF

        // SNR2 header (SN ProDG relocatable image), fields as in emoose's ProDG-SNR2.bt
        // (audit_scratch/route/overlay/emoose_ProDG-SNR2.bt); in a .rel file the addresses are offsets from the header.
        struct Snr2Header
        {
            uint32_t magic;       // 0x00 "SNR2"
            uint32_t relocTable;  // 0x04
            uint32_t relocCount;  // 0x08
            uint32_t funcTable;   // 0x0C
            uint32_t funcCount;   // 0x10
            uint32_t imageName;   // 0x14 e.g. "..\PS2_EE_Release\Event.elf"
            uint32_t ctors;       // 0x18 constructor runner; func_00394DD8 jalr's it after linking
            uint32_t dtors;       // 0x1C
            uint32_t exports;     // 0x20 copied to *out by func_00394DD8 when the export count is not 0
            uint32_t exportCount; // 0x24
            uint32_t align;       // 0x28 func_00393F80: ((align - 1) & image) must be 0
            uint32_t fileSize;    // 0x2C
        };
        static_assert(sizeof(Snr2Header) == 0x30u, "SNR2 header fields 0x00-0x2C");

        // Guest pointer -> offset in the 32 MB of RDRAM (main RAM through KUSEG/KSEG0/KSEG1 and the uncached mirrors).
        bool toPhysical(uint32_t address, uint32_t size, uint32_t &physical)
        {
            switch (address >> 28)
            {
            case 0x0:
            case 0x2:
            case 0x3:
            case 0x8:
            case 0x9:
            case 0xA:
            case 0xB:
                break;
            default:
                return false;
            }
            physical = address & 0x0FFFFFFFu;
            return physical < PS2_RAM_SIZE && size <= PS2_RAM_SIZE - physical;
        }

        bool readHeader(const uint8_t *rdram, uint32_t base, Snr2Header &header, uint8_t &version)
        {
            uint32_t physical = 0;
            if (!toPhysical(base, sizeof(Snr2Header), physical))
                return false;
            std::memcpy(&header, rdram + physical, sizeof(Snr2Header)); // guest and host are both little-endian
            version = rdram[physical + 3u];
            return true;
        }

        std::string readGuestString(const uint8_t *rdram, uint32_t address, size_t maxLength = 160u)
        {
            uint32_t physical = 0;
            if (address == 0u)
                return "";
            if (!toPhysical(address, 1u, physical))
                return "<bad pointer>";
            std::string text;
            for (size_t i = 0; i < maxLength && physical + i < PS2_RAM_SIZE; ++i)
            {
                const char c = static_cast<char>(rdram[physical + i]);
                if (c == '\0')
                    return text;
                text.push_back(c >= 0x20 && c < 0x7F ? c : '?');
            }
            return text + "...";
        }

        // Before relocation the header holds offsets from the image; afterwards (presumably) addresses.
        uint32_t resolve(uint32_t base, const Snr2Header &header, uint32_t value)
        {
            if (value == 0u)
                return 0u;
            return value < header.fileSize ? base + value : value;
        }

        // The result func_00393F80 will return for this header.
        uint32_t headerCheck(uint32_t base, const Snr2Header &header, uint8_t version)
        {
            if ((header.magic & 0x00FFFFFFu) != kSnr2Magic24)
                return 1u;
            if (static_cast<uint32_t>(version) - 0x31u >= 2u)
                return 2u;
            return ((header.align - 1u) & base) != 0u ? 4u : 0u;
        }

        const char *checkName(uint32_t check)
        {
            switch (check)
            {
            case 0u:
                return "ok";
            case 1u:
                return "bad magic";
            case 2u:
                return "bad version";
            case 4u:
                return "misaligned";
            }
            return "?";
        }

        struct LoadedImage
        {
            std::string name;
            uint32_t size = 0;
        };

        std::mutex g_dllMutex;
        std::map<uint32_t, LoadedImage> g_dllImages; // base -> last image linked there
        std::atomic<uint32_t> g_dllSequence{0};
        std::FILE *g_dllCsv = nullptr;
        bool g_dllCsvTried = false;

        std::string csvQuote(const std::string &text)
        {
            std::string out = "\"";
            for (const char c : text)
                out += c == '"' ? std::string("\"\"") : std::string(1, c);
            return out + "\"";
        }

        // GODHAND_DLL_LOG=<file>: one CSV row per event (appended; the header row when the file is new or empty).
        void writeCsv(const std::string &row)
        {
            std::lock_guard<std::mutex> lock(g_dllMutex);
            if (!g_dllCsvTried)
            {
                g_dllCsvTried = true;
                const char *path = std::getenv("GODHAND_DLL_LOG");
                if (path && *path)
                {
                    std::error_code error;
                    const bool fresh = !std::filesystem::exists(path, error) || std::filesystem::file_size(path, error) == 0u;
                    g_dllCsv = std::fopen(path, "ab");
                    if (!g_dllCsv)
                        GH_WARN(Dll, "cannot open GODHAND_DLL_LOG " << path);
                    else if (fresh)
                        std::fputs("seq,seconds,event,base,size,end,check,name,relocs,funcs,ctors,dtors,exports,align,ra\n", g_dllCsv);
                }
            }
            if (g_dllCsv)
            {
                std::fputs(row.c_str(), g_dllCsv);
                std::fflush(g_dllCsv);
            }
        }

        std::string hex32(uint32_t value)
        {
            std::ostringstream text;
            text << "0x" << std::hex << std::setw(8) << std::setfill('0') << value;
            return text.str();
        }

        std::string hexShort(uint32_t value)
        {
            std::ostringstream text;
            text << "0x" << std::hex << value;
            return text.str();
        }

        std::string secondsText()
        {
            std::ostringstream text;
            text << std::fixed << std::setprecision(4) << log::elapsedSeconds();
            return text.str();
        }

        // One CSV row with the 15 columns of the header written by writeCsv.
        std::string csvRow(std::initializer_list<std::string> fields)
        {
            std::string row;
            bool first = true;
            for (const std::string &field : fields)
            {
                if (!first)
                    row += ',';
                row += field;
                first = false;
            }
            return row + "\n";
        }

        // ---- recompiled module code (generated_modules/, module_registry.h) ----------------------------------------
        // Installed packs: physical base -> pack. Guarded by g_dllMutex. Module code is generated for one load base
        // (literal PCs and return addresses), so a pack is installed only when name, base, size and the code bytes
        // in guest RAM all match what it was generated from (SotC module_guard scheme).
        std::map<uint32_t, const ModulePack *> g_installedModules;

        const ModulePack *findModulePack(const std::string &imageName, uint32_t base, const ModulePack **sameName)
        {
            size_t count = 0;
            const ModulePack *const *packs = modulePacks(count);
            for (size_t i = 0; i < count; ++i)
            {
                if (imageName != packs[i]->imageName)
                    continue;
                if (sameName)
                    *sameName = packs[i];
                if (packs[i]->base == base)
                    return packs[i];
            }
            return nullptr;
        }

        std::string moduleTextSha256(const uint8_t *rdram, const ModulePack &pack)
        {
            std::vector<uint8_t> text(rdram + pack.textBegin, rdram + pack.textEnd);
            for (size_t i = 0; i < pack.liveSiteCount; ++i)
                std::memset(text.data() + (pack.liveSites[i] - pack.textBegin), 0, 4u);
            return Sha256::hex(text.data(), text.size());
        }

        // Removes every installed module that overlaps [begin, end) (room DLLs reuse heap addresses). Caller holds
        // g_dllMutex.
        void evictModulesLocked(uint32_t begin, uint32_t end, const char *why)
        {
            for (auto it = g_installedModules.begin(); it != g_installedModules.end();)
            {
                const uint32_t moduleBegin = it->first;
                const uint32_t moduleEnd = moduleBegin + it->second->size;
                if (moduleBegin < end && begin < moduleEnd)
                {
                    ps2x::clearModuleFunctions(moduleBegin, moduleEnd);
                    GH_INFO(Dll, "module code removed (" << why << "): " << it->second->imageName << " base " << hex32(moduleBegin));
                    it = g_installedModules.erase(it);
                }
                else
                    ++it;
            }
        }

        // A later link can re-patch import sites inside an already installed module (func_003943D0); its recompiled
        // code would then be stale. At most a few modules (~130 KB) are resident, so re-hash all of them per link.
        void recheckInstalledLocked(const uint8_t *rdram)
        {
            for (auto it = g_installedModules.begin(); it != g_installedModules.end();)
            {
                const ModulePack &pack = *it->second;
                if (moduleTextSha256(rdram, pack) != pack.maskedTextSha256)
                {
                    GH_ERROR(Dll, "installed module " << pack.imageName << " base " << hex32(it->first)
                                                      << " changed in guest RAM; its recompiled code is removed");
                    ps2x::clearModuleFunctions(it->first, it->first + pack.size);
                    it = g_installedModules.erase(it);
                }
                else
                    ++it;
            }
        }

        void writeRamDump(const uint8_t *rdram, const char *why)
        {
            const char *path = std::getenv("PS2X_DUMP_RAM_ON_MISSING");
            if (!path || !*path)
                return;
            if (FILE *file = std::fopen(path, "wb"))
            {
                std::fwrite(rdram, 1, PS2_RAM_SIZE, file);
                std::fclose(file);
                GH_INFO(Dll, "EE RAM written to " << path << " (" << why << ")");
            }
        }

        // At 0x394C18 entry: relocation is done, the constructor runner has not been called yet.
        void installModuleCode(const uint8_t *rdram, PS2Runtime *runtime, const std::string &name, uint32_t base, uint32_t size)
        {
            uint32_t physical = 0;
            if (!toPhysical(base, size ? size : 4u, physical))
                return;
            std::lock_guard<std::mutex> lock(g_dllMutex);
            // Whatever was installed over this range is stale now, whether or not a pack exists for the new image.
            evictModulesLocked(physical, physical + (size ? size : 4u), "overlapped by a new link");
            recheckInstalledLocked(rdram);
            const ModulePack *sameName = nullptr;
            const ModulePack *pack = findModulePack(name, physical, &sameName);
            if (!pack)
            {
                // No stop here: the first call into the module then stops on a missing function, which writes the
                // PS2X_DUMP_RAM_ON_MISSING dump (requestStop does not).
                if (sameName)
                    GH_WARN(Dll, "recompiled code for " << name << " is for base " << hex32(sameName->base) << ", not "
                                                         << hex32(physical) << "; not installed (its first call will stop)");
                else
                    GH_WARN(Dll, "no recompiled code for " << name << " at " << hex32(physical) << "; its first call will stop");
                return;
            }
            const std::string digest = moduleTextSha256(rdram, *pack);
            if (pack->size != size || digest != pack->maskedTextSha256)
            {
                GH_ERROR(Dll, name << " at " << hex32(physical) << " does not match its recompiled image (size 0x" << std::hex << size
                                   << " vs 0x" << pack->size << ", code sha256 " << digest << " vs " << pack->maskedTextSha256
                                   << "); stopping");
                writeRamDump(rdram, "module mismatch");
                runtime->requestStop();
                return;
            }
            size_t installed = 0;
            for (size_t i = 0; i < pack->entryCount; ++i)
                installed += ps2x::setModuleFunction(pack->entries[i].address, pack->entries[i].function) ? 1u : 0u;
            g_installedModules[physical] = pack;
            GH_INFO(Dll, "module code installed: " << name << " base " << hex32(physical) << " entries " << std::dec << installed
                                                   << "/" << pack->entryCount << " code " << hex32(pack->textBegin) << "-"
                                                   << hex32(pack->textEnd) << " sha256 ok");
        }

        // ---- fixed DLL slots (GODHAND_PORT_NOTES.md section 9) ------------------------------------------------------
        // The game reads each room DLL and Event.rel into heap D (RoomHeap 0x754220 = 0x11C0000..0x1FFB000) at an
        // address that depends on the room's .dat size and on gameplay (r040.rel alone: 8 bases; Event.rel: any), while
        // recompiled module code is valid at one base only. So the DLL allocation of each class is moved into a small
        // heap of its own, built in the game's own cHeap format, inside the RAM hole 0x7957C0..0x8A0000 that nothing in
        // the boot ELF or the 81 DLLs addresses (crt0 SetupHeap/newlib sbrk and the runtime's guestMalloc stop at
        // 0x7957C0; heap A starts at 0x8A0000; zero in every RAM dump so far). Only the cHeap* argument of those two
        // cDvd_ReadAlloc calls changes; allocation, trim, free and the SNR2 link are the game's own code. Each class
        // has at most one DLL resident (RelSys slot 0 = room, slot 2 = Event.rel), so every DLL of a class links at
        // the same base: room DLLs 0x799080, Event.rel 0x7A8080 (tools/snr2/gen_modules.py emits them there).
        //   cHeap descriptor {+0 first block, +4 size, +8 0}; block {+0 desc, +4 prev, +8 next, +0xC free, +0x10 used}
        //   (Arena_init 0x2A9498, reset func_002A94F0, cHeap_allocFirstFit 0x2A9538, link 0x2A9620, trim 0x2A9648,
        //   cHeap_free 0x2A9680, which unlinks through block->prev and ignores its heap argument).
        constexpr uint32_t kReadAllocEntry = 0x00200CB0u; // cDvd_ReadAlloc(a0 Dvd, a1 path, a2 void **out, a3 cHeap *, ...)
        constexpr uint32_t kHeapResetEntry = 0x002A94F0u; // func_002A94F0(a0 = cHeap *): empties the heap
        constexpr uint32_t kRoomHeap = 0x00754220u;       // heap D descriptor (MemDefalutHeapPtr 0x3C3CF0 points here)
        // Heap C descriptor: func_0030ECF8 0x30ED64-0x30ED74 = Arena_init(0x754230, 0x1110000, 0xB0000). cMc_DllLoad
        // reads McPort.rel into it (a3 at 0x2AE51C); IdDispObj resets empty it (func_00161590 0x1615A4).
        constexpr uint32_t kMcHeap = 0x00754230u;
        // SNR2 registry: u32 count, u32 count ^ 0x31415926, then 0x400 entries {name, base, name ^ base ^ 0x31415926}.
        constexpr uint32_t kSnr2Registry = 0x003F5520u;
        constexpr uint32_t kSnr2RegistryEntries = 0x400u;
        constexpr uint32_t kHoleBegin = 0x007957C0u; // runtime guestMalloc / EndOfHeap clamp (System.cpp:544-551)
        constexpr uint32_t kHoleEnd = 0x008A0000u;   // heap A start (func_0030ECF8)
        constexpr uint32_t kSlotDescBegin = 0x00798000u;
        constexpr uint32_t kSlotDescEnd = 0x00798030u; // room 0x798000, event 0x798010, mcport 0x798020
        static_assert(kHoleBegin >= ps2x::kernel_memory::kCallbackStackTop, "slot hole overlaps the runtime callback stacks");
        static_assert(kHoleEnd <= ps2x::kernel_memory::kLegacyRpcServerPoolBase, "slot hole overlaps the legacy runtime pools");

        struct DllSlot
        {
            const char *cls;
            uint32_t ra;        // return address of the cDvd_ReadAlloc call that loads this class
            uint32_t heap;      // the cHeap* the game passes there
            uint32_t desc;      // slot heap descriptor (16 bytes)
            uint32_t heapBase;  // slot heap first block
            uint32_t heapSize;
            uint32_t highWater; // bytes from heapBase any DLL ever used (guard: the rest of an empty slot stays 0)
            bool releasePending = false; // its DLL was unregistered; the next slot event reports whether the block went
        };
        DllSlot g_slots[] = {
            // cRelSys_loadSlot 0x2BE560: jal cDvd_ReadAlloc at 0x2BE598, a3 = 0x754220. Largest: r501 (0xB800 read).
            {"room", 0x002BE5A0u, kRoomHeap, 0x00798000u, 0x00799000u, 0x0000F000u, 0u},
            // LoadResourceEntry_297378: a3 = MemDefalutHeapPtr (heap D), jal at 0x297408. event.rel reads 0x14000.
            {"event", 0x00297410u, kRoomHeap, 0x00798010u, 0x007A8000u, 0x00018000u, 0u},
            // cMc_DllLoad 0x2AE4A8: jal cDvd_ReadAlloc at 0x2AE538 (ra 0x2AE540), a3 = heap C 0x754230. Every McPort
            // load (boot task cMc_taskBody 0x2AE8A8, cMc_loadRunRelease 0x2AE788 / B 0x2AE838) goes through it.
            // McPort.rel 0x1BEC7 bytes, read 0x1C000: needs 0x1C0A0 of the 0x20000 slot. One McPort at a time
            // (a busy slot stops the second load). The 0x7C0000 boundary: func_0030ECF8 stores 0x7C0000 to the globals
            // 0x3C3CF4/0x3C3D00 (0x30ED28/0x30ED30); no boot or DLL code reads them by absolute address (the
            // 0x3CF4/0x3D00 loads in func_0021FD50 0x22234C/0x222A9C are offsets into the object at *(s1+0x304)) and
            // no other code builds 0x7C0000 (lui 0x7C only in func_0030ECF8): a plain number, no heap ends there.
            {"mcport", 0x002AE540u, kMcHeap, 0x00798020u, 0x007C0000u, 0x00020000u, 0u},
        };
        static_assert(0x007C0000u + 0x00020000u <= kHoleEnd && 0x007A8000u + 0x00018000u <= 0x007C0000u &&
                          0x00799000u + 0x0000F000u <= 0x007A8000u,
                      "slot layout");
        std::mutex g_slotMutex;
        int g_slotCheck = 0; // 0 not yet checked, 1 ok, -1 redirect disabled
        std::set<uint32_t> g_guardReported;
        std::set<uint32_t> g_heapWarned;

        uint32_t ramU32(const uint8_t *rdram, uint32_t address)
        {
            uint32_t value = 0;
            std::memcpy(&value, rdram + (address & 0x01FFFFFFu), 4u);
            return value;
        }

        void setRamU32(uint8_t *rdram, uint32_t address, uint32_t value)
        {
            std::memcpy(rdram + (address & 0x01FFFFFFu), &value, 4u);
        }

        uint32_t slotDllBase(const DllSlot &slot)
        {
            return (slot.heapBase + 0x20u + 0x1Fu + 0x80u) & ~0x7Fu; // allocFirstFit on an empty heap, align 0x80
        }

        bool slotInitialized(const uint8_t *rdram, const DllSlot &slot)
        {
            return ramU32(rdram, slot.desc) == slot.heapBase && ramU32(rdram, slot.desc + 4u) == slot.heapSize &&
                   ramU32(rdram, slot.desc + 8u) == 0u;
        }

        bool slotBusy(const uint8_t *rdram, const DllSlot &slot)
        {
            return ramU32(rdram, slot.heapBase + 8u) != 0u; // first block's next
        }

        // What func_002A94F0 writes for this descriptor.
        void resetSlotHeap(uint8_t *rdram, const DllSlot &slot)
        {
            setRamU32(rdram, slot.heapBase + 0x8u, 0u);
            setRamU32(rdram, slot.heapBase + 0x4u, 0u);
            setRamU32(rdram, slot.heapBase + 0x10u, 0x20u);
            setRamU32(rdram, slot.heapBase + 0xCu, slot.heapSize - 0x20u);
            setRamU32(rdram, slot.heapBase + 0x0u, slot.desc);
        }

        uint32_t firstNonZero(const uint8_t *rdram, uint32_t begin, uint32_t end)
        {
            for (uint32_t a = begin; a < end; a += 4u)
                if (ramU32(rdram, a) != 0u)
                    return a;
            return 0u;
        }

        struct RegistryEntry
        {
            uint32_t name;
            uint32_t base;
        };

        bool hasRegistryEntryInRange(const uint8_t *rdram, uint32_t begin, uint32_t end)
        {
            for (uint32_t i = 0; i < kSnr2RegistryEntries; ++i)
            {
                const uint32_t entry = kSnr2Registry + 8u + 12u * i;
                const uint32_t base = ramU32(rdram, entry + 4u);
                if (base != 0u && (base & 0x01FFFFFFu) >= begin && (base & 0x01FFFFFFu) < end)
                    return true;
            }
            return false;
        }

        std::vector<RegistryEntry> registryEntries(const uint8_t *rdram, uint32_t begin = 0u, uint32_t end = 0xFFFFFFFFu)
        {
            std::vector<RegistryEntry> out;
            for (uint32_t i = 0; i < kSnr2RegistryEntries; ++i)
            {
                const uint32_t entry = kSnr2Registry + 8u + 12u * i;
                const uint32_t base = ramU32(rdram, entry + 4u);
                if (base != 0u && (base & 0x01FFFFFFu) >= begin && (base & 0x01FFFFFFu) < end)
                    out.push_back(RegistryEntry{ramU32(rdram, entry), base});
            }
            return out;
        }

        // The hole must stay zero except the slot descriptors, the used part of each empty slot heap and the whole of a
        // busy one. A WARN here means something else writes there (then: base-relative codegen instead of slots).
        // Caller holds g_slotMutex.
        void checkHoleLocked(const uint8_t *rdram, const char *when)
        {
            std::vector<std::pair<uint32_t, uint32_t>> skip{{kSlotDescBegin, kSlotDescEnd}};
            for (const DllSlot &slot : g_slots)
            {
                if (!slotInitialized(rdram, slot))
                    continue;
                const uint32_t used = slotBusy(rdram, slot) ? slot.heapSize : std::max(slot.highWater, 0x20u);
                skip.emplace_back(slot.heapBase, slot.heapBase + std::min(used, slot.heapSize));
            }
            std::sort(skip.begin(), skip.end());
            uint32_t at = kHoleBegin;
            auto scan = [&](uint32_t begin, uint32_t end) {
                if (begin >= end)
                    return;
                const uint32_t hit = firstNonZero(rdram, begin, end);
                if (hit && g_guardReported.insert(hit).second)
                    GH_WARN(Dll, "slot hole guard (" << when << "): nonzero word " << hex32(ramU32(rdram, hit)) << " at "
                                                     << hex32(hit) << " outside the DLL slots; something else uses "
                                                     << hex32(kHoleBegin) << ".." << hex32(kHoleEnd));
            };
            for (const auto &[begin, end] : skip)
            {
                scan(at, begin);
                at = std::max(at, end);
            }
            scan(at, kHoleEnd);
        }

        void warnLeakedLocked(const uint8_t *rdram, const DllSlot &slot, const char *when)
        {
            for (const RegistryEntry &entry : registryEntries(rdram, slot.heapBase, slot.heapBase + slot.heapSize))
                GH_WARN(Dll, "slot " << slot.cls << " (" << when << "): SNR2 registry still lists "
                                     << readGuestString(rdram, entry.name) << " at " << hex32(entry.base)
                                     << " (linked DLL not unlinked)");
        }

        // Lifetime check after an unregister (onUnregister sets releasePending): by the next slot event the game's own
        // cHeap_free (McPort: cMc_DllRelease 0x2AE5E8) or the heap-D reset mirror (rooms, Event.rel) must have emptied
        // the slot, and the SNR2 registry must no longer list anything inside it. Caller holds g_slotMutex.
        void reportReleasedSlotsLocked(const uint8_t *rdram, const char *when)
        {
            for (DllSlot &slot : g_slots)
            {
                if (!slot.releasePending || !slotInitialized(rdram, slot))
                    continue;
                slot.releasePending = false;
                const size_t listed = registryEntries(rdram, slot.heapBase, slot.heapBase + slot.heapSize).size();
                if (slotBusy(rdram, slot) || listed)
                    GH_WARN(Dll, "slot " << slot.cls << " (" << when << "): its DLL was unregistered but the slot still holds block "
                                         << hex32(ramU32(rdram, slot.heapBase + 8u)) << ", registry entries " << listed);
                else
                    GH_INFO(Dll, "slot " << slot.cls << " (" << when << "): empty after release (no block, no registry entry)");
            }
        }

        // cDvd_ReadAlloc entry: for the room-DLL, Event.rel and McPort reads only, a3 (heap D / heap C) becomes the
        // class's slot heap.
        void onReadAlloc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ra = getRegU32(ctx, 31);
            DllSlot *slot = nullptr;
            for (DllSlot &candidate : g_slots)
                if (candidate.ra == ra)
                    slot = &candidate;
            if (!slot)
                return;
            const uint32_t heap = getRegU32(ctx, 7);
            const std::string path = readGuestString(rdram, getRegU32(ctx, 5));
            std::lock_guard<std::mutex> lock(g_slotMutex);
            if (g_slotCheck == 0)
            {
                // SetupHeap ran in crt0 long before the first DLL read, so the runtime's heap limit is final here.
                const uint32_t limit = runtime->guestHeapLimit();
                if (limit > kSlotDescBegin)
                {
                    GH_ERROR(Dll, "runtime guest heap limit " << hex32(limit) << " reaches into the DLL slot hole "
                                                              << hex32(kSlotDescBegin) << "; DLL slots disabled");
                    g_slotCheck = -1;
                }
                else
                {
                    GH_INFO(Dll, "DLL slots: hole " << hex32(kHoleBegin) << ".." << hex32(kHoleEnd) << ", runtime heap limit "
                                                    << hex32(limit) << "; room base " << hex32(slotDllBase(g_slots[0]))
                                                    << ", event base " << hex32(slotDllBase(g_slots[1])) << ", mcport base "
                                                    << hex32(slotDllBase(g_slots[2])));
                    g_slotCheck = 1;
                }
            }
            if (g_slotCheck < 0)
                return;
            if (heap != slot->heap)
            {
                if (g_heapWarned.insert(ra).second)
                    GH_WARN(Dll, "slot " << slot->cls << ": ReadAlloc at ra " << hex32(ra) << " passes heap " << hex32(heap)
                                         << ", not " << hex32(slot->heap) << "; not redirected (" << path << ")");
                return;
            }
            reportReleasedSlotsLocked(rdram, "before redirect");
            checkHoleLocked(rdram, "before redirect");
            if (!slotInitialized(rdram, *slot))
            {
                if (firstNonZero(rdram, slot->desc, slot->desc + 0x10u) || firstNonZero(rdram, slot->heapBase, slot->heapBase + slot->heapSize))
                {
                    GH_ERROR(Dll, "slot " << slot->cls << " heap " << hex32(slot->heapBase) << " is not empty RAM; not redirected ("
                                          << path << ")");
                    return;
                }
                setRamU32(rdram, slot->desc + 0x0u, slot->heapBase);
                setRamU32(rdram, slot->desc + 0x4u, slot->heapSize);
                setRamU32(rdram, slot->desc + 0x8u, 0u);
                setRamU32(rdram, slot->desc + 0xCu, 0u);
                resetSlotHeap(rdram, *slot);
                GH_INFO(Dll, "slot " << slot->cls << " heap created: descriptor " << hex32(slot->desc) << " heap " << hex32(slot->heapBase)
                                     << " size 0x" << std::hex << slot->heapSize);
            }
            warnLeakedLocked(rdram, *slot, "before redirect");
            if (slotBusy(rdram, *slot))
            {
                // Left in heap D: no pack exists there, so the DLL's first call stops (missing function + RAM dump).
                GH_ERROR(Dll, "slot " << slot->cls << " is busy (block " << hex32(ramU32(rdram, slot->heapBase + 8u))
                                      << "); " << path << " stays in heap " << hex32(heap));
                return;
            }
            ctx->r[7] = _mm_set_epi64x(_mm_extract_epi64(ctx->r[7], 1), static_cast<int64_t>(static_cast<int32_t>(slot->desc)));
            GH_INFO(Dll, "slot redirect " << slot->cls << ": ra " << hex32(ra) << " heap " << hex32(heap) << " -> " << hex32(slot->desc)
                                          << " (DLL base " << hex32(slotDllBase(*slot)) << ") " << path);
            writeCsv(csvRow({std::to_string(++g_dllSequence), secondsText(), std::string("slot-redirect-") + slot->cls, hex32(slotDllBase(*slot)),
                             "", "", "", csvQuote(path), "", "", "", "", "", "", hex32(ra)}));
        }

        // func_002A94F0 entry: a reset of heap D also empties the room and Event.rel slots (their DLLs would have been
        // in heap D on the PS2, so they share its lifetime). A reset of heap C (IdDispObj resets, func_00161590) would
        // have dropped a McPort block there too, so it empties the McPort slot, but never while McPort is still
        // registered (its code would keep running from a slot the next load reuses): WARN and keep it then.
        void onHeapReset(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            const uint32_t heap = getRegU32(ctx, 4);
            if (heap != kRoomHeap && heap != kMcHeap)
                return;
            const char *when = heap == kRoomHeap ? "heap D reset" : "heap C reset";
            std::lock_guard<std::mutex> lock(g_slotMutex);
            reportReleasedSlotsLocked(rdram, when);
            for (DllSlot &slot : g_slots)
            {
                if (slot.heap != heap || !slotInitialized(rdram, slot))
                    continue;
                const bool wasBusy = slotBusy(rdram, slot);
                if (heap == kMcHeap)
                {
                    if (hasRegistryEntryInRange(rdram, slot.heapBase, slot.heapBase + slot.heapSize))
                    {
                        warnLeakedLocked(rdram, slot, when);
                        GH_WARN(Dll, "slot " << slot.cls << " kept at " << when << " (ra " << hex32(getRegU32(ctx, 31))
                                             << "): its DLL is still registered");
                        continue;
                    }
                    if (!wasBusy)
                        continue; // nothing to drop; keep the log quiet for the frequent menu resets
                }
                else
                    warnLeakedLocked(rdram, slot, when);
                resetSlotHeap(rdram, slot);
                GH_INFO(Dll, "slot " << slot.cls << " reset with " << (heap == kRoomHeap ? "heap D" : "heap C") << " (ra "
                                     << hex32(getRegU32(ctx, 31)) << ")" << (wasBusy ? "; it held a block" : ""));
            }
            if (g_slotCheck > 0 && heap == kRoomHeap) // heap C resets come with menu objects; the scan stays on heap D
                checkHoleLocked(rdram, when);
        }

        // After a registration: the slot bytes this DLL's read may have touched (whole 2 KB sectors).
        void noteSlotImage(uint32_t base, uint32_t size)
        {
            std::lock_guard<std::mutex> lock(g_slotMutex);
            for (DllSlot &slot : g_slots)
            {
                const uint32_t physical = base & 0x01FFFFFFu;
                if (physical >= slot.heapBase && physical < slot.heapBase + slot.heapSize)
                    slot.highWater = std::max(slot.highWater, std::min(slot.heapSize, physical - slot.heapBase + ((size + 0x7FFu) & ~0x7FFu)));
            }
        }

        // Savestate load (F9 / requestLoad): guest RAM, and with it the SNR2 registry and the slot heaps, came back
        // from the file, but the host module table did not. With shared slot bases a stale pack would run another
        // DLL's bytes, so every installed pack is dropped and the registry's entries are reinstalled by name + base +
        // sha256.
        void resyncAfterStateLoad(PS2Runtime &runtime)
        {
            const uint8_t *rdram = runtime.memory().getRDRAM();
            size_t reinstalled = 0, missing = 0;
            {
                std::lock_guard<std::mutex> lock(g_dllMutex);
                for (const auto &[base, pack] : g_installedModules)
                    ps2x::clearModuleFunctions(base, base + pack->size);
                g_installedModules.clear();
                g_dllImages.clear();
                for (const RegistryEntry &entry : registryEntries(rdram))
                {
                    uint32_t physical = 0;
                    Snr2Header header{};
                    uint8_t version = 0;
                    const std::string name = readGuestString(rdram, entry.name);
                    if (!toPhysical(entry.base, 4u, physical) || !readHeader(rdram, entry.base, header, version))
                        continue;
                    g_dllImages[entry.base] = LoadedImage{name, header.fileSize};
                    const ModulePack *pack = findModulePack(name, physical, nullptr);
                    if (!pack || pack->size != header.fileSize || moduleTextSha256(rdram, *pack) != pack->maskedTextSha256)
                    {
                        ++missing;
                        GH_WARN(Dll, "state load: " << name << " at " << hex32(physical) << " has no matching recompiled pack; its next call will stop");
                        continue;
                    }
                    evictModulesLocked(physical, physical + pack->size, "state load");
                    for (size_t i = 0; i < pack->entryCount; ++i)
                        ps2x::setModuleFunction(pack->entries[i].address, pack->entries[i].function);
                    g_installedModules[physical] = pack;
                    ++reinstalled;
                }
            }
            {
                std::lock_guard<std::mutex> lock(g_slotMutex);
                for (DllSlot &slot : g_slots)
                {
                    uint32_t last = 0;
                    for (uint32_t a = slot.heapBase; a < slot.heapBase + slot.heapSize; a += 4u)
                        if (ramU32(rdram, a) != 0u)
                            last = a + 4u - slot.heapBase;
                    slot.highWater = last;
                }
                g_guardReported.clear();
            }
            GH_INFO(Dll, "state load: module packs reinstalled " << reinstalled << ", without pack " << missing);
        }

        // 0x394D00 entry (func_00394D00(a0 = image), called only from the unlink func_00394F20 at 0x394F90, after the
        // image's destructor runner): the module's code is no longer callable.
        void onUnregister(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            const uint32_t image = getRegU32(ctx, 4);
            const uint32_t ra = getRegU32(ctx, 31);
            uint32_t physical = 0;
            if (!toPhysical(image, 4u, physical))
                return;
            std::string name;
            {
                std::lock_guard<std::mutex> lock(g_dllMutex);
                const auto it = g_dllImages.find(image);
                if (it != g_dllImages.end())
                    name = it->second.name;
                evictModulesLocked(physical, physical + 4u, "unregistered");
            }
            {
                std::lock_guard<std::mutex> lock(g_slotMutex);
                for (DllSlot &slot : g_slots)
                    if (physical >= slot.heapBase && physical < slot.heapBase + slot.heapSize)
                        slot.releasePending = true;
            }
            GH_INFO(Dll, "unregister " << (name.empty() ? std::string("<unknown>") : name) << " base " << hex32(image) << " ra " << hex32(ra));
            writeCsv(csvRow({std::to_string(++g_dllSequence), secondsText(), "unregistered", hex32(image), "", "", "",
                             csvQuote(name), "", "", "", "", "", "", hex32(ra)}));
        }

        // 0x394DD8 entry: the image is in RAM, not yet checked or relocated.
        void onLink(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            const uint32_t base = getRegU32(ctx, 4);
            const uint32_t ra = getRegU32(ctx, 31);
            const uint32_t seq = ++g_dllSequence;
            Snr2Header header{};
            uint8_t version = 0;
            if (!readHeader(rdram, base, header, version))
            {
                GH_WARN(Dll, "#" << seq << " link: image pointer " << hex32(base) << " is outside guest RAM (ra " << hex32(ra) << ")");
                writeCsv(csvRow({std::to_string(seq), secondsText(), "link-bad-pointer", hex32(base), "", "", "", "", "", "", "", "", "", "",
                                 hex32(ra)}));
                return;
            }
            const uint32_t check = headerCheck(base, header, version);
            const std::string name = readGuestString(rdram, resolve(base, header, header.imageName));
            {
                std::lock_guard<std::mutex> lock(g_dllMutex);
                g_dllImages[base] = LoadedImage{name, header.fileSize};
            }
            GH_INFO(Dll, "#" << seq << " link " << (name.empty() ? std::string("<no name>") : name) << " base " << hex32(base) << " size 0x"
                             << std::hex << header.fileSize << " (end " << hex32(base + header.fileSize) << ") check " << std::dec << check
                             << " (" << checkName(check) << ") relocs " << header.relocCount << " funcs " << header.funcCount
                             << " ctors +0x" << std::hex << header.ctors << " align 0x" << header.align << " ra " << hex32(ra));
            writeCsv(csvRow({std::to_string(seq), secondsText(), "link", hex32(base), hexShort(header.fileSize), hex32(base + header.fileSize),
                             std::to_string(check), csvQuote(name), std::to_string(header.relocCount), std::to_string(header.funcCount),
                             hexShort(header.ctors), hexShort(header.dtors), hexShort(header.exports), hexShort(header.align), hex32(ra)}));
        }

        // 0x394C18 entry: relocation is done; a0 = the image name, a1 = the image. The constructor runner at
        // header+0x18 is the first guest call into the DLL's own code (no recompiled function exists for it yet).
        void onRegister(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t nameAddress = getRegU32(ctx, 4);
            const uint32_t base = getRegU32(ctx, 5);
            const uint32_t ra = getRegU32(ctx, 31);
            const uint32_t seq = ++g_dllSequence;
            Snr2Header header{};
            uint8_t version = 0;
            const bool haveHeader = readHeader(rdram, base, header, version);
            std::string name = readGuestString(rdram, nameAddress);
            uint32_t size = haveHeader ? header.fileSize : 0u;
            {
                std::lock_guard<std::mutex> lock(g_dllMutex);
                const auto it = g_dllImages.find(base);
                if (it != g_dllImages.end())
                {
                    if (name.empty() || name == "<bad pointer>")
                        name = it->second.name;
                    if (!size)
                        size = it->second.size;
                }
            }
            const uint32_t ctors = haveHeader ? resolve(base, header, header.ctors) : 0u;
            GH_INFO(Dll, "#" << seq << " registered " << (name.empty() ? std::string("<no name>") : name) << " base " << hex32(base)
                             << " size 0x" << std::hex << size << " name@" << hex32(nameAddress) << " ctors " << hex32(ctors)
                             << " (header 0x" << (haveHeader ? header.ctors : 0u) << ") ra " << hex32(ra));
            writeCsv(csvRow({std::to_string(seq), secondsText(), "registered", hex32(base), hexShort(size), hex32(base + size), "",
                             csvQuote(name), "", "", hex32(ctors), "", "", "", hex32(ra)}));
            installModuleCode(rdram, runtime, name, base, size);
            noteSlotImage(base, size);
        }
    }

    void installDllLoadLogger(PS2Runtime &runtime)
    {
        auto &hooks = FunctionHooks::instance();
        if (!runtime.hasFunction(kSnr2LinkEntry) || !hooks.observeEntry(kSnr2LinkEntry, "snr2_link_log", &onLink))
        {
            GH_WARN(Dll, "SNR2 link step 0x394dd8 has no recompiled entry; DLL loads are not logged");
            return;
        }
        // 0x394C18 lies inside func_00394828's range in recomp/decomp_functions.csv (0x394828-0x394D58), so a
        // generation from that CSV may have no entry for it: then only the link line is logged.
        if (runtime.hasFunction(kSnr2RegisterEntry))
            hooks.observeEntry(kSnr2RegisterEntry, "snr2_register_log", &onRegister);
        else
            GH_WARN(Dll, "0x394c18 (SNR2 image registration) has no recompiled entry; only link lines are logged");
        if (!runtime.hasFunction(kSnr2UnregisterEntry) || !hooks.observeEntry(kSnr2UnregisterEntry, "snr2_unregister", &onUnregister))
            GH_WARN(Dll, "0x394d00 (SNR2 image unregistration) has no recompiled entry; unlinked module code stays installed");
        {
            size_t count = 0;
            modulePacks(count);
            GH_INFO(Dll, "recompiled SNR2 module packs: " << count);
        }
        // Fixed DLL slots (room DLLs, Event.rel): see the slot comment above onReadAlloc.
        // Run SNR2 relocation (0x394828) and import unlink (0x394668) at host speed (1/16th EE cycles)
        // so McPort.rel / stage DLL load and unload do not trigger ~100-170 ms pacing stalls.
        struct CheapWorkGuard
        {
            CheapWorkGuard() noexcept { ps2x_ee_begin_cheap_guest_work(); }
            ~CheapWorkGuard() noexcept { ps2x_ee_end_cheap_guest_work(); }
        };
        static GuestFunction s_origSnr2Reloc = nullptr;
        static GuestFunction s_origSnr2Unlink = nullptr;
        if (runtime.hasFunction(0x00394828u))
        {
            s_origSnr2Reloc = hooks.replaceBehindObservers(
                0x00394828u, "snr2_reloc_fast",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    CheapWorkGuard guard;
                    if (s_origSnr2Reloc)
                        s_origSnr2Reloc(rdram, ctx, rt);
                },
                ReplacementStatus::Hle, "Run SNR2 relocation at host speed");
        }
        if (runtime.hasFunction(0x00394668u))
        {
            s_origSnr2Unlink = hooks.replaceBehindObservers(
                0x00394668u, "snr2_unlink_fast",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    CheapWorkGuard guard;
                    if (s_origSnr2Unlink)
                        s_origSnr2Unlink(rdram, ctx, rt);
                },
                ReplacementStatus::Hle, "Run SNR2 import unlink at host speed");
        }
        if (!runtime.hasFunction(kReadAllocEntry) || !hooks.observeEntry(kReadAllocEntry, "dll_slot_redirect", &onReadAlloc))
            GH_ERROR(Dll, "cDvd_ReadAlloc 0x200cb0 has no recompiled entry; room DLLs and Event.rel stay in heap D (no packs there)");
        if (!runtime.hasFunction(kHeapResetEntry) || !hooks.observeEntry(kHeapResetEntry, "dll_slot_heap_reset", &onHeapReset))
            GH_ERROR(Dll, "heap reset 0x2a94f0 has no recompiled entry; DLL slots are not emptied with heap D");
        PS2Runtime *runtimePtr = &runtime;
        ps2x::savestate::registerExtension(
            "godhand.modules",
            [](ps2x::state::Writer &out) {
                uint32_t version = 1u; // the state itself is guest RAM (registry + slot heaps); this only marks the hook
                ps2x::state::field(out, version);
            },
            [runtimePtr](ps2x::state::Reader &in) {
                uint32_t version = 0u;
                ps2x::state::field(in, version);
                resyncAfterStateLoad(*runtimePtr);
            });
        GH_INFO(Dll, "SNR2 DLL load logger + module code installer on" << (std::getenv("GODHAND_DLL_LOG") ? "; CSV: " : "")
                                                            << (std::getenv("GODHAND_DLL_LOG") ? std::getenv("GODHAND_DLL_LOG") : ""));
    }
}

extern "C" float godhand_get_bgm_volume();
extern "C" void godhand_reassert_thread_affinities();
extern "C" void godhand_set_ultra_potato_mode(bool enabled);

namespace ps2x::iop
{
    void setReverbDisabled(bool disabled) noexcept;
}

namespace godhand
{
    static std::atomic<bool> g_ultraPotatoMode{false};
    static std::atomic<int> g_smokeFilterMode{0};
    static std::atomic<bool> g_characterDetailEnabled{true};
    static std::atomic<uint64_t> g_esp07FrameSeq{0u};
    static uint64_t g_esp07LastFrame = ~uint64_t(0);

    static constexpr bool isSmokeCandidateClass(uint8_t espId) noexcept
    {
        switch (espId)
        {
        case 0u: case 1u: case 2u: case 9u:
        case 21u: case 26u: case 29u: case 33u:
            return true;
        default:
            return false;
        }
    }

    static constexpr bool isCoreSmokeTexture(uint8_t texId) noexcept
    {
        switch (texId)
        {
        case 0u: case 1u: case 2u: case 5u:
        case 7u: case 52u: case 132u:
            return true;
        default:
            return false;
        }
    }

    static inline bool shouldSkipEspSlot(int mode, const uint8_t *rdram, uint32_t slot, uint32_t &particleCount) noexcept
    {
        if (mode <= 0)
            return false;
        const uint32_t work = 0x0061B7C0u + (slot << 10); // espWork[slot], 1024-byte stride
        if (work + 0x250u > PS2_RAM_SIZE)
            return false;
        const uint8_t espId = rdram[work + 0x102u];
        if (espId == 18u) // esp18 framebuffer-sampling heat-haze distortion
            return true;
        if (!isSmokeCandidateClass(espId))
            return false;
        ++particleCount;
        const uint8_t blendId = rdram[work + 0x247u];
        uint32_t est = 0u;
        std::memcpy(&est, rdram + work + 0x110u, sizeof(est));
        const bool hasEst = (est >= 0x00100000u && est + 0x290u <= PS2_RAM_SIZE);
        int16_t texType = -1;
        uint8_t texId = 255u;
        if (hasEst)
        {
            std::memcpy(&texType, rdram + est + 0x28Cu, sizeof(texType));
            texId = rdram[est + 0x12Eu];
        }
        if (hasEst && texType == 0 && blendId == 1u && isCoreSmokeTexture(texId) && particleCount > 32u)
        {
            return (mode >= 2) ? ((slot & 3u) != 0u) : ((slot & 1u) != 0u);
        }
        if (hasEst && texType == 0 && (blendId == 0u || blendId == 7u) && isCoreSmokeTexture(texId))
        {
            return (mode >= 2) ? true : ((slot & 1u) != 0u);
        }
        const uint32_t limit = (mode >= 2) ? 32u : 64u;
        return (particleCount > limit && (slot & 1u) != 0u);
    }

    static inline void applyNoLodGuard(const uint8_t *rdram, R5900Context *ctx) noexcept
    {
        if (!rdram || !ctx || !g_characterDetailEnabled.load(std::memory_order_relaxed))
            return;
        if (GPR_U32(ctx, 6) == 0u)
            return;
        const uint32_t model = GPR_U32(ctx, 4);
        constexpr uint32_t kRamMin = 0x00100000u;
        if (model < kRamMin || model > PS2_RAM_SIZE - 0x260u || (model & 3u) != 0u)
            return;
        constexpr uint32_t kMeshFar = 0x01000000u;
        uint32_t node = 0u;
        std::memcpy(&node, rdram + model + 0x25Cu, sizeof(node));
        for (uint32_t n = 0u; n < 256u && node >= kRamMin && node <= PS2_RAM_SIZE - 0x418u && (node & 3u) == 0u; ++n)
        {
            uint32_t info = 0u;
            std::memcpy(&info, rdram + node + 0x414u, sizeof(info));
            if (info >= kRamMin && info <= PS2_RAM_SIZE - 0x38u && (info & 3u) == 0u)
            {
                uint32_t flags = 0u;
                std::memcpy(&flags, rdram + info + 0x34u, sizeof(flags));
                if ((flags & kMeshFar) == 0u)
                {
                    SET_GPR_U64(ctx, 6, 0ull);
                    return;
                }
            }
            std::memcpy(&node, rdram + node + 0x404u, sizeof(node));
        }
    }

    void setUltraPotatoMode(bool enabled)
    {
        g_ultraPotatoMode.store(enabled, std::memory_order_release);
        setenv("PS2X_ULTRA_POTATO", enabled ? "1" : "0", 1);
        ps2x::iop::setReverbDisabled(enabled);
        godhand_set_ultra_potato_mode(enabled);
    }

    bool isUltraPotatoMode()
    {
        return g_ultraPotatoMode.load(std::memory_order_acquire);
    }

    void setSmokeFilterMode(int mode)
    {
        if (mode < 0) mode = 0;
        if (mode > 2) mode = 2;
        g_smokeFilterMode.store(mode, std::memory_order_release);
    }

    int getSmokeFilterMode()
    {
        return g_smokeFilterMode.load(std::memory_order_acquire);
    }

    void setCharacterDetailEnabled(bool enabled)
    {
        g_characterDetailEnabled.store(enabled, std::memory_order_release);
    }

    bool isCharacterDetailEnabled()
    {
        return g_characterDetailEnabled.load(std::memory_order_acquire);
    }

    // God Hand's flip copy at internal resolution (see function_hooks.h). Each frame func_0030B870 builds the PATH3
    // chain at 0x752D80 that copies the drawn frame (FBP 0x70) to the displayed one (FBP 0): a sprite with RGBA k, then
    // (unless 0x7474A0+0x578 is 1) two sprites one line up and down with RGBA (0x80 - k) / 2, ALPHA Cd + Cs. k is the
    // word at 0x3C3CCC (0x40, written once by the init func_0030B298 at 0x30B37C, read at 0x30BBB4/0x30BD74/0x30C590):
    // 0.5 * I(y) + 0.25 * I(y-1) + 0.25 * I(y+1), the interlace flicker filter. At SCALE x the copies are offset by
    // SCALE high-resolution rows, so every edge shows three times (round 7 simulation of ev01 field 4400). With k = 0x80
    // the game's own builder makes a full-weight copy and two RGBA-0 additions (Cs = 0, no change): the frame as drawn.
    void installHiresFlipCopy(PS2Runtime & /*runtime*/)
    {
        // Merged directly into installGameFrameCounter's lock-free 0x30B870 replacement below!
    }

    void installGameFrameCounter(PS2Runtime &runtime)
    {
        kamite::installFramePatches(runtime);

        constexpr uint32_t kKageDraw = 0x0014efa8u;
        if (runtime.hasFunction(kKageDraw))
        {
            static GuestFunction s_origKageDraw = runtime.lookupFunction(kKageDraw);
            FunctionHooks::instance().replace(
                kKageDraw,
                "cObjBase_KageDraw_ultra_potato",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    if (__builtin_expect(g_ultraPotatoMode.load(std::memory_order_relaxed), 0))
                    {
                        if (ctx)
                            ctx->pc = GPR_U32(ctx, 31);
                        return;
                    }
                    if (s_origKageDraw)
                        s_origKageDraw(rdram, ctx, rt);
                },
                ReplacementStatus::Native,
                "Skips shadow blob projection/draw in Ultra Potato Mode");
        }

        constexpr uint32_t kFlareDepthReadback = 0x003155F8u;
        if (runtime.hasFunction(kFlareDepthReadback))
        {
            FunctionHooks::instance().replace(
                kFlareDepthReadback,
                "sub_003155F8_stub",
                [](uint8_t *, R5900Context *ctx, PS2Runtime *) {
                    if (ctx)
                    {
                        ctx->r[2] = _mm_setzero_si128();
                        ctx->pc = GPR_U32(ctx, 31);
                    }
                },
                ReplacementStatus::Native,
                "bypass flare GS depth readback stall on mobile");
        }


        constexpr uint32_t kFlipChainBuilder = 0x0030B870u;
        if (runtime.hasFunction(kFlipChainBuilder))
        {
            static GuestFunction s_origFlipBuilder = runtime.lookupFunction(kFlipChainBuilder);
            FunctionHooks::instance().replace(
                kFlipChainBuilder,
                "game_frame_counter_fast",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    godhand_perf_record_game_frame();
                    g_esp07FrameSeq.fetch_add(1u, std::memory_order_relaxed);
                    godhand::notifyFrameHeartbeat();
                    ps2x::asyncvif::notifyGameFrame();
                    static uint32_t s_affinityReassertCounter = 0;
                    if (++s_affinityReassertCounter >= 120) {
                        s_affinityReassertCounter = 0;
                        godhand_reassert_thread_affinities();
                    }
                    if (checkStreamVolumesDirty())
                        reapplyStreamVolumes(rdram, ctx, rt);
                    if (rdram)
                    {
                        const uint32_t fullFlickerOff = 0x80u;
                        std::memcpy(rdram + 0x003C3CCCu, &fullFlickerOff, sizeof(fullFlickerOff));
// Frame divider & rates are now dynamically managed by kamite::frameStart
                        // Enforce non-stretched widescreen / ultrawide FOV, HUD layout, screen fade, and attack cone every frame
                        godhand::mobile::applyWidescreenPatch(rdram, godhand::mobile::getAspectMode());
                        godhand::mobile::applyWidescreenHudAndConePatches(rdram, godhand::mobile::getAspectMode(), godhand::mobile::getHudLayout());
                        CheatsEngine::instance().applyFrameCheats(rdram);
                    }
                    if (s_origFlipBuilder)
                        s_origFlipBuilder(rdram, ctx, rt);
                },
                ReplacementStatus::Native,
                "lock-free combined flicker-off + dynamic 60/30 FPS frame counter + cheats engine");
        }

        constexpr uint32_t kCockRouletteMove = 0x00145810u;
        if (runtime.hasFunction(kCockRouletteMove))
        {
            static GuestFunction s_origCockRouletteMove = runtime.lookupFunction(kCockRouletteMove);
            FunctionHooks::instance().replace(
                kCockRouletteMove,
                "cCockRoulette_Move_hook",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    kamite::markRouletteSeen();
                    if (s_origCockRouletteMove)
                        s_origCockRouletteMove(rdram, ctx, rt);
                },
                ReplacementStatus::Native,
                "keep roulette wheel seen flag alive while active");
        }

        // DevSeville 60 FPS GS Patches (sceGsResetGraph & sceGsSetDefDispEnv)
        constexpr uint32_t kSceGsResetGraph = 0x003951F8u;
        if (runtime.hasFunction(kSceGsResetGraph))
        {
            static GuestFunction s_origGsReset = runtime.lookupFunction(kSceGsResetGraph);
            FunctionHooks::instance().replace(
                kSceGsResetGraph,
                "sceGsResetGraph_devseville_60fps",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    if (godhand::mobile::getFpsMode() == 1) // 60 FPS
                    {
                        // DevSeville 60 FPS patch (SLUS-21503):
                        // 00395204 lui a1, 0000 -> SCE_GS_NOINTERLACE (0)
                        // 0039520c lui a2, 0050 -> SCE_GS_DTV480P (0x50 = 60Hz progressive)
                        // 00395214 lui a3, 0001 -> SCE_GS_FIELD (1 = FRAME)
                        SET_GPR_S32(ctx, 5, 0);
                        SET_GPR_S32(ctx, 6, 0x50);
                        SET_GPR_S32(ctx, 7, 1);
                    }
                    if (s_origGsReset)
                        s_origGsReset(rdram, ctx, rt);
                },
                ReplacementStatus::Native,
                "DevSeville 60 FPS GS reset mode hook");
        }

        // Option A: Completely bypass God Hand's post-processing color filter & depth-of-field blur passes.
        // Guarantees razor-sharp cutscenes and town vistas with zero halos, zero ghosting, and zero GPU overhead.
        constexpr uint32_t kClassCFilterMain = 0x002A0940u;
        if (runtime.hasFunction(kClassCFilterMain))
        {
            FunctionHooks::instance().replace(
                kClassCFilterMain,
                "classCFILTER_TAG_Filter_main_optA",
                [](uint8_t */*rdram*/, R5900Context *ctx, PS2Runtime */*rt*/) {
                    if (ctx)
                    {
                        ctx->pc = GPR_U32(ctx, 31);
                    }
                },
                ReplacementStatus::Native,
                "Option A: Bypasses post-processing blur and depth-of-field quad filter for razor-sharp cutscenes");
        }

        // Cutscene Startup Optimization:
        // In Sony PS2 EE SDK, sceGsExecStoreImage initiates local-to-host VRAM transfer and then
        // spin-waits on CSR.FINISH (0x12001000 bit 1). On Android, GPU-to-CPU VRAM readback is disabled
        // for performance (ReadFifo is a non-blocking no-op in Bridge.cpp). Fast-pathing this hook
        // immediately returns 0 in v0, eliminating the 15 consecutive 50–90ms spin-wait stalls
        // at 0x00395C08 that cause severe frametime drops during cutscene asset initialization.
        constexpr uint32_t kSceGsExecStoreImage = 0x003958D8u;
        if (runtime.hasFunction(kSceGsExecStoreImage))
        {
            FunctionHooks::instance().replace(
                kSceGsExecStoreImage,
                "sceGsExecStoreImage_android_fastpath",
                [](uint8_t */*rdram*/, R5900Context *ctx, PS2Runtime */*rt*/) {
                    if (ctx)
                    {
                        SET_GPR_S32(ctx, 2, 0); // v0 = 0 (success)
                        ctx->pc = GPR_U32(ctx, 31); // return via ra
                    }
                },
                ReplacementStatus::Native,
                "Bypasses 50-90ms hardware spin loop waiting for CSR.FINISH during cutscene initialization");
        }

        constexpr uint32_t kSceGsSetDefDispEnv = 0x00396570u;
        if (runtime.hasFunction(kSceGsSetDefDispEnv))
        {
            static GuestFunction s_origSetDefDispEnv = runtime.lookupFunction(kSceGsSetDefDispEnv);
            FunctionHooks::instance().replace(
                kSceGsSetDefDispEnv,
                "sceGsSetDefDispEnv_devseville_60fps",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    if (godhand::mobile::getFpsMode() == 1) // 60 FPS
                    {
                        // DevSeville 60 FPS: 00396594 lui t1, 0010
                        SET_GPR_S32(ctx, 9, 0x10);
                    }
                    if (s_origSetDefDispEnv)
                        s_origSetDefDispEnv(rdram, ctx, rt);
                },
                ReplacementStatus::Native,
                "DevSeville 60 FPS display environment hook");
        }

        // Invulnerability is handled cleanly via GameWork Dbg::kPlMuteki + playerPtr +0x54C in cheats_engine.cpp.

        // Technique Mastery: Unlock All Techniques & Skills
        constexpr uint32_t kCoreSave_getSkill = 0x001FAF58u;
        if (runtime.hasFunction(kCoreSave_getSkill))
        {
            static GuestFunction s_origGetSkill = runtime.lookupFunction(kCoreSave_getSkill);
            FunctionHooks::instance().replace(
                kCoreSave_getSkill,
                "cCoreSave_getSkill_cheat",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    if (CheatsEngine::instance().isCheatEnabled("all_techniques"))
                    {
                        // Return 1: skill is possessed and unlocked!
                        SET_GPR_S32(ctx, 2, 1);
                        ctx->pc = GPR_U32(ctx, 31);
                        return;
                    }
                    if (s_origGetSkill)
                        s_origGetSkill(rdram, ctx, rt);
                },
                ReplacementStatus::Native,
                "Unlock all techniques and skills hook");
        }

        // Combat roulette timer freeze & pacing are handled in func_00114608 (0x1147CC) and func_00145238 (0x14530C).

        // CRI ADX Stream Volume Hook 1-channel (0x00373FF0)
        // Per-bank cutscene trace state so BGM fade-outs (bank=0x80) never crowd out voice streams (bank=0x81).
        struct CutsceneAudioTraceState
        {
            uint32_t epoch = 0u;
            uint32_t vol1PerBank[4] = {};
            uint32_t vol1ChgPerBank[4] = {};
            float lastVol1Asked[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
            uint32_t volNPerBank[4] = {};
            uint32_t bgmSetupCount = 0u;
            uint32_t adxtStartCount = 0u;
            uint32_t adxtStopCount = 0u;
            uint32_t adxtPauseCount = 0u;
            uint32_t adxtExecChangeCount = 0u;
            uint32_t execHandle[4] = {};
            uint64_t execLastSig[4] = {~0ull, ~0ull, ~0ull, ~0ull};
            uint32_t execCalls[4] = {};
            uint32_t bgmLoadChangeCount = 0u;
            uint32_t lastLoadBits[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
            bool wasInCutscene = false;

            void syncCutscene(bool inCutscene)
            {
                if (inCutscene && !wasInCutscene)
                {
                    ++epoch;
                    std::fill(std::begin(vol1PerBank), std::end(vol1PerBank), 0u);
                    std::fill(std::begin(vol1ChgPerBank), std::end(vol1ChgPerBank), 0u);
                    std::fill(std::begin(lastVol1Asked), std::end(lastVol1Asked), -1.0f);
                    std::fill(std::begin(volNPerBank), std::end(volNPerBank), 0u);
                    bgmSetupCount = 0u;
                    adxtStartCount = 0u;
                    adxtStopCount = 0u;
                    adxtPauseCount = 0u;
                    adxtExecChangeCount = 0u;
                    std::fill(std::begin(execHandle), std::end(execHandle), 0u);
                    std::fill(std::begin(execLastSig), std::end(execLastSig), ~0ull);
                    std::fill(std::begin(execCalls), std::end(execCalls), 0u);
                    bgmLoadChangeCount = 0u;
                    lastLoadBits[0] = 0xFFFFFFFFu;
                    lastLoadBits[1] = 0xFFFFFFFFu;
                }
                wasInCutscene = inCutscene;
            }
        };
        static CutsceneAudioTraceState s_csAudioTrace;

        if (runtime.hasFunction(kStreamVolume1))
        {
            s_origStreamVolume1 = runtime.lookupFunction(kStreamVolume1);
            FunctionHooks::instance().replace(
                kStreamVolume1,
                "func_00373FF0_volume1",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    const uint32_t node = GPR_U32(ctx, 4);
                    const uint32_t category = GPR_U32(ctx, 5);
                    const float asked = ctx->f[12];
                    recordStreamCall(node, category, -1, asked);

                    const bool music = isMusicNode(rdram, node);
                    const float gain = (music ? s_musicGain : s_voicesGain).load(std::memory_order_relaxed);
                    const bool inCs = godhand_deep_prof_is_in_cutscene() != 0;
                    s_csAudioTrace.syncCutscene(inCs);
                    if (inCs)
                    {
                        int32_t bank = 0;
                        if (rdram && node < 0x02000000u - 0x90u)
                            std::memcpy(&bank, rdram + node + 0x8Cu, sizeof(bank));
                        const uint32_t bucket = (bank == 0x80) ? 0u : (bank == 0x81) ? 1u : (bank == 0x82) ? 2u : 3u;
                        const bool changed = (asked != s_csAudioTrace.lastVol1Asked[bucket]);
                        if (s_csAudioTrace.vol1PerBank[bucket] < 16u ||
                            (changed && s_csAudioTrace.vol1ChgPerBank[bucket] < 8u))
                        {
                            if (s_csAudioTrace.vol1PerBank[bucket] < 16u)
                                ++s_csAudioTrace.vol1PerBank[bucket];
                            else
                                ++s_csAudioTrace.vol1ChgPerBank[bucket];
                            s_csAudioTrace.lastVol1Asked[bucket] = asked;
                            char nbuf[176];
                            std::snprintf(nbuf, sizeof(nbuf),
                                          "[adx-cs] vol1 node=0x%08x bank=0x%x cat=%u music=%d asked=%.3f gain=%.3f",
                                          node, static_cast<unsigned>(bank), category, music ? 1 : 0, asked, gain);
                            godhand_deep_prof_log_note(nbuf);
                        }
                    }

                    ctx->f[12] = asked * gain;
                    if (s_origStreamVolume1)
                        s_origStreamVolume1(rdram, ctx, rt);

                    if (rdram && node >= 0x100000u && node < 0x02000000u - 0x20u)
                        std::memcpy(rdram + node + 0x14u, &asked, sizeof(asked));
                    ctx->f[12] = asked;
                },
                ReplacementStatus::Native,
                "CRI ADX 1-channel stream volume scaling");
        }

        // CRI ADX Stream Volume Hook multi-channel (0x003745C0)
        if (runtime.hasFunction(kStreamVolumeN))
        {
            s_origStreamVolumeN = runtime.lookupFunction(kStreamVolumeN);
            FunctionHooks::instance().replace(
                kStreamVolumeN,
                "func_003745C0_volumeN",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    const uint32_t node = GPR_U32(ctx, 4);
                    const uint32_t category = GPR_U32(ctx, 5);
                    const int32_t channel = static_cast<int32_t>(GPR_U32(ctx, 6));
                    const float asked = ctx->f[12];
                    recordStreamCall(node, category, channel, asked);

                    const bool music = isMusicNode(rdram, node);
                    const float gain = (music ? s_musicGain : s_voicesGain).load(std::memory_order_relaxed);
                    const bool inCs = godhand_deep_prof_is_in_cutscene() != 0;
                    s_csAudioTrace.syncCutscene(inCs);
                    if (inCs)
                    {
                        int32_t bank = 0;
                        if (rdram && node < 0x02000000u - 0x90u)
                            std::memcpy(&bank, rdram + node + 0x8Cu, sizeof(bank));
                        const uint32_t bucket = (bank == 0x80) ? 0u : (bank == 0x81) ? 1u : (bank == 0x82) ? 2u : 3u;
                        if (s_csAudioTrace.volNPerBank[bucket] < 16u)
                        {
                            ++s_csAudioTrace.volNPerBank[bucket];
                            char nbuf[184];
                            std::snprintf(nbuf, sizeof(nbuf),
                                          "[adx-cs] volN node=0x%08x bank=0x%x cat=%u ch=%d music=%d asked=%.3f gain=%.3f",
                                          node, static_cast<unsigned>(bank), category, channel, music ? 1 : 0, asked, gain);
                            godhand_deep_prof_log_note(nbuf);
                        }
                    }

                    ctx->f[12] = asked * gain;
                    if (s_origStreamVolumeN)
                        s_origStreamVolumeN(rdram, ctx, rt);

                    if (rdram && node >= 0x100000u && node < 0x02000000u - 0x100u) {
                        const uint32_t offset = 0x14u + static_cast<uint32_t>(channel >= 0 ? channel : 0) * 4u;
                        std::memcpy(rdram + node + offset, &asked, sizeof(asked));
                    }
                    ctx->f[12] = asked;
                },
                ReplacementStatus::Native,
                "CRI ADX multi-channel stream volume scaling");
        }

        // Cutscene-gated stream setup & ADXT diagnostics (zero overhead outside cutscenes).
        constexpr uint32_t kBgmNodeSetup = 0x002CC728u;
        if (runtime.hasFunction(kBgmNodeSetup))
        {
            static GuestFunction s_origBgmNodeSetup = runtime.lookupFunction(kBgmNodeSetup);
            FunctionHooks::instance().replace(
                kBgmNodeSetup,
                "cSndBgmNode_Setup_trace",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    const bool inCs = godhand_deep_prof_is_in_cutscene() != 0;
                    s_csAudioTrace.syncCutscene(inCs);
                    const uint32_t node = GPR_U32(ctx, 4);
                    const int32_t bank = GPR_S32(ctx, 5);
                    const uint32_t reqPtr = GPR_U32(ctx, 6);
                    const uint32_t flags = GPR_U32(ctx, 7);
                    int32_t reqNo = -1, state = -1, param = 0;
                    if (inCs && rdram && reqPtr >= 0x100000u && reqPtr < 0x02000000u - 16u)
                    {
                        std::memcpy(&reqNo, rdram + reqPtr + 0u, sizeof(reqNo));
                        std::memcpy(&state, rdram + reqPtr + 4u, sizeof(state));
                        std::memcpy(&param, rdram + reqPtr + 8u, sizeof(param));
                    }
                    if (s_origBgmNodeSetup)
                        s_origBgmNodeSetup(rdram, ctx, rt);
                    if (inCs && s_csAudioTrace.bgmSetupCount < 24u)
                    {
                        ++s_csAudioTrace.bgmSetupCount;
                        char nbuf[192];
                        std::snprintf(nbuf, sizeof(nbuf),
                                      "[adx-cs] bgmSetup node=0x%08x bank=%d req=%d st=%d param=%d fl=0x%x ret=%d",
                                      node, bank, reqNo, state, param, flags, GPR_S32(ctx, 2));
                        godhand_deep_prof_log_note(nbuf);
                    }
                },
                ReplacementStatus::Native,
                "Cutscene BGM/voice node setup diagnostic");
        }

        auto installAdxtTrace = [&](uint32_t addr, const char *name, const char *tag) {
            if (!runtime.hasFunction(addr)) return;
            static GuestFunction s_origList[4] = {};
            static const char *s_tagList[4] = {};
            static size_t s_slot = 0u;
            const size_t idx = s_slot++;
            if (idx >= 4u) return;
            s_origList[idx] = runtime.lookupFunction(addr);
            s_tagList[idx] = tag;
            switch (idx)
            {
            case 0:
                FunctionHooks::instance().replace(addr, name, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    const bool inCs = godhand_deep_prof_is_in_cutscene() != 0;
                    s_csAudioTrace.syncCutscene(inCs);
                    if (inCs && s_csAudioTrace.adxtStartCount < 24u)
                    {
                        ++s_csAudioTrace.adxtStartCount;
                        char nbuf[192];
                        std::snprintf(nbuf, sizeof(nbuf), "[adx-cs] %s stm=0x%08x sj=0x%08x ra=0x%08x",
                                      s_tagList[0], GPR_U32(ctx, 4), GPR_U32(ctx, 5), GPR_U32(ctx, 31));
                        godhand_deep_prof_log_note(nbuf);
                    }
                    if (s_origList[0]) s_origList[0](rdram, ctx, rt);
                }, ReplacementStatus::Native, "Cutscene ADXT start diagnostic");
                break;
            case 1:
                FunctionHooks::instance().replace(addr, name, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    const bool inCs = godhand_deep_prof_is_in_cutscene() != 0;
                    s_csAudioTrace.syncCutscene(inCs);
                    if (inCs && s_csAudioTrace.adxtStartCount < 24u)
                    {
                        ++s_csAudioTrace.adxtStartCount;
                        const uint32_t h = GPR_U32(ctx, 4);
                        char nbuf[256];
                        if (rdram && h >= 0x100000u && h < 0x02000000u - 0xB0u)
                        {
                            uint32_t dec = 0u, stm = 0u, rna = 0u, sj = 0u;
                            std::memcpy(&dec, rdram + h + 0x04u, sizeof(dec));
                            std::memcpy(&stm, rdram + h + 0x08u, sizeof(stm));
                            std::memcpy(&rna, rdram + h + 0x0Cu, sizeof(rna));
                            std::memcpy(&sj, rdram + h + 0x10u, sizeof(sj));
                            std::snprintf(nbuf, sizeof(nbuf),
                                          "[adx-cs] %s h=0x%08x a1=0x%x a2=0x%x a3=0x%x ra=0x%08x hdr=%02x.%02x.%02x.%02x dec=0x%08x stm=0x%08x rna=0x%08x sj=0x%08x p=%u",
                                          s_tagList[1], h, GPR_U32(ctx, 5), GPR_U32(ctx, 6), GPR_U32(ctx, 7), GPR_U32(ctx, 31),
                                          rdram[h + 0u], rdram[h + 1u], rdram[h + 2u], rdram[h + 3u],
                                          dec, stm, rna, sj, static_cast<unsigned>(rdram[h + 0xACu]));
                        }
                        else
                        {
                            std::snprintf(nbuf, sizeof(nbuf), "[adx-cs] %s h=0x%08x a1=0x%x a2=0x%x a3=0x%x ra=0x%08x",
                                          s_tagList[1], h, GPR_U32(ctx, 5), GPR_U32(ctx, 6), GPR_U32(ctx, 7), GPR_U32(ctx, 31));
                        }
                        godhand_deep_prof_log_note(nbuf);
                    }
                    if (s_origList[1]) s_origList[1](rdram, ctx, rt);
                }, ReplacementStatus::Native, "Cutscene ADXT start diagnostic");
                break;
            case 2:
                FunctionHooks::instance().replace(addr, name, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    const bool inCs = godhand_deep_prof_is_in_cutscene() != 0;
                    s_csAudioTrace.syncCutscene(inCs);
                    if (inCs && s_csAudioTrace.adxtStartCount < 24u)
                    {
                        ++s_csAudioTrace.adxtStartCount;
                        char nbuf[192];
                        std::snprintf(nbuf, sizeof(nbuf), "[adx-cs] %s h=0x%08x sj=0x%08x ra=0x%08x",
                                      s_tagList[2], GPR_U32(ctx, 4), GPR_U32(ctx, 5), GPR_U32(ctx, 31));
                        godhand_deep_prof_log_note(nbuf);
                    }
                    if (s_origList[2]) s_origList[2](rdram, ctx, rt);
                }, ReplacementStatus::Native, "Cutscene ADXT start diagnostic");
                break;
            case 3:
                FunctionHooks::instance().replace(addr, name, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    const bool inCs = godhand_deep_prof_is_in_cutscene() != 0;
                    s_csAudioTrace.syncCutscene(inCs);
                    if (inCs && s_csAudioTrace.adxtStartCount < 24u)
                    {
                        ++s_csAudioTrace.adxtStartCount;
                        char nbuf[192];
                        std::snprintf(nbuf, sizeof(nbuf), "[adx-cs] %s h=0x%08x afs=0x%08x idx=%u ra=0x%08x",
                                      s_tagList[3], GPR_U32(ctx, 4), GPR_U32(ctx, 5), GPR_U32(ctx, 6), GPR_U32(ctx, 31));
                        godhand_deep_prof_log_note(nbuf);
                    }
                    if (s_origList[3]) s_origList[3](rdram, ctx, rt);
                }, ReplacementStatus::Native, "Cutscene ADXT start diagnostic");
                break;
            }
        };
        installAdxtTrace(0x00328E38u, "ADXSTM_SetSj_trace", "ADXSTM_SetSj");
        installAdxtTrace(0x00329C68u, "adxt_start_stm_trace", "start_stm");
        installAdxtTrace(0x00329D78u, "adxt_StartSj_trace", "StartSj");
        installAdxtTrace(0x0032A160u, "adxt_StartMemIdx_trace", "StartMemIdx");

        // CRI ADX error reporters (always active, capped to keep logs clean & pure ASCII).
        static uint32_t s_adxErrLogCount = 0u;
        constexpr uint32_t kAdxErr1 = 0x0033F130u;
        if (runtime.hasFunction(kAdxErr1))
        {
            static GuestFunction s_origAdxErr1 = runtime.lookupFunction(kAdxErr1);
            FunctionHooks::instance().replace(
                kAdxErr1,
                "ADXERR_Error1_trace",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    if (s_adxErrLogCount < 24u)
                    {
                        ++s_adxErrLogCount;
                        const std::string msg = readGuestString(rdram, GPR_U32(ctx, 4), 120u);
                        char nbuf[256];
                        std::snprintf(nbuf, sizeof(nbuf), "[adx-err] err1 ra=0x%08x msg=\"%s\"",
                                      GPR_U32(ctx, 31), msg.c_str());
                        godhand_deep_prof_log_note(nbuf);
#if defined(__ANDROID__)
                        __android_log_print(ANDROID_LOG_WARN, "GodHandRecomp", "%s", nbuf);
#endif
                    }
                    if (s_origAdxErr1) s_origAdxErr1(rdram, ctx, rt);
                },
                ReplacementStatus::Native,
                "CRI ADX error message diagnostic");
        }

        static uint32_t s_adxErr2LogCount = 0u;
        constexpr uint32_t kAdxErr2 = 0x0033F1A8u;
        if (runtime.hasFunction(kAdxErr2))
        {
            static GuestFunction s_origAdxErr2 = runtime.lookupFunction(kAdxErr2);
            FunctionHooks::instance().replace(
                kAdxErr2,
                "ADXERR_Error2_trace",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    if (s_adxErr2LogCount < 24u)
                    {
                        ++s_adxErr2LogCount;
                        const std::string fmt = readGuestString(rdram, GPR_U32(ctx, 4), 120u);
                        const std::string arg = readGuestString(rdram, GPR_U32(ctx, 5), 120u);
                        char nbuf[320];
                        std::snprintf(nbuf, sizeof(nbuf), "[adx-err] err2 ra=0x%08x fmt=\"%s\" arg=\"%s\"",
                                      GPR_U32(ctx, 31), fmt.c_str(), arg.c_str());
                        godhand_deep_prof_log_note(nbuf);
#if defined(__ANDROID__)
                        __android_log_print(ANDROID_LOG_WARN, "GodHandRecomp", "%s", nbuf);
#endif
                    }
                    if (s_origAdxErr2) s_origAdxErr2(rdram, ctx, rt);
                },
                ReplacementStatus::Native,
                "CRI ADX formatted error message diagnostic");
        }

        // Cutscene-gated ADXT stop diagnostics (captures error stops from func_0032C5F8 and normal stops).
        auto installAdxtStopTrace = [&](uint32_t addr, const char *name, const char *tag, uint32_t skipRa) {
            if (!runtime.hasFunction(addr)) return;
            static GuestFunction s_origStopList[3] = {};
            static const char *s_stopTagList[3] = {};
            static uint32_t s_stopSkipRa[3] = {};
            static size_t s_stopSlot = 0u;
            const size_t idx = s_stopSlot++;
            if (idx >= 3u) return;
            s_origStopList[idx] = runtime.lookupFunction(addr);
            s_stopTagList[idx] = tag;
            s_stopSkipRa[idx] = skipRa;
            auto dispatchStop = [](size_t slot, uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                const bool inCs = godhand_deep_prof_is_in_cutscene() != 0;
                s_csAudioTrace.syncCutscene(inCs);
                const uint32_t ra = GPR_U32(ctx, 31);
                if (inCs && (s_stopSkipRa[slot] == 0u || ra != s_stopSkipRa[slot]) && s_csAudioTrace.adxtStopCount < 24u)
                {
                    ++s_csAudioTrace.adxtStopCount;
                    const uint32_t h = GPR_U32(ctx, 4);
                    char nbuf[256];
                    if (rdram && h >= 0x100000u && h < 0x02000000u - 0xB0u)
                    {
                        uint32_t dec = 0u, stm = 0u, sj = 0u;
                        std::memcpy(&dec, rdram + h + 0x04u, sizeof(dec));
                        std::memcpy(&stm, rdram + h + 0x08u, sizeof(stm));
                        std::memcpy(&sj, rdram + h + 0x10u, sizeof(sj));
                        std::snprintf(nbuf, sizeof(nbuf),
                                      "[adx-cs] %s h=0x%08x ra=0x%08x hdr=%02x.%02x.%02x.%02x dec=0x%08x stm=0x%08x sj=0x%08x",
                                      s_stopTagList[slot], h, ra,
                                      rdram[h + 0u], rdram[h + 1u], rdram[h + 2u], rdram[h + 3u],
                                      dec, stm, sj);
                    }
                    else
                    {
                        std::snprintf(nbuf, sizeof(nbuf), "[adx-cs] %s h=0x%08x ra=0x%08x",
                                      s_stopTagList[slot], h, ra);
                    }
                    godhand_deep_prof_log_note(nbuf);
                }
                if (s_origStopList[slot]) s_origStopList[slot](rdram, ctx, rt);
            };
            static decltype(dispatchStop) s_dispatchStop = dispatchStop;
            switch (idx)
            {
            case 0:
                FunctionHooks::instance().replace(addr, name, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    s_dispatchStop(0u, rdram, ctx, rt);
                }, ReplacementStatus::Native, "Cutscene ADXT stop diagnostic");
                break;
            case 1:
                FunctionHooks::instance().replace(addr, name, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    s_dispatchStop(1u, rdram, ctx, rt);
                }, ReplacementStatus::Native, "Cutscene ADXT stop diagnostic");
                break;
            case 2:
                FunctionHooks::instance().replace(addr, name, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    s_dispatchStop(2u, rdram, ctx, rt);
                }, ReplacementStatus::Native, "Cutscene ADXT stop diagnostic");
                break;
            }
        };
        installAdxtStopTrace(0x00329E08u, "ADXT_Stop_trace", "stop_329E08", 0u);
        installAdxtStopTrace(0x00329EA8u, "ADXT_ErrStop_trace", "stop_329EA8", 0u);
        installAdxtStopTrace(0x00329ED8u, "ADXT_StopInner_trace", "stop_329ED8", 0x00329EC4u);

        // Cutscene-gated ADXT_Pause (0x0032B340) trace.
        constexpr uint32_t kAdxtPause = 0x0032B340u;
        if (runtime.hasFunction(kAdxtPause))
        {
            static GuestFunction s_origAdxtPause = runtime.lookupFunction(kAdxtPause);
            FunctionHooks::instance().replace(
                kAdxtPause,
                "ADXT_Pause_trace",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    const bool inCs = godhand_deep_prof_is_in_cutscene() != 0;
                    s_csAudioTrace.syncCutscene(inCs);
                    if (inCs && s_csAudioTrace.adxtPauseCount < 24u)
                    {
                        ++s_csAudioTrace.adxtPauseCount;
                        const uint32_t h = GPR_U32(ctx, 4);
                        const int32_t sw = GPR_S32(ctx, 5);
                        int prevPa = -1, st = -1;
                        if (rdram && h >= 0x100000u && h < 0x02000000u - 0x80u)
                        {
                            prevPa = rdram[h + 0x72u];
                            st = rdram[h + 0x01u];
                        }
                        char nbuf[192];
                        std::snprintf(nbuf, sizeof(nbuf),
                                      "[adx-cs] pause h=0x%08x sw=%d prev=%d st=%d ra=0x%08x",
                                      h, sw, prevPa, st, GPR_U32(ctx, 31));
                        godhand_deep_prof_log_note(nbuf);
                    }
                    if (s_origAdxtPause) s_origAdxtPause(rdram, ctx, rt);
                },
                ReplacementStatus::Native,
                "Cutscene ADXT pause diagnostic");
        }

        // Cutscene-gated ADXT_ExecHndl (0x0032C5F8) state-transition & periodic snapshot trace.
        constexpr uint32_t kAdxtExecHndl = 0x0032C5F8u;
        if (runtime.hasFunction(kAdxtExecHndl))
        {
            static GuestFunction s_origAdxtExecHndl = runtime.lookupFunction(kAdxtExecHndl);
            FunctionHooks::instance().replace(
                kAdxtExecHndl,
                "ADXT_ExecHndl_trace",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    const bool inCs = godhand_deep_prof_is_in_cutscene() != 0;
                    s_csAudioTrace.syncCutscene(inCs);
                    const uint32_t h = GPR_U32(ctx, 4);
                    if (s_origAdxtExecHndl) s_origAdxtExecHndl(rdram, ctx, rt);
                    if (!inCs || !rdram || h < 0x100000u || h >= 0x02000000u - 0xD0u)
                        return;
                    size_t slot = 4u;
                    for (size_t i = 0u; i < 4u; ++i)
                    {
                        if (s_csAudioTrace.execHandle[i] == h) { slot = i; break; }
                        if (s_csAudioTrace.execHandle[i] == 0u && slot == 4u) slot = i;
                    }
                    if (slot >= 4u) return;
                    s_csAudioTrace.execHandle[slot] = h;
                    const uint32_t n = ++s_csAudioTrace.execCalls[slot];

                    uint32_t dec = 0u, stm = 0u, rna = 0u, sj = 0u;
                    std::memcpy(&dec, rdram + h + 0x04u, 4u);
                    std::memcpy(&stm, rdram + h + 0x08u, 4u);
                    std::memcpy(&rna, rdram + h + 0x0Cu, 4u);
                    std::memcpy(&sj, rdram + h + 0x10u, 4u);
                    const bool decOk = (dec >= 0x100000u && dec < 0x02000000u - 0x20u);
                    const bool stmOk = (stm >= 0x100000u && stm < 0x02000000u - 0x20u);
                    const bool rnaOk = (rna >= 0x100000u && rna < 0x02000000u - 0x60u);
                    const bool sjOk = (sj >= 0x100000u && sj < 0x02000000u - 0x20u);

                    const uint8_t b0 = rdram[h + 0x00u], b1 = rdram[h + 0x01u];
                    const uint8_t b2 = rdram[h + 0x02u], b3 = rdram[h + 0x03u];
                    const uint8_t pa = rdram[h + 0x72u], pend = rdram[h + 0xACu];
                    const uint8_t decSt = decOk ? rdram[dec + 0x01u] : 0xFFu;
                    const uint8_t rnaPl = rnaOk ? rdram[rna + 0x58u] : 0xFFu;
                    const uint8_t rnaSp = rnaOk ? rdram[rna + 0x5Bu] : 0xFFu;

                    const uint64_t sig = uint64_t(b0) | (uint64_t(b1) << 8) | (uint64_t(b2) << 16) |
                                         (uint64_t(b3) << 24) | (uint64_t(pa) << 32) | (uint64_t(pend) << 40) |
                                         (uint64_t(decSt) << 48) | (uint64_t(rnaPl & 0xFu) << 56) |
                                         (uint64_t(rnaSp & 0xFu) << 60);
                    const bool changed = (sig != s_csAudioTrace.execLastSig[slot]);
                    const bool snap = (n == 30u || n == 60u || n == 120u);
                    if ((changed && s_csAudioTrace.adxtExecChangeCount < 32u) || snap)
                    {
                        if (changed && !snap) ++s_csAudioTrace.adxtExecChangeCount;
                        s_csAudioTrace.execLastSig[slot] = sig;
                        int32_t g708 = 0, g710 = 0, h48 = 0, h8c = 0, h90 = 0;
                        uint32_t s0 = 0u, s1 = 0u, j0 = 0u, j1 = 0u;
                        std::memcpy(&g708, rdram + 0x3E0708u, 4u);
                        std::memcpy(&g710, rdram + 0x3E0710u, 4u);
                        std::memcpy(&h48, rdram + h + 0x48u, 4u);
                        std::memcpy(&h8c, rdram + h + 0x8Cu, 4u);
                        std::memcpy(&h90, rdram + h + 0x90u, 4u);
                        if (stmOk) { std::memcpy(&s0, rdram + stm, 4u); std::memcpy(&s1, rdram + stm + 4u, 4u); }
                        if (sjOk) { std::memcpy(&j0, rdram + sj, 4u); std::memcpy(&j1, rdram + sj + 4u, 4u); }
                        char nbuf[320];
                        std::snprintf(nbuf, sizeof(nbuf),
                                      "[adx-cs] %s#%u h=0x%08x hdr=%02x.%02x.%02x.%02x pa=%u p=%u decSt=%u rna=%u/%u g=%d/%d h48=%d h8c=%d h90=%d stm=%x/%x sj=%x/%x",
                                      snap ? "snap" : "exec", n, h, b0, b1, b2, b3, pa, pend, decSt,
                                      rnaPl, rnaSp, g708, g710, h48, h8c, h90, s0, s1, j0, j1);
                        godhand_deep_prof_log_note(nbuf);
                    }
                },
                ReplacementStatus::Native,
                "Cutscene ADXT state transition diagnostic");
        }

        constexpr uint32_t kBgmDataUpdateLoad = 0x002CF760u;
        if (runtime.hasFunction(kBgmDataUpdateLoad))
        {
            static GuestFunction s_origBgmUpdateLoad = runtime.lookupFunction(kBgmDataUpdateLoad);
            FunctionHooks::instance().replace(
                kBgmDataUpdateLoad,
                "cBgmData_UpdateLoad_trace",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    const bool inCs = godhand_deep_prof_is_in_cutscene() != 0;
                    s_csAudioTrace.syncCutscene(inCs);
                    const uint32_t d = GPR_U32(ctx, 4);
                    uint32_t beforeBits = 0u;
                    const bool valid = inCs && rdram && d >= 0x100000u && d < 0x02000000u - 0x44u;
                    if (valid)
                        std::memcpy(&beforeBits, rdram + d + 0x00u, sizeof(beforeBits));
                    if (s_origBgmUpdateLoad)
                        s_origBgmUpdateLoad(rdram, ctx, rt);
                    if (valid && s_csAudioTrace.bgmLoadChangeCount < 32u)
                    {
                        uint32_t afterBits = 0u;
                        std::memcpy(&afterBits, rdram + d + 0x00u, sizeof(afterBits));
                        const uint32_t slot = (d >> 6) & 1u;
                        if (afterBits != beforeBits || afterBits != s_csAudioTrace.lastLoadBits[slot])
                        {
                            s_csAudioTrace.lastLoadBits[slot] = afterBits;
                            ++s_csAudioTrace.bgmLoadChangeCount;
                            int32_t f18 = 0, f1c = 0, f20 = 0;
                            std::memcpy(&f18, rdram + d + 0x18u, sizeof(f18));
                            std::memcpy(&f1c, rdram + d + 0x1Cu, sizeof(f1c));
                            std::memcpy(&f20, rdram + d + 0x20u, sizeof(f20));
                            char nbuf[192];
                            std::snprintf(nbuf, sizeof(nbuf),
                                          "[adx-cs] bgmLoad d=0x%08x bits=0x%x->0x%x f18=%d f1c=%d f20=%d",
                                          d, beforeBits, afterBits, f18, f1c, f20);
                            godhand_deep_prof_log_note(nbuf);
                        }
                    }
                },
                ReplacementStatus::Native,
                "Cutscene BGM load state change diagnostic");
        }

        constexpr uint32_t kGetCostumeNo = 0x001FC0A8u;
        if (runtime.hasFunction(kGetCostumeNo))
        {
            static GuestFunction s_origCostume = runtime.lookupFunction(kGetCostumeNo);
            FunctionHooks::instance().replace(
                kGetCostumeNo,
                "cCoreSave_getCostumeNo_cheat",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    if (s_origCostume)
                        s_origCostume(rdram, ctx, rt);
                    int costume = CheatsEngine::instance().getCheatInt("gene_costume");
                    bool dbl = CheatsEngine::instance().isCheatEnabled("double_god_hand");
                    if (costume != 0 || dbl) {
                        uint32_t v0 = (uint32_t)((costume * 2) | (dbl ? 1 : 0));
                        SET_GPR_ZE32(ctx, 2, v0);
                    }
                    if (ctx && ctx->pc == kGetCostumeNo) {
                        ctx->pc = GPR_U32(ctx, 31);
                    }
                },
                ReplacementStatus::Native,
                "Double God Hand and Gene Costume modifier hook");
        }

        constexpr uint32_t kGetOliviaCostumeNo = 0x001FC740u;
        if (runtime.hasFunction(kGetOliviaCostumeNo))
        {
            static GuestFunction s_origOliviaCostume = runtime.lookupFunction(kGetOliviaCostumeNo);
            FunctionHooks::instance().replace(
                kGetOliviaCostumeNo,
                "cCoreSave_GetOliviaCostumeNo_cheat",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    if (s_origOliviaCostume)
                        s_origOliviaCostume(rdram, ctx, rt);
                    int olivia = CheatsEngine::instance().getCheatInt("olivia_costume");
                    if (olivia != 0) {
                        SET_GPR_S32(ctx, 2, olivia);
                    }
                    if (ctx && ctx->pc == kGetOliviaCostumeNo) {
                        ctx->pc = GPR_U32(ctx, 31);
                    }
                },
                ReplacementStatus::Native,
                "Olivia Costume modifier hook");
        }

        constexpr uint32_t kMeasureText = 0x002B0700u;
        if (runtime.hasFunction(kMeasureText))
        {
            FunctionHooks::instance().replace(
                kMeasureText,
                "cMessDrawFont_measureText_guard",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                    const uint32_t strPtr = GPR_U32(ctx, 5);
                    if (strPtr == 0u || (strPtr < 0x02000000u && READ16(strPtr) == 0u)) {
                        const uint32_t outWidthPtr = GPR_U32(ctx, 7);
                        const uint32_t outHeightPtr = GPR_U32(ctx, 8);
                        if (outWidthPtr != 0u && outWidthPtr < 0x02000000u) {
                            WRITE32(outWidthPtr, 0u);
                        }
                        if (outHeightPtr != 0u && outHeightPtr < 0x02000000u) {
                            WRITE32(outHeightPtr, 0u);
                        }
                        SET_GPR_S32(ctx, 2, 0);
                        if (ctx) ctx->pc = GPR_U32(ctx, 31);
                        return;
                    }
                    GuestFunction orig = FunctionHooks::instance().original(kMeasureText);
                    if (orig) {
                        orig(rdram, ctx, runtime);
                    }
                },
                ReplacementStatus::Native,
                "Save menu empty string freeze guard (Kamite Oct 27)");
        }

        // Phase 2/3 Quality + Heavy-Scene FPS Hooks (DTX_Destroy and cDvd_CheckWait removed:
        // DTX_Destroy conflicts with active IOP audio IRX teardown after the Clover intro).
        // 1. Cloth::AddWind (0x002AE218): guards against null/dangling/corrupted Cloth* infinite loop (0 FPS freeze).
        constexpr uint32_t kClothAddWind = 0x002AE218u;
        if (runtime.hasFunction(kClothAddWind))
        {
            static GuestFunction s_origClothAddWind = runtime.lookupFunction(kClothAddWind);
            FunctionHooks::instance().replace(
                kClothAddWind,
                "Cloth_AddWind_safe_guard",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    const uint32_t cloth = ctx ? GPR_U32(ctx, 4) : 0u;
                    constexpr uint32_t kRamMin = 0x00100000u;
                    bool ok = rdram && cloth >= kRamMin && cloth <= PS2_RAM_SIZE - 20u && (cloth & 3u) == 0u;
                    if (ok)
                    {
                        int32_t w = 0, h = 0;
                        uint32_t verts = 0u;
                        std::memcpy(&w, rdram + cloth, 4);
                        std::memcpy(&h, rdram + cloth + 4u, 4);
                        std::memcpy(&verts, rdram + cloth + 16u, 4);
                        const bool dimsOk = (w >= 0 && h >= 0 && w <= 128 && h <= 128);
                        const uint64_t need = dimsOk
                            ? (static_cast<uint64_t>(w) + 1ull) * (static_cast<uint64_t>(h) + 1ull) * 80ull
                            : UINT64_MAX;
                        ok = dimsOk && verts >= kRamMin && verts < PS2_RAM_SIZE && (verts & 3u) == 0u &&
                             need <= static_cast<uint64_t>(PS2_RAM_SIZE - verts);
                    }
                    if (!ok)
                    {
                        if (godhand::deepprof::active())
                            godhand::deepprof::recordAnomaly(godhand::deepprof::kSevWarn, godhand::deepprof::kAnomBadClothPtr,
                                                             cloth, 1u, "Cloth_AddWind blocked corrupted/null pointer");
                        if (ctx)
                            ctx->pc = GPR_U32(ctx, 31);
                        return;
                    }
                    if (s_origClothAddWind)
                        s_origClothAddWind(rdram, ctx, rt);
                },
                ReplacementStatus::Native,
                "Guards Cloth::AddWind against null/corrupted Cloth* infinite loop");
        }

        // 2. Character Detail / No-LOD (cModel_Tag_set_scr 0x0014AAB8 & cModel_Tag_set_rate 0x0014AC90):
        //    keeps full-detail meshes for models with near LODs while leaving far-only models intact.
        constexpr uint32_t kModelTagSetScr = 0x0014AAB8u;
        if (runtime.hasFunction(kModelTagSetScr))
        {
            static GuestFunction s_origTagSetScr = runtime.lookupFunction(kModelTagSetScr);
            FunctionHooks::instance().replace(
                kModelTagSetScr,
                "cModel_Tag_set_scr_no_lod",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    applyNoLodGuard(rdram, ctx);
                    if (s_origTagSetScr)
                        s_origTagSetScr(rdram, ctx, rt);
                },
                ReplacementStatus::Native,
                "Character Detail No-LOD guard (keeps near meshes sharp)");
        }

        constexpr uint32_t kModelTagSetRate = 0x0014AC90u;
        if (runtime.hasFunction(kModelTagSetRate))
        {
            static GuestFunction s_origTagSetRate = runtime.lookupFunction(kModelTagSetRate);
            FunctionHooks::instance().replace(
                kModelTagSetRate,
                "cModel_Tag_set_rate_no_lod",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    applyNoLodGuard(rdram, ctx);
                    if (s_origTagSetRate)
                        s_origTagSetRate(rdram, ctx, rt);
                },
                ReplacementStatus::Native,
                "Character Detail No-LOD guard (keeps near meshes sharp)");
        }

        // 5. esp07 Radial Zoom-Blur Deduplication (func_002E9D48):
        //    allows at most 1 esp07 per frame so Demon Spawn EST[58] doesn't stack 4 full-screen blurs
        //    (eliminates whiteout overexposure and cuts 0x0E00<->0x3C00 render-pass switches by up to 4x).
        constexpr uint32_t kEsp07Draw = 0x002E9D48u;
        if (runtime.hasFunction(kEsp07Draw))
        {
            static GuestFunction s_origEsp07Draw = runtime.lookupFunction(kEsp07Draw);
            FunctionHooks::instance().replace(
                kEsp07Draw,
                "func_002E9D48_esp07_dedup",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    const uint64_t frame = g_esp07FrameSeq.load(std::memory_order_relaxed);
                    if (frame == g_esp07LastFrame)
                    {
                        if (godhand::deepprof::active())
                            godhand::deepprof::recordEspFilterFrame(1u, 0u);
                        if (ctx)
                            ctx->pc = GPR_U32(ctx, 31);
                        return;
                    }
                    g_esp07LastFrame = frame;
                    if (s_origEsp07Draw)
                        s_origEsp07Draw(rdram, ctx, rt);
                },
                ReplacementStatus::Native,
                "Deduplicates overlapping esp07 radial zoom-blurs per frame");
        }

        // 6. Smoke, Dust & Heat-Haze ESP Filter (TransEsp 0x002FB310):
        //    temporarily masks filtered slots in 0x0071B7C0 without touching vtables or generated code.
        constexpr uint32_t kTransEsp = 0x002FB310u;
        if (runtime.hasFunction(kTransEsp))
        {
            static GuestFunction s_origTransEsp = runtime.lookupFunction(kTransEsp);
            FunctionHooks::instance().replace(
                kTransEsp,
                "TransEsp_smoke_filter",
                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    const int mode = g_smokeFilterMode.load(std::memory_order_relaxed);
                    if (mode <= 0 || !rdram)
                    {
                        if (s_origTransEsp)
                            s_origTransEsp(rdram, ctx, rt);
                        return;
                    }
                    constexpr uint32_t kActiveMaskAddr = 0x0071B7C0u;
                    constexpr uint32_t kSkipMask1Addr = 0x0071B840u;
                    constexpr uint32_t kSkipMask2Addr = 0x0071B8C0u;
                    uint32_t savedMask[32]{};
                    uint32_t workMask[32]{};
                    uint32_t skip1[32]{};
                    uint32_t skip2[32]{};
                    std::memcpy(savedMask, rdram + kActiveMaskAddr, sizeof(savedMask));
                    std::memcpy(workMask, savedMask, sizeof(workMask));
                    std::memcpy(skip1, rdram + kSkipMask1Addr, sizeof(skip1));
                    std::memcpy(skip2, rdram + kSkipMask2Addr, sizeof(skip2));
                    uint32_t particleCount = 0u;
                    bool modified = false;
                    for (uint32_t wordIdx = 0u; wordIdx < 32u; ++wordIdx)
                    {
                        uint32_t bits = savedMask[wordIdx] & ~(skip1[wordIdx] | skip2[wordIdx]);
                        while (bits != 0u)
                        {
                            const uint32_t lz = static_cast<uint32_t>(__builtin_clz(bits));
                            const uint32_t bit = 0x80000000u >> lz;
                            bits &= ~bit;
                            const uint32_t slot = wordIdx * 32u + lz;
                            if (shouldSkipEspSlot(mode, rdram, slot, particleCount))
                            {
                                workMask[wordIdx] &= ~bit;
                                modified = true;
                                if (godhand::deepprof::active())
                                    godhand::deepprof::recordEspFilterFrame(0u, 1u);
                            }
                        }
                    }
                    if (modified)
                        std::memcpy(rdram + kActiveMaskAddr, workMask, sizeof(workMask));
                    if (s_origTransEsp)
                        s_origTransEsp(rdram, ctx, rt);
                    if (modified)
                        std::memcpy(rdram + kActiveMaskAddr, savedMask, sizeof(savedMask));
                },
                ReplacementStatus::Native,
                "Smoke, dust & esp18 distortion filter via active bitmask");
        }

        // Replace tight sceGsSyncPath busy-spin (0x003950F8) with blocking asyncvif::sync()
        // so EE sleeps cleanly while VU1 finishes instead of burning big-core power polling MMIO.
        // Never returns early while any DMA/VIF1/VU0/GIF busy bit remains asserted.
        constexpr uint32_t kSceGsSyncPath = 0x003950F8u;
        if (runtime.hasFunction(kSceGsSyncPath))
        {
            FunctionHooks::instance().replace(
                kSceGsSyncPath,
                "sceGsSyncPath_wait",
                [](uint8_t */*rdram*/, R5900Context *ctx, PS2Runtime *rt) {
                    if (rt)
                    {
                        PS2Memory &mem = rt->memory();
                        ps2x::asyncvif::sync(mem);
                        // Verify all 5 hardware busy bits polled by original MIPS loop:
                        // D1_CHCR(0x100), D2_CHCR(0x100), VIF1_STAT(0x3), vu0_vpu_stat(0x100), GIF_STAT(0xC00)
                        for (uint32_t iter = 0u; iter < 4096u; ++iter)
                        {
                            const bool busy =
                                ((mem.readIORegister(0x10009000u) & 0x100u) != 0u) ||
                                ((mem.readIORegister(0x1000A000u) & 0x100u) != 0u) ||
                                ((mem.readIORegister(0x10003C00u) & 0x3u) != 0u) ||
                                (ctx && (ctx->vu0_vpu_stat & 0x100u) != 0u) ||
                                ((mem.readIORegister(0x10003020u) & 0xC00u) != 0u);
                            if (!busy)
                                break;
                            if (rt->eeCheckpointDue())
                            {
                                if (ctx)
                                    ctx->pc = 0x003950F8u;
                                return;
                            }
                            if (iter > 4u)
                                std::this_thread::yield();
                        }
                    }
                    if (ctx)
                    {
                        ctx->r[2] = _mm_setzero_si128();
                        ctx->pc = GPR_U32(ctx, 31);
                    }
                },
                ReplacementStatus::Native,
                "Replaces sceGsSyncPath busy-spin loop with blocking asyncvif::sync wait");
        }

        AzelCharacterManager::instance().attachHooks(runtime);
    }
}
