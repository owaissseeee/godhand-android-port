#include "kamite/audio/spu2.h"

#include "runtime/ps2_save_state.h"

#include <cstring>
#include <mutex>
#include <string>
#include <cstdlib>
#include <cstdio>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <numbers>

extern "C" void godhand_deep_prof_log_note(const char *line);

namespace kamite::audio
{
    namespace
    {
        std::atomic<float> g_voiceGain{1.0f};
        std::atomic<float> g_voicesGain{1.0f};
        std::atomic<bool> g_reverbDisabled{[] { const char *v = std::getenv("PS2X_SPU2_REVERB"); return v && *v == '0'; }()};
        std::atomic<VoiceOwnerLookup> g_ownerLookup{nullptr};
        // The sound driver's bank of Gene's voice (cSnd slot 3 = pl00, cSnd_LoadStartupBanks 0x2CA798; the lab, Dec 14:
        // his ids 200-267 reach the driver as kind 1, bank 3, the tone as the program)
        constexpr int32_t kGeneVoiceBank = 3;
        enum Bus : uint8_t
        {
            kEffectsBus = 0u,
            kVoicesBus = 1u,
        };
    }

    void setVoiceGain(float gain) { g_voiceGain.store(std::clamp(gain, 0.0f, 1.0f), std::memory_order_relaxed); }
    void setVoicesGain(float gain) { g_voicesGain.store(std::clamp(gain, 0.0f, 1.0f), std::memory_order_relaxed); }
    void setVoiceOwnerLookup(VoiceOwnerLookup lookup) { g_ownerLookup.store(lookup, std::memory_order_relaxed); }

    namespace
    {
        // bindPortLine's lines waiting for their call's key-on, by handle (oldest first; a call the game refused or never
        // keyed on drops out after kBoundMax newer ones)
        constexpr size_t kBoundMax = 32u;
        std::mutex g_portMutex;
        std::vector<std::pair<uint32_t, PortLine>> g_bound;
        std::atomic<bool> g_anyBound{false}; // keyOn's fast path: no lock until the port binds a line
        std::atomic<PortLineResolver> g_portResolver{nullptr};
        constexpr uint32_t kPortFade = 96u; // a cut line's fade: 2 ms
    }

    void bindPortLine(uint32_t handle, PortLine line)
    {
        if (handle == 0u)
            return;
        std::lock_guard<std::mutex> lock(g_portMutex);
        std::erase_if(g_bound, [&](const auto &bound) { return bound.first == handle; });
        if (g_bound.size() >= kBoundMax)
            g_bound.erase(g_bound.begin());
        g_bound.emplace_back(handle, std::move(line));
        g_anyBound.store(true, std::memory_order_release);
    }

    void setPortLineResolver(PortLineResolver resolver) { g_portResolver.store(resolver, std::memory_order_relaxed); }

    namespace
    {
        std::atomic<bool> g_headroom{false}; // set by installSpu2 (GHR.ini [Runtime] is in the environment by then)
    }

    void setHeadroom(bool on) { g_headroom.store(on, std::memory_order_relaxed); }
    bool headroom() { return g_headroom.load(std::memory_order_relaxed); }

    namespace
    {
        constexpr uint32_t kCoreStride = 0x400u;
        constexpr uint32_t kSharedBase = 0x760u;
        constexpr uint32_t kVoiceParamsEnd = 0x180u;
        constexpr uint32_t kVoiceAddressBase = 0x1C0u;
        constexpr uint32_t kVoiceAddressStride = 0xCu;
        constexpr uint32_t kVoiceAddressEnd = kVoiceAddressBase + Spu2::kVoices * kVoiceAddressStride;
        constexpr uint32_t kKeyOn0 = 0x1A0u;
        constexpr uint32_t kKeyOn1 = 0x1A2u;
        constexpr uint32_t kKeyOff0 = 0x1A4u;
        constexpr uint32_t kKeyOff1 = 0x1A6u;
        constexpr uint32_t kTransferAddressHigh = 0x1A8u;
        constexpr uint32_t kTransferAddressLow = 0x1AAu;
        constexpr uint32_t kTransferData = 0x1ACu;
        constexpr uint32_t kAutoDma = 0x1B0u;
        constexpr uint32_t kEndFlags0 = 0x340u;
        constexpr uint32_t kEndFlags1 = 0x342u;
        constexpr uint32_t kStatus = 0x344u;

        constexpr uint32_t kParamPitch = 2u;
        constexpr uint32_t kParamAdsr1 = 3u;
        constexpr uint32_t kParamAdsr2 = 4u;
        constexpr uint32_t kParamEnvelope = 5u;

        constexpr uint32_t kAddressMask = 0xFFFFFu;
        constexpr uint8_t kLoopEnd = 0x1u;
        constexpr uint8_t kLoopRepeat = 0x2u;
        constexpr uint8_t kLoopStart = 0x4u;
        constexpr uint32_t kSamplesPerBlock = 28u;
        constexpr int32_t kPitchStep = 4096;
        constexpr int32_t kMaxPitch = 0x3FFF;
        constexpr int64_t kEnvelopeMax = 0x7FFFFFFF;
        constexpr uint16_t kStatusDmaReady = 0x80u;

        constexpr uint8_t kPhaseOff = 0u;
        constexpr uint8_t kPhaseAttack = 1u;
        constexpr uint8_t kPhaseDecay = 2u;
        constexpr uint8_t kPhaseSustain = 3u;
        constexpr uint8_t kPhaseSustainEnd = 4u;
        constexpr uint8_t kPhaseRelease = 5u;

        constexpr std::array<int32_t, 8> kInverseExpOffsets{0, 4, 6, 8, 9, 10, 11, 12};

        // PS2X_AUDIO_OFF=1: skip all SPU2 mixing (performance test; the game runs silent).
        bool audioDisabled()
        {
            static const bool disabled = [] { const char *v = std::getenv("PS2X_AUDIO_OFF"); return v && *v && *v != '0'; }();
            return disabled;
        }

        int64_t envelopeRate(int32_t index)
        {
            const int32_t shift = index >> 2;
            int64_t rate = (index & 3) + 4;
            if (shift < 0)
                rate >>= std::min(-shift, 62);
            else
                rate <<= std::min(shift, 40);
            return std::min<int64_t>(rate, 0x3FFFFFFF);
        }

        int32_t volume(uint16_t value)
        {
            if (value & 0x8000u)
                return 0;
            return static_cast<int16_t>(value << 1u);
        }

        int32_t scale(int32_t sample, int32_t gain)
        {
            return static_cast<int32_t>((static_cast<int64_t>(sample) * gain) >> 15);
        }

        int32_t saturate(int32_t sample)
        {
            return std::clamp(sample, -32768, 32767);
        }

        const std::array<std::array<int16_t, 4>, 256> &interpolationWeights()
        {
            static const auto weights = []
            {
                std::array<double, 512> kernel{};
                double total = 0.0;
                for (size_t index = 0u; index < kernel.size(); ++index)
                {
                    const double position = static_cast<double>(index) + 0.5;
                    const double window = 1.0 + (std::cos(std::numbers::pi * position / 511.5) - 1.0) * 0.5
                                              + (std::cos(std::numbers::pi * position / 255.75) - 1.0) * 0.08;
                    const double value = std::sin(std::numbers::pi * position / 500.0) * window / position;
                    kernel[511u - index] = value;
                    total += value;
                }
                const double normalization = 32640.0 * 128.0 / total;
                std::array<std::array<int16_t, 4>, 256> result{};
                for (size_t phase = 0u; phase < result.size(); ++phase)
                {
                    const std::array<size_t, 4> indices{255u - phase, 511u - phase, phase + 256u, phase};
                    double sum = 0.0;
                    for (const size_t index : indices)
                        sum += kernel[index] * normalization;
                    const double correction = (sum - 32640.0) / 4.0;
                    for (size_t tap = 0u; tap < indices.size(); ++tap)
                        result[phase][tap] = static_cast<int16_t>(std::lround(kernel[indices[tap]] * normalization - correction));
                }
                return result;
            }();
            return weights;
        }
    }

    Spu2::Spu2()
        : m_ram(kRamHalfwords)
    {
        reset();
    }

    namespace
    {
        uint32_t g_statKeyOn = 0u;
        uint32_t g_statAdma = 0u;
        uint32_t g_statNonZero = 0u;
        uint32_t g_statVoiceNonZero = 0u;
        uint32_t g_statReverbNonZero = 0u;
        // Samples per core for which the streamed (ADMA) block was late and the last sample was held.
        uint32_t g_admaLateRun[2] = {};

        // When an ADMA block's data is read from IOP RAM (docs/PROGRESS.md §94). The sound driver (the CRI library)
        // refills the buffer right behind the hardware, so the moment matters: the SPU2 has a two-half input buffer and
        // the DMA moves each block in when the previous one starts playing, one block (256 samples) ahead.
        // PS2X_ADMA_COPY: ahead (default, as the hardware), all (the whole transfer when it starts: the second block came
        // two blocks early), 0 (when it starts playing: one block late). Read early or late, the decoder's write and
        // the read could fall into a phase where the right half of each block mixed old and new samples (a hiss on the
        // right channel), or the right channel came from another moment (FMV speech heard on the right, then left).
        enum class AdmaRead
        {
            Late,
            All,
            Ahead
        };

        AdmaRead admaReadMode()
        {
            static const AdmaRead mode = []
            {
                const char *v = std::getenv("PS2X_ADMA_COPY");
                if (v && *v == '0')
                    return AdmaRead::Late;
                if (v && (std::strcmp(v, "all") == 0 || std::strcmp(v, "1") == 0))
                    return AdmaRead::All;
                return AdmaRead::Ahead;
            }();
            return mode;
        }

    }

    void Spu2::reset()
    {
        m_regs.fill(0u);
        std::fill(m_ram.begin(), m_ram.end(), uint16_t{0});
        for (auto &core : m_voices)
            core.fill(Voice{});
        m_bus = {};
        m_port = {};
        m_tails.clear();
        m_endx.fill(0u);
        m_transferAddress.fill(0u);
        m_adma = {};
        m_limiter = {};
        m_cycle = 0u;
        for (auto &core : m_decoders)
            core.fill(Decoder{});
        m_interpolation = {};
        m_audioFrames = 0u;
    }

    uint16_t Spu2::read16(uint32_t physicalAddress, uint64_t cycle)
    {
        advanceTo(cycle);
        const uint32_t offset = (physicalAddress - kBase) & 0x7FEu;
        if (offset >= kSharedBase)
            return reg(offset);
        const uint32_t core = offset / kCoreStride;
        const uint32_t local = offset % kCoreStride;
        if (local < kVoiceParamsEnd)
        {
            const uint32_t voice = local >> 4u;
            if (((local & 0xFu) >> 1u) == kParamEnvelope && voice < kVoices)
                return static_cast<uint16_t>(std::max(m_voices[core][voice].envelope, 0) >> 16);
            return reg(offset);
        }
        if (local >= kVoiceAddressBase && local < kVoiceAddressEnd)
        {
            const Voice &voice = m_voices[core][(local - kVoiceAddressBase) / kVoiceAddressStride];
            switch (((local - kVoiceAddressBase) % kVoiceAddressStride) >> 1u)
            {
            case 0:
                return static_cast<uint16_t>(voice.startA >> 16);
            case 1:
                return static_cast<uint16_t>(voice.startA);
            case 2:
                return static_cast<uint16_t>(voice.loopStartA >> 16);
            case 3:
                return static_cast<uint16_t>(voice.loopStartA);
            case 4:
                return static_cast<uint16_t>(voice.nextA >> 16);
            default:
                return static_cast<uint16_t>(voice.nextA);
            }
        }
        switch (local)
        {
        case kTransferAddressHigh:
            return static_cast<uint16_t>(m_transferAddress[core] >> 16);
        case kTransferAddressLow:
            return static_cast<uint16_t>(m_transferAddress[core]);
        case kEndFlags0:
            return static_cast<uint16_t>(m_endx[core]);
        case kEndFlags1:
            return static_cast<uint16_t>(m_endx[core] >> 16);
        default:
            return reg(offset);
        }
    }

    void Spu2::write16(uint32_t physicalAddress, uint16_t value, uint64_t cycle)
    {
        advanceTo(cycle);
        const uint32_t offset = (physicalAddress - kBase) & 0x7FEu;
        // PS2X_SPU2_DMA_LOG's ADMAS line: IopMemory::writeSpu2 (it knows the IOP pc / ra).
        reg(offset) = value;
        if (offset >= kSharedBase)
        {
            for (uint32_t sharedCore = 0u; sharedCore < kCores; ++sharedCore)
            {
                const uint32_t shared = kSharedBase + sharedCore * 0x28u;
                if (offset == shared || offset == shared + 2u)
                    reg(offset + 0x10u) = static_cast<uint16_t>(volume(value));
            }
            return;
        }
        const uint32_t core = offset / kCoreStride;
        const uint32_t local = offset % kCoreStride;
        if (local < kVoiceParamsEnd)
        {
            const uint32_t voice = local >> 4u;
            if ((local & 0xFu) <= 2u && voice < kVoices)
                reg(offset + 0xCu) = static_cast<uint16_t>(volume(value));
            if (((local & 0xFu) >> 1u) == kParamEnvelope && voice < kVoices)
                m_voices[core][voice].envelope = static_cast<int32_t>((static_cast<uint32_t>(value) << 16) | value) & 0x7FFFFFFF;
            return;
        }
        if (local >= kVoiceAddressBase && local < kVoiceAddressEnd)
        {
            Voice &voice = m_voices[core][(local - kVoiceAddressBase) / kVoiceAddressStride];
            const uint32_t high = (static_cast<uint32_t>(value) & 0xFu) << 16;
            switch (((local - kVoiceAddressBase) % kVoiceAddressStride) >> 1u)
            {
            case 0:
                voice.startA = high | (voice.startA & 0xFFF8u);
                break;
            case 1:
                voice.startA = (voice.startA & 0xF0000u) | (value & 0xFFF8u);
                break;
            case 2:
                voice.loopStartA = high | (voice.loopStartA & 0xFFF8u);
                voice.manualLoop = true;
                break;
            case 3:
                voice.loopStartA = (voice.loopStartA & 0xF0000u) | (value & 0xFFF8u);
                voice.manualLoop = true;
                break;
            case 4:
                voice.nextA = high | (voice.nextA & 0xFFFFu);
                voice.sampleIndex = kSamplesPerBlock;
                break;
            default:
                voice.nextA = (voice.nextA & 0xF0000u) | value;
                voice.sampleIndex = kSamplesPerBlock;
                break;
            }
            return;
        }
        switch (local)
        {
        case kKeyOn0:
        case kKeyOn1:
        {
            const uint32_t first = local == kKeyOn0 ? 0u : 16u;
            for (uint32_t bit = 0; bit < 16u && first + bit < kVoices; ++bit)
                if ((value >> bit) & 1u)
                    keyOn(core, first + bit);
            break;
        }
        case kKeyOff0:
        case kKeyOff1:
        {
            const uint32_t first = local == kKeyOff0 ? 0u : 16u;
            for (uint32_t bit = 0; bit < 16u && first + bit < kVoices; ++bit)
                if ((value >> bit) & 1u)
                    keyOff(core, first + bit);
            break;
        }
        case kTransferAddressHigh:
            m_transferAddress[core] = ((static_cast<uint32_t>(value) & 0xFu) << 16) | (m_transferAddress[core] & 0xFFFFu);
            break;
        case kTransferAddressLow:
            m_transferAddress[core] = (m_transferAddress[core] & 0xF0000u) | value;
            break;
        case kTransferData:
            m_ram[m_transferAddress[core]] = value;
            m_transferAddress[core] = (m_transferAddress[core] + 1u) & kAddressMask;
            break;
        case kEndFlags0:
            m_endx[core] &= 0xFF0000u;
            break;
        case kEndFlags1:
            m_endx[core] &= 0xFFFFu;
            break;
        default:
            break;
        }
    }

    bool Spu2::autoDma(uint32_t core) const
    {
        return (reg(core * kCoreStride + kAutoDma) & (core + 1u)) != 0u;
    }

    void Spu2::dmaStarted(uint32_t core)
    {
        reg(core * kCoreStride + kStatus) |= kStatusDmaReady;
    }

    static std::atomic<uint32_t> s_diagAdmaStarted[2]{};
    static std::atomic<uint32_t> s_diagAdmaAddr[2]{};
    static std::atomic<uint64_t> s_diagAdmaPos[2]{};
    static std::atomic<uint64_t> s_diagAdmaBytes[2]{};
    static std::atomic<uint64_t> s_diagCycle{0u};

    void Spu2::admaStart(uint32_t core, uint32_t address, size_t bytes, uint64_t cycle)
    {
        advanceTo(cycle);
        Adma &adma = m_adma[core & 1u];
        ++g_statAdma;
        s_diagAdmaStarted[core & 1u].store(1u, std::memory_order_relaxed);
        s_diagAdmaAddr[core & 1u].store(address, std::memory_order_relaxed);
        s_diagAdmaPos[core & 1u].store(0u, std::memory_order_relaxed);
        s_diagAdmaBytes[core & 1u].store(static_cast<uint64_t>(bytes & ~static_cast<size_t>(0x3FFu)), std::memory_order_relaxed);
        s_diagCycle.store(cycle, std::memory_order_relaxed);
        static uint32_t logLeft = []
        {
            const char *value = std::getenv("PS2X_SPU2_LOG");
            return value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 10)) : 0u;
        }();
        if (logLeft != 0u)
        {
            --logLeft;
            std::fprintf(stderr, "[spu2] ADMA core %u start %zu bytes (left in previous: %zu) cycle %llu\n", core & 1u, bytes,
                         adma.bytes > adma.position ? adma.bytes - adma.position : 0u, static_cast<unsigned long long>(cycle));
        }
        adma.address = address;
        adma.started = true;
        adma.copied = false;
        adma.bytes = bytes & ~static_cast<size_t>(0x3FFu);
        adma.position = 0u;
        const AdmaRead mode = admaReadMode();
        if (mode == AdmaRead::All && adma.bytes != 0u)
        {
            std::vector<uint8_t> &buffer = m_admaCopies[core & 1u];
            const uint8_t *source = m_iopRam + address;
            buffer.assign(source, source + adma.bytes);
            adma.copied = true;
        }
        else if (mode == AdmaRead::Ahead && adma.bytes != 0u)
        {
            stageAdmaBlock(core & 1u, 0u); // the SPU2 has a free half: the first block moves now
        }
        // Keep playing the current block; the new transfer continues where it ends (no gap at buffer swaps).
    }

    std::array<int32_t, 2> Spu2::admaSample(uint32_t core)
    {
        Adma &adma = m_adma[core];
        if (adma.index >= 256u)
        {
            if (!adma.started || adma.position + 0x400u > adma.bytes)
            {
                // The next block is late (in the FMVs, by about one sample every 5120: the CRI feed and this clock
                // drift apart slightly). A zero here was a click in the middle of the sound (-2208, 0, -2255); the
                // hardware keeps playing what is in its buffer, so hold the last sample of the previous block instead
                // (docs/PROGRESS.md §92). PS2X_ADMA_HOLD=0 goes back to silence.
                static const bool hold = [] { const char *v = std::getenv("PS2X_ADMA_HOLD"); return !(v && *v == '0'); }();
                if (autoDma(core))
                {
                    ++g_admaLateRun[core & 1u];
                    static uint32_t s_stallLogsLeft = 16u;
                    if (g_admaLateRun[core & 1u] == 9600u && s_stallLogsLeft != 0u)
                    {
                        --s_stallLogsLeft;
                        char nbuf[224];
                        std::snprintf(nbuf, sizeof(nbuf),
                                      "[spu2-adma] core %u stalled >=200 ms without new transfer (started=%d adr=%06x pos=%zu/%zu) at t=%.3f s",
                                      core, adma.started ? 1 : 0, adma.address, adma.position, adma.bytes,
                                      static_cast<double>(m_cycle) / (768.0 * 48000.0));
                        std::fprintf(stderr, "%s\n", nbuf);
                        godhand_deep_prof_log_note(nbuf);
                    }
                }
                if (hold && adma.started)
                    return {adma.left[255], adma.right[255]};
                return {0, 0};
            }
            // 2026-10-19 (user: music "cut out or crackled" in stage 3, no host-side gap): log streamed
            // blocks that came 1 ms or more late; until then the last sample was held, heard as a cut-out or click.
            if (const uint32_t late = g_admaLateRun[core & 1u]; late != 0u)
            {
                g_admaLateRun[core & 1u] = 0u;
                static uint32_t logsLeft = 40u;
                if (late >= 48u && logsLeft != 0u)
                {
                    --logsLeft;
                    std::fprintf(stderr, "[spu2-adma] core %u stream block %u samples (%.1f ms) late at t=%.3f s; last sample held\n",
                                 core, late, static_cast<double>(late) / 48.0, static_cast<double>(m_cycle) / (768.0 * 48000.0));
                }
            }
            const uint8_t *block = admaSource(core) + adma.position;
            if (const uint8_t *staged = stagedAdmaBlock(core, adma.position))
                block = staged;
            std::memcpy(adma.left.data(), block, 0x200u);
            std::memcpy(adma.right.data(), block + 0x200u, 0x200u);
            reportAdmaBlock(core & 1u, adma.left.data(), adma.right.data());
            // PS2X_ADMA_DUMP=<file>: every ADMA block as it is played, s16le stereo per core (core in the low bit of
            // a 4-byte header per block: 'A', core, 0, 0, then 256 left/right sample pairs).
            static std::FILE *admaDump = []() -> std::FILE *
            {
                const char *path = std::getenv("PS2X_ADMA_DUMP");
                return path && *path ? std::fopen(path, "wb") : nullptr;
            }();
            if (admaDump)
            {
                const uint8_t header[4] = {'A', static_cast<uint8_t>(core), 0u, 0u};
                std::fwrite(header, 1u, sizeof(header), admaDump);
                for (uint32_t i = 0; i < 256u; ++i)
                {
                    const int16_t pair[2] = {adma.left[i], adma.right[i]};
                    std::fwrite(pair, sizeof(int16_t), 2u, admaDump);
                }
            }
            adma.position += 0x400u;
            adma.index = 0u;
            s_diagAdmaPos[core & 1u].store(static_cast<uint64_t>(adma.position), std::memory_order_relaxed);
            s_diagAdmaBytes[core & 1u].store(static_cast<uint64_t>(adma.bytes), std::memory_order_relaxed);
            s_diagCycle.store(m_cycle, std::memory_order_relaxed);
            // This block starts playing and frees the other half of the SPU2's ADMA buffer: the hardware DMA moves the
            // next block of the transfer into it now, one block (256 samples) ahead of playing it.
            if (admaReadMode() == AdmaRead::Ahead && adma.position + 0x400u <= adma.bytes)
                stageAdmaBlock(core, adma.position);
        }
        const uint32_t i = adma.index++;
        return {adma.left[i], adma.right[i]};
    }

    void Spu2::dmaWrite(uint32_t core, const uint8_t *source, size_t bytes, uint64_t cycle)
    {
        advanceTo(cycle);
        uint32_t address = m_transferAddress[core];
        for (size_t i = 0; i + 2u <= bytes; i += 2u)
        {
            m_ram[address] = static_cast<uint16_t>(source[i] | (source[i + 1u] << 8));
            address = (address + 1u) & kAddressMask;
        }
        m_transferAddress[core] = address;
    }

    void Spu2::dmaRead(uint32_t core, uint8_t *destination, size_t bytes, uint64_t cycle)
    {
        advanceTo(cycle);
        uint32_t address = m_transferAddress[core];
        for (size_t i = 0; i + 2u <= bytes; i += 2u)
        {
            destination[i] = static_cast<uint8_t>(m_ram[address]);
            destination[i + 1u] = static_cast<uint8_t>(m_ram[address] >> 8);
            address = (address + 1u) & kAddressMask;
        }
        m_transferAddress[core] = address;
    }

    void Spu2::advanceTo(uint64_t cycle)
    {
        if (cycle <= m_cycle)
            return;
        const uint64_t samples = (cycle - m_cycle) / kCyclesPerSample;
        if (samples == 0u)
            return;
        m_cycle += samples * kCyclesPerSample;
        if (audioDisabled())
        {
            // No mixing: only drain the ADMA stream at the real rate so the sound driver keeps refilling it.
            for (uint64_t sample = 0; sample < samples; ++sample)
            {
                admaSample(0u);
                admaSample(1u);
            }
            return;
        }
        static const bool statusLog = [] { const char *v = std::getenv("PS2X_SPU2_LOG"); return v && *v && *v != '0'; }();
        const bool headroomOn = g_headroom.load(std::memory_order_relaxed);
        for (uint64_t sample = 0; sample < samples; ++sample)
        {
            // Every 5 s of SPU2 time (a plain sample counter: the old test on m_cycle, already advanced past the whole
            // batch, could skip a window and fold two into the next, showing ADMA at twice its real rate).
            static uint32_t logSamples = 0u;
            if (statusLog && ++logSamples >= 48000u * 5u && (logSamples = 0u, true))
            {
                for (uint32_t core = 0u; core < kCores; ++core)
                {
                    const uint32_t base = core * kCoreStride;
                    const uint32_t shared = kSharedBase + core * 0x28u;
                    std::fprintf(stderr, "[spu2] core%u MMIX=%04x ATTR=%04x MVOL=%04x/%04x AVOL=%04x/%04x BVOL=%04x/%04x ADMA=%u\n",
                                 core, reg(base + 0x198u), reg(base + 0x19Au), reg(shared), reg(shared + 2u), reg(shared + 8u),
                                 reg(shared + 10u), reg(shared + 12u), reg(shared + 14u), autoDma(core) ? 1u : 0u);
                }
                const size_t ramNonZero =
                    static_cast<size_t>(std::count_if(m_ram.begin(), m_ram.end(), [](uint16_t v) { return v != 0u; }));
                std::fprintf(stderr, "[spu2] last 5 s: keyon=%u adma=%u voiceSamples!=0: %u output!=0: %u reverb!=0: %u | SPU2 RAM non-zero halfwords: %zu\n",
                             g_statKeyOn, g_statAdma, g_statVoiceNonZero, g_statNonZero, g_statReverbNonZero, ramNonZero);
                g_statKeyOn = g_statAdma = g_statNonZero = g_statVoiceNonZero = g_statReverbNonZero = 0u;
            }
            const auto core0 = mixCore(0u, {}, headroomOn);
            const auto output = mixCore(1u, core0, headroomOn);
            if (output[0] != 0 || output[1] != 0)
                ++g_statNonZero;
            reportSilentDrop(core0, output);
            const std::array<int16_t, 2> out = limit(output, headroomOn);
            m_audioBuffer[m_audioFrames * 2u] = out[0];
            m_audioBuffer[m_audioFrames * 2u + 1u] = out[1];
            if (++m_audioFrames == m_audioBuffer.size() / 2u)
                flushAudio();
        }
    }

    // 2026-10-18 diagnosis: the whole mix went exactly silent for 8-10 ms about every 0.4 s in stage 2 while
    // The game was loud around it. When the output drops to exact zero right after loud sound, log (rate-limited) what
    // the mixer saw: ATTR/MMIX per core, MVOL/AVOL/BVOL/EVOL as written, core 0's output and how many voices sound.
    void Spu2::reportSilentDrop(const std::array<int32_t, 2> &core0, const std::array<int32_t, 2> &output)
    {
        static uint64_t loudUntil = 0u; // sample index until which the recent output counts as loud
        static uint64_t nextLog = 0u;
        static uint32_t logsLeft = 12u;
        static uint64_t sampleIndex = 0u;
        ++sampleIndex;
        const int32_t peak = std::max(std::abs(output[0]), std::abs(output[1]));
        if (peak >= 1500)
        {
            loudUntil = sampleIndex + 96u; // within 2 ms of loud output
            return;
        }
        if (output[0] != 0 || output[1] != 0 || sampleIndex > loudUntil || logsLeft == 0u || sampleIndex < nextLog)
            return;
        --logsLeft;
        nextLog = sampleIndex + 48000u / 2u;
        loudUntil = 0u;
        uint32_t sounding[kCores] = {};
        for (uint32_t core = 0u; core < kCores; ++core)
            for (uint32_t voice = 0u; voice < kVoices; ++voice)
                if (m_voices[core][voice].phase != 0u && m_voices[core][voice].envelope > 0)
                    ++sounding[core];
        const uint32_t s0 = kSharedBase;
        const uint32_t s1 = kSharedBase + 0x28u;
        std::fprintf(stderr,
                     "[spu2-silence] output dropped to exact 0 after loud sound (t=%.3f s): ATTR %04x/%04x MMIX %04x/%04x "
                     "MVOL %04x,%04x/%04x,%04x EVOL %04x,%04x/%04x,%04x AVOL1 %04x,%04x BVOL1 %04x,%04x core0 out %d,%d voices %u/%u ADMA %u/%u\n",
                     static_cast<double>(m_cycle) / (768.0 * 48000.0), reg(0x19Au), reg(kCoreStride + 0x19Au), reg(0x198u),
                     reg(kCoreStride + 0x198u), reg(s0), reg(s0 + 2u), reg(s1), reg(s1 + 2u), reg(s0 + 4u), reg(s0 + 6u),
                     reg(s1 + 4u), reg(s1 + 6u), reg(s1 + 8u), reg(s1 + 10u), reg(s1 + 12u), reg(s1 + 14u), core0[0], core0[1],
                     sounding[0], sounding[1], autoDma(0u) ? 1u : 0u, autoDma(1u) ? 1u : 0u);
    }

    // 2026-10-19: the mix dropped to exact 0 after loud sound with only the core 1 stream (ADMA) playing and
    // no block late, so the stream itself delivered silence. Log what the stream gives: runs of all-zero blocks right
    // after loud ones (with their length; seconds = a track change), and non-zero blocks equal to one of the last 64
    // (a stale buffer played again, heard as a stutter or crackle). At most 60 lines.
    void Spu2::reportAdmaBlock(uint32_t core, const int16_t *left, const int16_t *right)
    {
        static uint32_t logsLeft = 60u;
        static uint32_t zeroRun[kCores] = {};
        static uint32_t zeroRunAll[kCores] = {};
        static uint32_t zeroAllLogsLeft = 16u;
        static bool loud[kCores] = {};
        static std::array<std::array<uint64_t, 64>, kCores> recent{};
        static uint32_t recentNext[kCores] = {};
        const double seconds = static_cast<double>(m_cycle) / (768.0 * 48000.0);
        int32_t peak = 0;
        uint64_t hash = 1469598103934665603ull;
        for (uint32_t i = 0; i < 256u; ++i)
        {
            peak = std::max({peak, std::abs(static_cast<int32_t>(left[i])), std::abs(static_cast<int32_t>(right[i]))});
            hash = (hash ^ static_cast<uint16_t>(left[i])) * 1099511628211ull;
            hash = (hash ^ static_cast<uint16_t>(right[i])) * 1099511628211ull;
        }
        if (peak == 0)
        {
            ++zeroRunAll[core];
            if (zeroRunAll[core] == 94u && zeroAllLogsLeft != 0u) // ~501 ms of consecutive zero blocks
            {
                --zeroAllLogsLeft;
                const Adma &a = m_adma[core & 1u];
                char nbuf[224];
                std::snprintf(nbuf, sizeof(nbuf),
                              "[spu2-adma] core %u sustained zero blocks >=%.1f ms (started=%d adr=%06x pos=%zu/%zu) at t=%.3f s",
                              core, static_cast<double>(zeroRunAll[core]) * 256.0 / 48.0,
                              a.started ? 1 : 0, a.address, a.position, a.bytes, seconds);
                std::fprintf(stderr, "%s\n", nbuf);
                godhand_deep_prof_log_note(nbuf);
            }
            if (loud[core])
                ++zeroRun[core];
            return;
        }
        if (zeroRunAll[core] >= 94u && zeroAllLogsLeft != 0u)
        {
            --zeroAllLogsLeft;
            char nbuf[224];
            std::snprintf(nbuf, sizeof(nbuf),
                          "[spu2-adma] core %u sustained zero blocks ended: %u blocks (%.1f ms) peak=%d at t=%.3f s",
                          core, zeroRunAll[core], static_cast<double>(zeroRunAll[core]) * 256.0 / 48.0, peak, seconds);
            std::fprintf(stderr, "%s\n", nbuf);
            godhand_deep_prof_log_note(nbuf);
        }
        zeroRunAll[core] = 0u;
        if (zeroRun[core] != 0u && logsLeft != 0u)
        {
            --logsLeft;
            std::fprintf(stderr, "[spu2-adma] core %u stream gave %u silent blocks (%.1f ms) after loud audio, ending at t=%.3f s\n", core,
                         zeroRun[core], static_cast<double>(zeroRun[core]) * 256.0 / 48.0, seconds);
        }
        zeroRun[core] = 0u;
        loud[core] = peak >= 1500;
        if (peak >= 64 && logsLeft != 0u &&
            std::find(recent[core].begin(), recent[core].end(), hash) != recent[core].end())
        {
            --logsLeft;
            std::fprintf(stderr, "[spu2-adma] core %u stream block repeats one of the last 64 (peak %d) at t=%.3f s\n", core, peak,
                         seconds);
        }
        recent[core][recentNext[core]++ & 63u] = hash;
    }

    void Spu2::flushAudio()
    {
        // PS2X_AUDIO_DUMP=<file>: raw PCM, s16le stereo 48 kHz, of everything the SPU2 outputs (offline analysis).
        static std::FILE *dump = []() -> std::FILE *
        {
            const char *path = std::getenv("PS2X_AUDIO_DUMP");
            return path && *path ? std::fopen(path, "wb") : nullptr;
        }();
        if (dump && m_audioFrames != 0u)
        {
            std::fwrite(m_audioBuffer.data(), sizeof(int16_t), m_audioFrames * 2u, dump);
            std::fflush(dump);
        }
        if (m_audioFrames != 0u && m_audioSink)
            m_audioSink(std::span<const int16_t>(m_audioBuffer.data(), m_audioFrames * 2u));
        m_audioFrames = 0u;
    }

    std::array<int32_t, 2> Spu2::mixCore(uint32_t core, const std::array<int32_t, 2> &external, bool headroom)
    {
        const uint32_t base = core * kCoreStride;
        const uint32_t leftMask = reg(base + 0x188u) | (static_cast<uint32_t>(reg(base + 0x18Au)) << 16u);
        const uint32_t leftWetMask = reg(base + 0x18Cu) | (static_cast<uint32_t>(reg(base + 0x18Eu)) << 16u);
        const uint32_t rightMask = reg(base + 0x190u) | (static_cast<uint32_t>(reg(base + 0x192u)) << 16u);
        const uint32_t rightWetMask = reg(base + 0x194u) | (static_cast<uint32_t>(reg(base + 0x196u)) << 16u);
        // per bus (Effects, Voices): the voices' dry and wet sums; at gain 1 both add up to the single sum, integer for integer
        std::array<std::array<int32_t, 2>, 2> dryBus{};
        std::array<std::array<int32_t, 2>, 2> wetBus{};
        for (uint32_t index = 0u; index < kVoices; ++index)
        {
            const int32_t sample = runVoice(core, index);
            if (sample == 0)
                continue;
            ++g_statVoiceNonZero;
            const uint32_t params = base + index * 0x10u;
            const int32_t left = scale(sample, volume(reg(params)));
            const int32_t right = scale(sample, volume(reg(params + 2u)));
            auto &dry = dryBus[m_bus[core][index]];
            auto &wet = wetBus[m_bus[core][index]];
            if (leftMask & (1u << index))
                dry[0] += left;
            if (rightMask & (1u << index))
                dry[1] += right;
            if (leftWetMask & (1u << index))
                wet[0] += left;
            if (rightWetMask & (1u << index))
                wet[1] += right;
        }
        // the port's lines whose voice ended first (runVoice), at the voice's last settings
        for (PortTail &tail : m_tails)
        {
            if (tail.core != core)
                continue;
            const int32_t sample = scale(portSample(tail.line, tail.pitch), tail.envelope >> 16);
            if (sample == 0)
                continue;
            const int32_t left = scale(sample, volume(tail.volumeLeft)), right = scale(sample, volume(tail.volumeRight));
            auto &dry = dryBus[tail.bus];
            auto &wet = wetBus[tail.bus];
            dry[0] += (tail.routes & 1u) ? left : 0;
            dry[1] += (tail.routes & 2u) ? right : 0;
            wet[0] += (tail.routes & 4u) ? left : 0;
            wet[1] += (tail.routes & 8u) ? right : 0;
        }
        if (!m_tails.empty())
            std::erase_if(m_tails, [&](const PortTail &tail) {
                return tail.core == core && (!tail.line.pcm || (tail.line.cut && tail.line.fade == 0u) ||
                                             tail.line.position >= static_cast<double>(tail.line.pcm->size()));
            });
        // The player's volumes (the port's in-game OPTIONS): [Sound] EffectsVolume on the sound effects, VoicesVolume on
        // Gene's voice (K, Dec 14).
        const std::array<float, 2> gains{g_voiceGain.load(std::memory_order_relaxed), g_voicesGain.load(std::memory_order_relaxed)};
        for (uint32_t bus = 0u; bus < 2u; ++bus)
            if (gains[bus] < 1.0f)
                for (uint32_t channel = 0u; channel < 2u; ++channel)
                {
                    dryBus[bus][channel] = static_cast<int32_t>(static_cast<float>(dryBus[bus][channel]) * gains[bus]);
                    wetBus[bus][channel] = static_cast<int32_t>(static_cast<float>(wetBus[bus][channel]) * gains[bus]);
                }
        std::array<int32_t, 2> output{dryBus[0][0] + dryBus[1][0], dryBus[0][1] + dryBus[1][1]};
        const std::array<int32_t, 2> voiceWet{wetBus[0][0] + wetBus[1][0], wetBus[0][1] + wetBus[1][1]};
        const uint16_t mixer = reg(base + 0x198u);
        const uint32_t shared = kSharedBase + core * 0x28u;
        // MMIX (PCSX2 REG_S_MMIX, psx-spx): 0x800/0x400 voice dry L/R, 0x200/0x100 voice wet, 0x80/0x40 sound data
        // input (ADMA) dry, 0x20/0x10 its wet, 0x08/0x04 external input dry (core 1: the output of core 0), 0x02/0x01
        // its wet. AVOL scales the external input, BVOL the ADMA input, EVOL the reverb output.
        const std::array<int32_t, 2> input = admaSample(core);
        std::array<int32_t, 2> dry{};
        std::array<int32_t, 2> wet{};
        for (uint32_t channel = 0u; channel < 2u; ++channel)
        {
            const int32_t adma = scale(input[channel], static_cast<int16_t>(reg(shared + 0x0Cu + channel * 2u)));
            const int32_t ext = scale(external[channel], static_cast<int16_t>(reg(shared + 8u + channel * 2u)));
            if (mixer & (0x800u >> channel))
                dry[channel] += headroom ? output[channel] : saturate(output[channel]);
            if (mixer & (0x80u >> channel))
                dry[channel] += adma;
            if (mixer & (0x08u >> channel))
                dry[channel] += ext;
            if (mixer & (0x200u >> channel))
                wet[channel] += saturate(voiceWet[channel]);
            if (mixer & (0x20u >> channel))
                wet[channel] += adma;
            if (mixer & (0x02u >> channel))
                wet[channel] += ext;
            wet[channel] = saturate(wet[channel]);
        }
        const bool reverbEnabled = !g_reverbDisabled.load(std::memory_order_relaxed);
        const std::array<int32_t, 2> reverb = reverbEnabled ? reverbFrame(core, wet) : std::array<int32_t, 2>{};
        if (reverb[0] != 0 || reverb[1] != 0)
            ++g_statReverbNonZero;
        for (uint32_t channel = 0u; channel < 2u; ++channel)
        {
            // Headroom: no clamp before MVOL (32-bit sums; the limiter takes the final mix). Exact: the PS2's clamps.
            const int32_t mixed = (headroom ? dry[channel] : saturate(dry[channel])) +
                                  scale(reverb[channel], static_cast<int16_t>(reg(shared + 4u + channel * 2u)));
            const int32_t master = volume(reg(shared + channel * 2u));
            output[channel] = scale(headroom ? mixed : saturate(mixed), master);
        }
        // ATTR bit 14 ("mute"). 2026-10-18: the whole mix went digitally silent for 8-10 ms about every 0.4 s
        // in stage 2 fights and the God Reel menu (logs/audio_out_last.pcm, the user's "sound cuts out"). Exact zero
        // under a reverb tail can only come from this final gate (or MVOL 0). PCSX2 ignores the bit (spu2sys.cpp
        // REG_C_ATTR: "thiscore.Mute = 0"), because drivers rewrite ATTR around their transfers. Ignored here too;
        // PS2X_SPU2_ATTR_MUTE=1 brings the gate back. The first times it would have muted are logged.
        if (!(reg(base + 0x19Au) & 0x4000u) && (output[0] != 0 || output[1] != 0))
        {
            static const bool honourMute = [] { const char *v = std::getenv("PS2X_SPU2_ATTR_MUTE"); return v && *v == '1'; }();
            static uint32_t logsLeft = 6u;
            static uint64_t nextLog = 0u; // in 48 kHz samples (768 IOP cycles each): at most one line per 0.25 s
            const uint64_t now = m_cycle / 768u;
            if (logsLeft != 0u && now >= nextLog)
            {
                --logsLeft;
                nextLog = now + 48000u / 4u;
                std::fprintf(stderr, "[spu2] core%u ATTR=%04x has the mute bit (14) clear while sounding: %s\n", core,
                             reg(base + 0x19Au), honourMute ? "muted (PS2X_SPU2_ATTR_MUTE=1)" : "ignored, as PCSX2 does");
            }
            if (honourMute)
                output = {};
        }
        return output;
    }

    // Reverb unit, following psx-spx "SPU Reverb Formula" / "Reverb Buffer Resampling" (the MIT-licensed
    // reimplementation in nathanialf/ico-pc port/audio/spu2.c served as the reference): the wet input is decimated to
    // 24 kHz with a 39-tap half-band FIR, every second frame one reverb step runs over the work area [ESA, EEA] in SPU2
    // RAM (same/different side reflections, four combs, two all-pass filters) and the output is interpolated back to
    // 48 kHz with the same filter. ATTR bit 7 enables the work-area writes. PS2X_SPU2_REVERB=0 disables it.
    std::array<int32_t, 2> Spu2::reverbFrame(uint32_t core, const std::array<int32_t, 2> &wet)
    {
        static constexpr std::array<int16_t, 39> kFir = {
            -1, 0, 2, 0, -10, 0, 35, 0, -103, 0, 266, 0, -616, 0, 1332, 0, -2960, 0, 10246, 16384,
            10246, 0, -2960, 0, 1332, 0, -616, 0, 266, 0, -103, 0, 35, 0, -10, 0, 2, 0, -1,
        };
        constexpr uint32_t kHistMask = 63u;
        Reverb &rv = m_reverb[core];
        const uint32_t pos = static_cast<uint32_t>(rv.frame++ & kHistMask);
        rv.in[0][pos] = static_cast<int16_t>(wet[0]);
        rv.in[1][pos] = static_cast<int16_t>(wet[1]);

        // Half-band filter: only the even taps and the centre are non-zero, and it is symmetric.
        auto firEven = [&](const std::array<int16_t, 64> &h) -> int32_t
        {
            int32_t acc = 0;
            for (uint32_t k = 0u; k < 19u; k += 2u)
                acc += kFir[k] * (static_cast<int32_t>(h[(pos - k) & kHistMask]) + h[(pos - 38u + k) & kHistMask]);
            return acc;
        };

        std::array<int32_t, 2> out{};
        if ((pos & 1u) == 0u)
        {
            // Even frame: the zero-stuffed output only meets the centre tap: (0x4000 * x) >> 14 = x.
            rv.out[0][pos] = 0;
            rv.out[1][pos] = 0;
            out[0] = rv.out[0][(pos - 19u) & kHistMask];
            out[1] = rv.out[1][(pos - 19u) & kHistMask];
            return out;
        }

        std::array<int32_t, 2> in{};
        for (uint32_t ch = 0u; ch < 2u; ++ch)
            in[ch] = saturate((firEven(rv.in[ch]) + 0x4000 * rv.in[ch][(pos - 19u) & kHistMask]) >> 15);

        const uint32_t base = core * kCoreStride;
        auto pair = [&](uint32_t offset) -> uint32_t
        { return ((static_cast<uint32_t>(reg(base + offset)) & 0xFu) << 16u) | reg(base + offset + 2u); };
        const uint32_t esa = pair(0x2E0u);
        const uint32_t end = ((static_cast<uint32_t>(reg(base + 0x33Cu)) & 0xFu) << 16u) | 0xFFFFu;
        std::array<int32_t, 2> step{};
        if (esa <= end)
        {
            const uint32_t size = end - esa + 1u;
            if (rv.current < esa || rv.current > end)
                rv.current = esa;
            const uint32_t rel = rv.current - esa;
            const bool write = (reg(base + 0x19Au) & 0x80u) != 0u;
            const uint32_t shared = kSharedBase + core * 0x28u;
            auto vol = [&](uint32_t offset) -> int32_t { return static_cast<int16_t>(reg(shared + offset)); };
            const int32_t vIIR = vol(0x14u), vC1 = vol(0x16u), vC2 = vol(0x18u), vC3 = vol(0x1Au), vC4 = vol(0x1Cu);
            const int32_t vWALL = vol(0x1Eu), vAPF1 = vol(0x20u), vAPF2 = vol(0x22u);
            const std::array<int32_t, 2> vIN = {vol(0x24u), vol(0x26u)};
            // Address registers (halfword units) of the 0x2E4 block, in order: APF1 size, APF2 size, SAME L/R dst,
            // COMB1 L/R, COMB2 L/R, SAME L/R src, DIFF L/R dst, COMB3 L/R, COMB4 L/R, DIFF L/R src, APF1 L/R dst,
            // APF2 L/R dst.
            auto areg = [&](uint32_t index) -> int64_t { return static_cast<int64_t>(pair(0x2E4u + 4u * index)); };
            auto addr = [&](int64_t offset) -> uint32_t
            {
                int64_t a = (static_cast<int64_t>(rel) + offset) % static_cast<int64_t>(size);
                if (a < 0)
                    a += size;
                return (esa + static_cast<uint32_t>(a)) & kAddressMask;
            };
            auto rd = [&](int64_t offset) -> int32_t { return static_cast<int16_t>(m_ram[addr(offset)]); };
            auto wr = [&](int64_t offset, int32_t value) { m_ram[addr(offset)] = static_cast<uint16_t>(saturate(value)); };
            const int64_t apf1Size = areg(0), apf2Size = areg(1);
            if (write)
            {
                for (uint32_t ch = 0u; ch < 2u; ++ch)
                {
                    const int32_t input = scale(vIN[ch], in[ch]);
                    const int64_t sameDst = areg(2u + ch), sameSrc = areg(8u + ch);
                    int32_t prev = rd(sameDst - 1);
                    int32_t t = saturate(input + scale(rd(sameSrc), vWALL) - prev);
                    wr(sameDst, scale(t, vIIR) + prev);
                    const int64_t diffDst = areg(10u + ch), diffSrc = areg(ch ? 16u : 17u); // sources are crossed
                    prev = rd(diffDst - 1);
                    t = saturate(input + scale(rd(diffSrc), vWALL) - prev);
                    wr(diffDst, scale(t, vIIR) + prev);
                }
            }
            for (uint32_t ch = 0u; ch < 2u; ++ch)
            {
                int32_t o = scale(vC1, rd(areg(4u + ch))) + scale(vC2, rd(areg(6u + ch))) + scale(vC3, rd(areg(12u + ch))) +
                            scale(vC4, rd(areg(14u + ch)));
                o = saturate(o);
                const int64_t apf1Dst = areg(18u + ch);
                int32_t a = rd(apf1Dst - apf1Size);
                o = saturate(o - scale(vAPF1, a));
                if (write)
                    wr(apf1Dst, o);
                o = saturate(scale(o, vAPF1) + a);
                const int64_t apf2Dst = areg(20u + ch);
                a = rd(apf2Dst - apf2Size);
                o = saturate(o - scale(vAPF2, a));
                if (write)
                    wr(apf2Dst, o);
                o = saturate(scale(o, vAPF2) + a);
                step[ch] = o;
            }
            rv.current = rv.current + 1u > end ? esa : rv.current + 1u;
        }
        rv.out[0][pos] = static_cast<int16_t>(step[0]);
        rv.out[1][pos] = static_cast<int16_t>(step[1]);
        for (uint32_t ch = 0u; ch < 2u; ++ch)
            out[ch] = saturate(firEven(rv.out[ch]) >> 14);
        return out;
    }

    namespace
    {
        VoiceOwner ownerOf(uint32_t core, uint32_t index)
        {
            const VoiceOwnerLookup lookup = g_ownerLookup.load(std::memory_order_relaxed);
            return lookup ? lookup(core, index) : VoiceOwner{};
        }
        uint8_t busFor(const VoiceOwner &owner)
        {
            return owner.known && owner.kind == 1u && owner.bank == kGeneVoiceBank ? kVoicesBus : kEffectsBus;
        }
    }

    uint8_t Spu2::busOf(uint32_t core, uint32_t index) const { return busFor(ownerOf(core, index)); }

    // A key-on: the voice's earlier line ends (the game took the voice); a line bound to this call's handle takes it and
    // cuts its group's earlier line.
    void Spu2::attachPortLine(uint32_t core, uint32_t index, const VoiceOwner &owner)
    {
        m_port[core][index] = {};
        if (!owner.known || !g_anyBound.load(std::memory_order_acquire))
            return;
        PortLine line;
        {
            std::lock_guard<std::mutex> lock(g_portMutex);
            auto it = std::find_if(g_bound.begin(), g_bound.end(), [&](const auto &bound) { return bound.first == owner.id; });
            if (it == g_bound.end())
                return;
            line = std::move(it->second);
            g_bound.erase(it);
        }
        auto cut = [&](PortVoice &other) {
            if (other.active && other.group == line.group && !other.cut)
                other.cut = true, other.fade = kPortFade;
        };
        for (auto &voices : m_port)
            for (PortVoice &other : voices)
                cut(other);
        for (PortTail &tail : m_tails)
            cut(tail.line);
        m_port[core][index] = PortVoice{std::move(line.pcm), line.key, line.group, true, 0.0, owner.rate, false, 0u};
    }

    // The line's next 48 kHz sample at the voice's pitch (cubic Hermite between its samples); 0 once it is played out or cut.
    int32_t Spu2::portSample(PortVoice &line, int32_t pitch)
    {
        const std::vector<int16_t> *pcm = line.pcm.get();
        if (!line.active || !pcm || (line.cut && line.fade == 0u) || line.position >= static_cast<double>(pcm->size()))
            return 0;
        const auto at = [&](int64_t i) -> float { return i >= 0 && i < static_cast<int64_t>(pcm->size()) ? (*pcm)[static_cast<size_t>(i)] : 0.0f; };
        const int64_t i = static_cast<int64_t>(line.position);
        const float t = static_cast<float>(line.position - static_cast<double>(i));
        const float y0 = at(i - 1), y1 = at(i), y2 = at(i + 1), y3 = at(i + 2);
        const float c1 = 0.5f * (y2 - y0), c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3, c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
        float value = ((c3 * t + c2) * t + c1) * t + y1;
        if (line.cut)
            value *= static_cast<float>(line.fade--) / static_cast<float>(kPortFade);
        const double natural = line.rate ? static_cast<double>(line.rate) * kPitchStep / 48000.0 : static_cast<double>(kPitchStep);
        line.position += static_cast<double>(pitch) / natural;
        return saturate(static_cast<int32_t>(std::lround(value)));
    }

    // A line still playing (not played out, not cut)
    bool Spu2::portLive(const PortVoice &line)
    {
        return line.active && line.pcm && !line.cut && line.position < static_cast<double>(line.pcm->size());
    }

    // The voices sounding as a state without the buses (version 1, an IOP-era section) loads: from the driver's slots now
    // in IOP RAM (loaded before the extensions); Effects while the driver's base isn't known yet (no pass run since boot).
    void Spu2::refreshBuses()
    {
        for (uint32_t core = 0u; core < kCores; ++core)
            for (uint32_t index = 0u; index < kVoices; ++index)
                m_bus[core][index] = m_voices[core][index].phase != kPhaseOff ? busOf(core, index) : uint8_t{kEffectsBus};
    }

    void Spu2::keyOn(uint32_t core, uint32_t index)
    {
        ++g_statKeyOn;
        Voice &voice = m_voices[core][index];
        if (voice.startA & 7u)
            voice.startA = ((voice.startA + 8u) & ~7u) & kAddressMask;
        voice.nextA = voice.startA;
        voice.sampleIndex = kSamplesPerBlock;
        voice.counter = 0;
        voice.loopFlags = 0u;
        voice.manualLoop = false;
        voice.envelope = 0;
        voice.phase = kPhaseAttack;
        const VoiceOwner owner = ownerOf(core, index);
        m_bus[core][index] = busFor(owner);
        attachPortLine(core, index, owner);
        m_decoders[core][index] = {};
        m_interpolation[core][index] = {};
        m_endx[core] &= ~(1u << index);
        if (audioDisabled())
        {
            // Voices are not run: report them finished right away so the driver frees them.
            voice.phase = kPhaseOff;
            m_endx[core] |= 1u << index;
        }
    }

    void Spu2::keyOff(uint32_t core, uint32_t index)
    {
        Voice &voice = m_voices[core][index];
        if (voice.phase != kPhaseOff)
            voice.phase = kPhaseRelease;
    }

    int32_t Spu2::runVoice(uint32_t core, uint32_t index)
    {
        Voice &voice = m_voices[core][index];
        const uint32_t params = core * kCoreStride + index * 0x10u;
        const int32_t pitch = std::min<int32_t>(reg(params + kParamPitch * 2u), kMaxPitch);
        if (voice.phase == kPhaseOff && pitch == 0)
            return 0;
        const uint16_t adsr1 = reg(params + kParamAdsr1 * 2u);
        const uint16_t adsr2 = reg(params + kParamAdsr2 * 2u);
        const bool sounding = voice.phase != kPhaseOff && voice.phase != kPhaseRelease; // not keyed off
        if (voice.phase != kPhaseOff)
            stepEnvelope(voice, adsr1, adsr2);
        const int32_t envelope = voice.envelope;
        voice.counter += pitch;
        while (voice.counter > 0)
        {
            stepAddress(core, index);
            voice.counter -= kPitchStep;
        }
        if (PortVoice &port = m_port[core][index]; port.active)
        {
            // The port's line in place of the game's sample (the voice's own state runs on above, untouched).
            if (voice.phase == kPhaseOff)
            {
                // ended on its own (not released): the rest of the line plays on at the voice's last settings (K, Dec 14)
                if (sounding && portLive(port))
                {
                    const uint32_t base = core * kCoreStride, params = base + index * 0x10u, bit = 1u << index;
                    const auto mask = [&](uint32_t low) { return (reg(base + low) | (static_cast<uint32_t>(reg(base + low + 2u)) << 16u)) & bit; };
                    const uint8_t routes = static_cast<uint8_t>((mask(0x188u) ? 1u : 0u) | (mask(0x190u) ? 2u : 0u) | (mask(0x18Cu) ? 4u : 0u) |
                                                                (mask(0x194u) ? 8u : 0u));
                    m_tails.push_back({std::move(port), core, reg(params), reg(params + 2u), pitch, envelope, routes, m_bus[core][index]});
                }
                port = {};
                return 0;
            }
            const int32_t sample = portSample(port, pitch);
            return voice.envelope == 0 ? 0 : scale(sample, voice.envelope >> 16);
        }
        if (voice.phase == kPhaseOff || voice.envelope == 0)
            return 0;
        const int32_t fraction = voice.counter + kPitchStep;
        const auto &weights = interpolationWeights()[std::min(fraction >> 4, 255)];
        const auto &history = m_interpolation[core][index];
        int32_t pcm = 0;
        for (size_t tap = 0u; tap < history.size(); ++tap)
            pcm += scale(history[tap], weights[tap]);
        return scale(saturate(pcm), voice.envelope >> 16);
    }

    void Spu2::decodeBlock(uint32_t core, uint32_t index, uint32_t address)
    {
        Decoder &decoder = m_decoders[core][index];
        constexpr std::array<int32_t, 5> first{0, 60, 115, 98, 122};
        constexpr std::array<int32_t, 5> second{0, 0, -52, -55, -60};
        const uint16_t header = m_ram[address];
        const uint32_t predictor = (header >> 4u) & 0xFu;
        const int32_t c1 = predictor < first.size() ? first[predictor] : 0;
        const int32_t c2 = predictor < second.size() ? second[predictor] : 0;
        const uint32_t shift = header & 0xFu;
        for (uint32_t sample = 0u; sample < kSamplesPerBlock; ++sample)
        {
            const uint16_t packed = m_ram[(address + 1u + sample / 4u) & kAddressMask];
            const int32_t nibble = (packed >> ((sample % 4u) * 4u)) & 0xFu;
            const int32_t signedNibble = nibble >= 8 ? nibble - 16 : nibble;
            const int32_t raw = (signedNibble * 4096) >> shift;
            const int32_t filtered = raw + ((decoder.history1 * c1 + decoder.history2 * c2 + 32) >> 6);
            const int32_t decoded = saturate(filtered);
            decoder.pcm[sample] = static_cast<int16_t>(decoded);
            decoder.history2 = decoder.history1;
            decoder.history1 = decoded;
        }
    }

    void Spu2::stepAddress(uint32_t core, uint32_t index)
    {
        Voice &voice = m_voices[core][index];
        if (voice.sampleIndex >= kSamplesPerBlock)
        {
            const uint32_t block = voice.nextA & ~7u & kAddressMask;
            if (voice.phase != kPhaseOff)
                decodeBlock(core, index, block);
            voice.loopFlags = static_cast<uint8_t>(m_ram[block] >> 8);
            if ((voice.loopFlags & kLoopStart) && !voice.manualLoop)
                voice.loopStartA = block;
            voice.sampleIndex = 0u;
            voice.nextA = (block + 1u) & kAddressMask;
        }
        if (voice.phase != kPhaseOff)
        {
            Decoder &decoder = m_decoders[core][index];
            decoder.previous = decoder.current;
            decoder.current = decoder.pcm[voice.sampleIndex];
            auto &history = m_interpolation[core][index];
            history[0] = history[1];
            history[1] = history[2];
            history[2] = history[3];
            history[3] = static_cast<int16_t>(decoder.current);
        }
        ++voice.sampleIndex;
        if ((voice.sampleIndex & 3u) != 0u)
            return;
        voice.nextA = (voice.nextA + 1u) & kAddressMask;
        if ((voice.nextA & 7u) != 0u)
            return;
        if (voice.loopFlags & kLoopEnd)
        {
            m_endx[core] |= 1u << index;
            voice.nextA = voice.loopStartA;
            if (!(voice.loopFlags & kLoopRepeat))
            {
                voice.envelope = 0;
                voice.phase = kPhaseOff;
            }
        }
    }

    void Spu2::stepEnvelope(Voice &voice, uint16_t adsr1, uint16_t adsr2)
    {
        const bool attackExp = (adsr1 & 0x8000u) != 0u;
        const int32_t attackRate = (adsr1 >> 8) & 0x7F;
        const int32_t decayRate = (adsr1 >> 4) & 0xF;
        const int32_t sustainLevel = adsr1 & 0xF;
        const bool sustainExp = (adsr2 & 0x8000u) != 0u;
        const bool sustainDown = (adsr2 & 0x4000u) != 0u;
        const int32_t sustainRate = (adsr2 >> 6) & 0x7F;
        const bool releaseExp = (adsr2 & 0x20u) != 0u;
        const int32_t releaseRate = adsr2 & 0x1F;
        int64_t value = voice.envelope;
        const int32_t expOffset = kInverseExpOffsets[(value >> 28) & 7];

        switch (voice.phase)
        {
        case kPhaseAttack:
            if (value >= kEnvelopeMax)
            {
                voice.phase = kPhaseDecay;
                break;
            }
            value += envelopeRate((attackRate ^ 0x7F) - ((attackExp && value >= 0x60000000) ? 0x18 : 0x10));
            if (value >= kEnvelopeMax)
            {
                value = kEnvelopeMax;
                voice.phase = kPhaseDecay;
            }
            break;
        case kPhaseDecay:
        {
            value -= envelopeRate(((decayRate ^ 0x1F) * 4) - 0x18 + expOffset);
            const int64_t level = sustainLevel == 0xF ? kEnvelopeMax : (static_cast<int64_t>(sustainLevel) + 1) << 27;
            if (value <= level)
            {
                value = std::max<int64_t>(value, 0);
                voice.phase = kPhaseSustain;
            }
            break;
        }
        case kPhaseSustain:
            if (sustainDown)
            {
                value -= sustainExp ? envelopeRate((sustainRate ^ 0x7F) - 0x1B + expOffset)
                                    : envelopeRate((sustainRate ^ 0x7F) - 0xF);
                if (value <= 0)
                {
                    value = 0;
                    voice.phase = kPhaseSustainEnd;
                }
            }
            else
            {
                value += envelopeRate((sustainRate ^ 0x7F) - ((sustainExp && value >= 0x60000000) ? 0x18 : 0x10));
                if (value >= kEnvelopeMax)
                {
                    value = kEnvelopeMax;
                    voice.phase = kPhaseSustainEnd;
                }
            }
            break;
        case kPhaseSustainEnd:
            value = sustainDown ? 0 : kEnvelopeMax;
            break;
        case kPhaseRelease:
            value -= releaseExp ? envelopeRate(((releaseRate ^ 0x1F) * 4) - 0x18 + expOffset)
                                : envelopeRate(((releaseRate ^ 0x1F) * 4) - 0xC);
            if (value <= 0)
            {
                value = 0;
                voice.phase = kPhaseOff;
            }
            break;
        default:
            value = 0;
            break;
        }
        voice.envelope = static_cast<int32_t>(value);
    }

    // The final stereo sample. Exact: the int32 sum as the PS2 gives it (already clamped before MVOL), cast as iop_spu2 did.
    // Headroom: a lookahead peak limiter (stereo-linked, so Pro Logic II's matrix keeps its phase): each frame's wanted gain
    // (threshold / peak, unity under the threshold) -> a release envelope (down at once, back up over ~50 ms) -> the
    // minimum over the last kLookahead frames -> their average; the frame kLookahead - 1 back is played at that gain, so
    // the gain has reached every peak's wanted value when the peak plays (no frame over the threshold), with a 1 ms ramp.
    std::array<int16_t, 2> Spu2::limit(const std::array<int32_t, 2> &input, bool headroom)
    {
        constexpr int32_t kUnity = 1 << 24;
        constexpr int64_t kThreshold = 32112;  // 0.98 of full scale (-0.18 dBFS)
        constexpr int64_t kReleaseStep = 6990; // Q24: 1 - exp(-1 / (50 ms x 48 kHz))
        Limiter &l = m_limiter;
        l.delay[l.position] = input;
        const uint32_t oldest = l.position + 1u == kLookahead ? 0u : l.position + 1u;
        if (!headroom)
        {
            l.active = false;
            l.position = oldest;
            return {static_cast<int16_t>(input[0]), static_cast<int16_t>(input[1])};
        }
        if (!l.active) // switched on: no gain reduction behind it
        {
            l.envelope.fill(kUnity);
            l.minimum.fill(kUnity);
            l.minimumSum = int64_t{kUnity} * kLookahead;
            l.release = kUnity;
            l.active = true;
        }
        const int64_t peak = std::max(std::abs(int64_t{input[0]}), std::abs(int64_t{input[1]}));
        const int32_t wanted = peak > kThreshold ? static_cast<int32_t>((kThreshold << 24) / peak) : kUnity;
        if (wanted < l.release)
            l.release = wanted;
        else
            l.release += static_cast<int32_t>((int64_t{wanted - l.release} * kReleaseStep + kUnity - 1) >> 24); // rounded up
        l.envelope[l.position] = l.release;
        int32_t minimum = kUnity;
        for (const int32_t gain : l.envelope)
            minimum = std::min(minimum, gain);
        l.minimumSum += minimum - l.minimum[l.position];
        l.minimum[l.position] = minimum;
        const int64_t gain = l.minimumSum / kLookahead;
        const std::array<int32_t, 2> &frame = l.delay[oldest];
        l.position = oldest;
        std::array<int16_t, 2> out{};
        for (uint32_t ch = 0u; ch < 2u; ++ch)
            out[ch] = static_cast<int16_t>(std::clamp<int64_t>((int64_t{frame[ch]} * gain) >> 24, -32768, 32767));
        return out;
    }

    // The ADMA input's source: IOP RAM at the transfer's address, or its copy (PS2X_ADMA_COPY=all).
    const uint8_t *Spu2::admaSource(uint32_t core) const noexcept
    {
        const Adma &adma = m_adma[core & 1u];
        return adma.copied ? m_admaCopies[core & 1u].data() : m_iopRam + adma.address;
    }

    void Spu2::stageAdmaBlock(uint32_t core, size_t position)
    {
        StagedAdmaBlock &staged = m_staged[core & 1u];
        const Adma &adma = m_adma[core & 1u];
        std::memcpy(staged.data.data(), m_iopRam + adma.address + position, staged.data.size());
        staged.address = adma.address;
        staged.position = position;
        staged.valid = true;
    }

    const uint8_t *Spu2::stagedAdmaBlock(uint32_t core, size_t position)
    {
        StagedAdmaBlock &staged = m_staged[core & 1u];
        const Adma &adma = m_adma[core & 1u];
        if (!staged.valid || adma.copied || staged.address != adma.address || staged.position != position)
            return nullptr;
        staged.valid = false;
        return staged.data.data();
    }

    void Spu2::attachIopRam(const uint8_t *ram, uint32_t size)
    {
        m_iopRam = ram;
        m_iopRamSize = size;
    }

    // iop_spu2's serialize as it loaded: the registers, RAM, voices, end flags, transfer addresses and clock, then the
    // optional decoders (SPCM) and interpolation histories (SINT). Everything else stays as it was before the load.
    void Spu2::importIopSection(ps2x::state::Reader &in)
    {
        ps2x::state::fields(in, m_regs, m_ram, m_voices, m_endx, m_transferAddress, m_cycle);
        refreshBuses();
        for (auto &core : m_decoders)
            core.fill(Decoder{});
        m_interpolation = {};
        m_audioFrames = 0u;
        if (!in.nextSectionIs(ps2x::state::fourcc("SPCM")))
            return;
        in.section(ps2x::state::fourcc("SPCM"));
        ps2x::state::fields(in, m_decoders);
        for (uint32_t core = 0u; core < kCores; ++core)
            for (uint32_t voice = 0u; voice < kVoices; ++voice)
            {
                m_interpolation[core][voice].fill(static_cast<int16_t>(m_decoders[core][voice].previous));
                m_interpolation[core][voice][3] = static_cast<int16_t>(m_decoders[core][voice].current);
            }
        if (!in.nextSectionIs(ps2x::state::fourcc("SINT")))
            return;
        in.section(ps2x::state::fourcc("SINT"));
        ps2x::state::fields(in, m_interpolation);
    }

    namespace
    {
        constexpr uint32_t kStateVersion = 3u; // 2 (Dec 14): + the voices' buses; 3: + the port's lines

        template <typename Ar, typename Adma, typename Staged, typename Reverb>
        void serializeCore(Ar &ar, Adma &adma, Staged &staged, Reverb &reverb)
        {
            uint8_t started = adma.started ? 1u : 0u;
            uint64_t bytes = adma.bytes, position = adma.position;
            ps2x::state::fields(ar, adma.address, started, bytes, position, adma.index, adma.left, adma.right);
            uint8_t valid = staged.valid ? 1u : 0u;
            uint64_t stagedPosition = staged.position;
            ps2x::state::fields(ar, staged.address, stagedPosition, valid, staged.data);
            ps2x::state::fields(ar, reverb.in, reverb.out, reverb.current, reverb.frame);
            if constexpr (Ar::kLoading)
            {
                adma.started = started != 0u;
                adma.copied = false;
                adma.bytes = static_cast<size_t>(bytes);
                adma.position = static_cast<size_t>(position);
                staged.valid = valid != 0u;
                staged.position = static_cast<size_t>(stagedPosition);
            }
        }
    }

    void Spu2::saveState(ps2x::state::Writer &out)
    {
        uint32_t version = kStateVersion;
        uint64_t frames = m_audioFrames;
        ps2x::state::fields(out, version, m_regs, m_ram, m_voices, m_endx, m_transferAddress, m_cycle, m_decoders, m_interpolation, frames,
                            m_audioBuffer);
        for (uint32_t core = 0u; core < kCores; ++core)
            serializeCore(out, m_adma[core], m_staged[core], m_reverb[core]);
        uint8_t active = m_limiter.active ? 1u : 0u;
        ps2x::state::fields(out, m_limiter.delay, m_limiter.envelope, m_limiter.minimum, m_limiter.minimumSum, m_limiter.release,
                            m_limiter.position, active);
        ps2x::state::fields(out, m_bus);
        serializePort(out);
    }

    // The port's lines: what plays and where (the PCM itself again from the resolver at a load; one it can't give
    // stays silent to its voice's end, so the game's sample is never heard in its place).
    template <typename Ar>
    void Spu2::serializePort(Ar &ar)
    {
        auto line = [&](PortVoice &p) {
            uint8_t active = p.active ? 1u : 0u, cut = p.cut ? 1u : 0u;
            ps2x::state::fields(ar, active, p.key, p.group, p.position, p.rate, cut, p.fade);
            if constexpr (Ar::kLoading)
            {
                p.active = active != 0u;
                p.cut = cut != 0u;
                const PortLineResolver resolver = g_portResolver.load(std::memory_order_relaxed);
                p.pcm = p.active && resolver ? resolver(p.key) : nullptr;
            }
        };
        for (auto &voices : m_port)
            for (PortVoice &p : voices)
                line(p);
        uint64_t tails = m_tails.size();
        ps2x::state::field(ar, tails);
        if constexpr (Ar::kLoading)
        {
            if (tails > 64u)
                throw ps2x::state::Error("kamite.spu2: bad port tail count");
            m_tails.assign(static_cast<size_t>(tails), PortTail{});
        }
        for (PortTail &tail : m_tails)
        {
            line(tail.line);
            ps2x::state::fields(ar, tail.core, tail.volumeLeft, tail.volumeRight, tail.pitch, tail.envelope, tail.routes, tail.bus);
        }
        if constexpr (Ar::kLoading)
            std::erase_if(m_tails, [](const PortTail &tail) { return !tail.line.pcm || tail.core >= kCores; });
    }

    void Spu2::loadState(ps2x::state::Reader &in)
    {
        uint32_t version = 0u;
        ps2x::state::field(in, version);
        if (version != 1u && version != kStateVersion)
            throw ps2x::state::Error("kamite.spu2: unknown version " + std::to_string(version));
        uint64_t frames = 0u;
        ps2x::state::fields(in, m_regs, m_ram, m_voices, m_endx, m_transferAddress, m_cycle, m_decoders, m_interpolation, frames,
                            m_audioBuffer);
        if (m_ram.size() != kRamHalfwords || frames >= m_audioBuffer.size() / 2u)
            throw ps2x::state::Error("kamite.spu2: bad sizes");
        m_audioFrames = static_cast<size_t>(frames);
        for (uint32_t core = 0u; core < kCores; ++core)
            serializeCore(in, m_adma[core], m_staged[core], m_reverb[core]);
        uint8_t active = 0u;
        ps2x::state::fields(in, m_limiter.delay, m_limiter.envelope, m_limiter.minimum, m_limiter.minimumSum, m_limiter.release,
                            m_limiter.position, active);
        if (m_limiter.position >= kLookahead)
            throw ps2x::state::Error("kamite.spu2: bad limiter position");
        m_limiter.active = active != 0u;
        if (version >= 2u)
            ps2x::state::fields(in, m_bus);
        else
            refreshBuses();
        m_port = {};
        m_tails.clear();
        if (version >= 3u)
            serializePort(in);
    }

    Spu2 &spu2()
    {
        static Spu2 model;
        return model;
    }

    void installSpu2()
    {
        static bool installed = false;
        if (installed)
            return;
        installed = true;
        // Headroom + the limiter in play (K's go, Dec 11); dev replays keep the exact path (the PS2's clipping) unless asked.
        const char *headroomSwitch = std::getenv("KAMITE_NATIVE_AUDIO_HEADROOM");
        const char *replay = std::getenv("KAMITE_REPLAY_CASE");
        const bool replaying = replay && *replay;
        setHeadroom(headroomSwitch && *headroomSwitch ? *headroomSwitch != '0' : !replaying);
        std::fprintf(stderr, "[native-audio] SPU2 output: %s (KAMITE_NATIVE_AUDIO_HEADROOM=%s)\n",
                     headroom() ? "headroom + limiter" : "exact", headroomSwitch && *headroomSwitch ? headroomSwitch : "unset");
        ps2x::iop::registerSpu2Device(&spu2());
        ps2x::savestate::registerExtension(
            "kamite.spu2", [](ps2x::state::Writer &out) { spu2().saveState(out); }, [](ps2x::state::Reader &in) { spu2().loadState(in); });
    }
}

namespace ps2x::iop
{
    void setVoiceGain(float gain)
    {
        kamite::audio::setVoiceGain(gain);
    }

    void setReverbDisabled(bool disabled) noexcept
    {
        kamite::audio::g_reverbDisabled.store(disabled, std::memory_order_release);
    }
}

extern "C" void kamite_spu2_log_cutscene_snapshot(const char *reason)
{
    using kamite::audio::s_diagAdmaAddr;
    using kamite::audio::s_diagAdmaBytes;
    using kamite::audio::s_diagAdmaPos;
    using kamite::audio::s_diagAdmaStarted;
    using kamite::audio::s_diagCycle;
    kamite::audio::Spu2 &s = kamite::audio::spu2();
    const auto r = [&](uint32_t off) -> unsigned { return s.peek16(kamite::audio::Spu2::kBase + off); };
    constexpr uint32_t s0 = 0x760u, s1 = 0x788u, stride = 0x400u;
    const double t = static_cast<double>(s_diagCycle.load(std::memory_order_relaxed)) / (768.0 * 48000.0);
    char nbuf[360];
    std::snprintf(nbuf, sizeof(nbuf),
                  "[spu2-cs] %s t=%.3f s ATTR=%04x/%04x MMIX=%04x/%04x MVOL=%04x,%04x/%04x,%04x "
                  "EVOL=%04x,%04x/%04x,%04x AVOL1=%04x,%04x BVOL1=%04x,%04x ENDX=%06x/%06x ADMA=%u/%u "
                  "a0=(st=%u adr=%06x pos=%llu/%llu) a1=(st=%u adr=%06x pos=%llu/%llu)",
                  reason ? reason : "?", t,
                  r(0x19Au), r(stride + 0x19Au), r(0x198u), r(stride + 0x198u),
                  r(s0), r(s0 + 2u), r(s1), r(s1 + 2u),
                  r(s0 + 4u), r(s0 + 6u), r(s1 + 4u), r(s1 + 6u),
                  r(s1 + 8u), r(s1 + 10u), r(s1 + 12u), r(s1 + 14u),
                  (r(0x340u) | (r(0x342u) << 16u)) & 0xFFFFFFu,
                  (r(stride + 0x340u) | (r(stride + 0x342u) << 16u)) & 0xFFFFFFu,
                  s.autoDma(0u) ? 1u : 0u, s.autoDma(1u) ? 1u : 0u,
                  s_diagAdmaStarted[0].load(std::memory_order_relaxed),
                  s_diagAdmaAddr[0].load(std::memory_order_relaxed),
                  static_cast<unsigned long long>(s_diagAdmaPos[0].load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(s_diagAdmaBytes[0].load(std::memory_order_relaxed)),
                  s_diagAdmaStarted[1].load(std::memory_order_relaxed),
                  s_diagAdmaAddr[1].load(std::memory_order_relaxed),
                  static_cast<unsigned long long>(s_diagAdmaPos[1].load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(s_diagAdmaBytes[1].load(std::memory_order_relaxed)));
    std::fprintf(stderr, "%s\n", nbuf);
    godhand_deep_prof_log_note(nbuf);
}
