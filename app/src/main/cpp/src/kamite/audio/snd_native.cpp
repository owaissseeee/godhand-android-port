// Native audio step 2: snddrv's IOP work as IOP natives (snd_native.h). Ported from the module's own words (the
// audio kit's irx/snddrv.irx.s, libsd.irx.s); module offsets in snd_layout.h. Each function follows the guest's loads
// and stores in its order (tables that could alias, with the guest's odd indices, stay right). Every guest integer is
// u32, as in a register: signed compares, shifts and multiplies cast where the guest uses slt / sra / mult.

#include "kamite/audio/snd_native.h"
#include "kamite/audio/iop_guest.h"
#include "kamite/audio/iop_report.h"
#include "kamite/audio/snd_layout.h"
#include "kamite/audio/spu2.h"

#include "ps2x/iop/iop_native.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

extern "C" void godhand_deep_prof_log_note(const char *line);

namespace kamite::audio::snd_native
{
    namespace
    {
        using ps2x::iop::NativeCall;
        using ps2x::iop::NativeResult;
        using ps2x::iop::NativeServices;
        namespace L = snd_layout;
        using iop_guest::Decline;
        using iop_guest::decline;
        using iop_guest::Journal;
        using iop_guest::Mem;
        using iop_guest::s32;
        using iop_guest::u32;
        using St = L::State;
        using O = L::Order;
        using V = L::Slot;

        constexpr uint32_t kStackWindow = 0x800u;                         // below the entry $sp: the interpreted frames
        constexpr uint32_t kSpu2Base = 0x1F900000u, kSpu2End = 0x1F900800u; // the SPU2's registers (physical)

        // one SPU2 register access (physical address)
        struct Spu2Access
        {
            uint32_t address;
            uint16_t value;
            bool write;
            bool operator==(const Spu2Access &) const = default;
        };

        // ---- libsd's accessors, as the worker calls them through its import stubs ----
        class Sd
        {
        public:
            // libsd's base from snddrv's import of export 5 (sceSdSetParam); exports 6, 7, 9, 13 and the accessors'
            // unrelocated words must be this build's (a module that differs: the module's code runs)
            Sd(Mem &mem, NativeServices *services, std::vector<Spu2Access> &log) : m_mem(mem), m_services(services), m_log(log)
            {
                if (services == nullptr)
                    decline("no services");
                const uint32_t setParam = services->importTarget("libsd", 5u);
                if (setParam < L::kSdSetParam)
                    decline("libsd export 5 not found", setParam);
                m_base = setParam - L::kSdSetParam;
                if (services->importTarget("libsd", 6u) != m_base + L::kSdGetParam ||
                    services->importTarget("libsd", 7u) != m_base + L::kSdSetSwitch ||
                    services->importTarget("libsd", 9u) != m_base + L::kSdSetAddr ||
                    services->importTarget("libsd", 13u) != m_base + L::kSdNote2Pitch)
                    decline("libsd's exports moved", m_base);
                static constexpr std::array<std::pair<uint32_t, uint32_t>, 9> kWords{{{0x39A0u, 0x30860001u},
                                                                                       {0x39A4u, 0x30830080u},
                                                                                       {0x39C0u, 0x24030400u},
                                                                                       {0x39FCu, 0x30850001u},
                                                                                       {0x3A50u, 0x94820000u},
                                                                                       {0x3A5Cu, 0x00041182u},
                                                                                       {0x3ACCu, 0x00A03021u},
                                                                                       {0x3BD0u, 0x00804021u},
                                                                                       {0x3BF0u, 0x3C042AAAu}}};
                for (const auto &[offset, word] : kWords)
                    if (m_mem.r32(m_base + offset) != word)
                        decline("libsd is not this build", offset);
            }
            [[nodiscard]] uint32_t base() const { return m_base; }

            // export 6 sceSdGetParam (+0x39FC): lhu at the register's address
            uint32_t getParam(uint32_t reg) { return read(paramAddress(reg)); }
            // export 5 sceSdSetParam (+0x39A0): sh
            void setParam(uint32_t reg, uint32_t value) { write(paramAddress(reg), value); }
            // export 7 sceSdSetSwitch (+0x3A5C): a 24-bit mask in two halfwords
            void setSwitch(uint32_t reg, uint32_t value)
            {
                const uint32_t address = table(reg) + ((reg & 1u) << 10);
                write(address, value);
                write(address + 2u, (value >> 16) & 0xFFu);
            }
            // export 9 sceSdSetAddr (+0x3ACC): the address's high part, then (but for EEA) its low part
            void setAddr(uint32_t reg, uint32_t address)
            {
                const uint32_t at = table(reg) + ((reg & 1u) << 10) + (reg & 0x3Eu) * 6u;
                write(at, address >> 17);
                if ((reg & 0xFF00u) != 0x1D00u)
                    write(at + 2u, (address >> 1) & 0xFFF8u);
            }
            // export 13 sceSdNote2Pitch (+0x3BD0), word for word
            uint32_t note2Pitch(uint32_t center, uint32_t centerFine, uint32_t note, uint32_t fine)
            {
                uint32_t t0 = center;
                uint32_t a3 = u32(static_cast<int16_t>(fine)) + (centerFine & 0xFFFFu);
                uint32_t v1 = s32(a3) >= 0 ? a3 : a3 + 0x7Fu;
                v1 = u32(s32(v1) >> 7);
                uint32_t v0 = (note + v1 - t0) << 16;
                uint32_t a1 = u32(s32(v0) >> 16);
                const uint32_t hi = static_cast<uint32_t>(static_cast<uint64_t>(static_cast<int64_t>(s32(a1)) * 0x2AAAAAABll) >> 32);
                const uint32_t a2 = v1;
                a3 -= a2 << 7;
                v0 = u32(s32(v0) >> 31);
                v1 = u32(s32(hi) >> 1) - v0;
                t0 = v1 - 2u;
                a1 -= v1 * 12u;
                v0 = u32(static_cast<int16_t>(a1));
                uint32_t a0 = a1;
                bool borrow = false; // 3C60: a semitone below the octave
                if (s32(v0) < 0)
                    borrow = true;
                else if (v0 == 0u && s32(a3) < 0)
                    borrow = true;
                if (borrow)
                {
                    a0 = a1 + 0xCu;
                    t0 = v1 - 3u;
                }
                if (s32(a3) < 0) // 3C68: a negative fine part borrows a semitone
                {
                    a0 = (a0 - 1u) + a2;
                    a3 += (a2 + 1u) << 7;
                }
                const uint32_t semitone = m_mem.r16(m_base + L::kSdNoteTable + u32(s32(a0 << 16) >> 15));
                const uint32_t cents = m_mem.r16(m_base + L::kSdFineTable + (a3 << 1));
                uint32_t result = u32(s32(semitone * cents) >> 16);
                const int32_t octave = static_cast<int16_t>(t0);
                if (octave < 0)
                {
                    const uint32_t shift = u32(-octave);
                    result += 1u << ((shift - 1u) & 31u);
                    result >>= shift & 31u;
                }
                return result & 0xFFFFu;
            }

        private:
            uint32_t table(uint32_t reg) { return m_mem.r32(m_base + L::kSdRegisters + ((reg >> 6) & 0x3FCu)); }
            // GetParam / SetParam's address: a core register (bit 7) steps 0x28 a core, any other 0x400; voice = bits 1-5
            uint32_t paramAddress(uint32_t reg)
            {
                const uint32_t coreRegister = (reg & 0x80u) != 0u ? 1u : 0u;
                const uint32_t stride = 0x400u - coreRegister * 0x3D8u;
                return table(reg) + (reg & 1u) * stride + ((reg & 0x3Eu) << 3);
            }
            uint32_t read(uint32_t address)
            {
                uint16_t value = 0u;
                if ((address & 1u) != 0u)
                    decline("unaligned SPU2 read", address);
                if (!m_services->spu2Read16(address, value))
                    decline("not an SPU2 register", address);
                m_log.push_back(Spu2Access{address & 0x1FFFFFFFu, value, false});
                return value;
            }
            // kept in order and applied once the native cannot decline (all at the call's cycle, as the reads)
            void write(uint32_t address, uint32_t value)
            {
                const uint32_t phys = address & 0x1FFFFFFFu;
                if ((address & 1u) != 0u)
                    decline("unaligned SPU2 write", address);
                if (phys < kSpu2Base || phys >= kSpu2End)
                    decline("not an SPU2 register", address);
                m_log.push_back(Spu2Access{phys, static_cast<uint16_t>(value), true});
            }

            Mem &m_mem;
            NativeServices *m_services;
            std::vector<Spu2Access> &m_log;
            uint32_t m_base = 0u;
        };

        // ---- snddrv's functions ----
        class Snd
        {
        public:
            Snd(Mem &mem, uint32_t base, Sd &sd, NativeServices *services) : m(mem), b(base), sd(sd), services(services) {}

            // f_2C0C: each voice's status for the EE; a keyed-on voice whose envelope reached 0 ends (f_2FB4)
            void pollEnvelopes(uint32_t st)
            {
                m.w32(st + St::reverbSendsWere, m.r32(st + St::reverbSends));
                m.w32(st + St::reverbSendsWere + 4u, m.r32(st + St::reverbSends + 4u));
                for (uint32_t i = 0; i < L::kVoices; ++i)
                {
                    const uint32_t slot = b + L::kSlots + i * L::kSlotSize, status = b + L::kStatus + i * L::kStatusSize;
                    const uint32_t flags = m.r16(slot + V::flags);
                    if (flags == 0u)
                    {
                        m.w16(status, 0u);
                        m.w32(status + 4u, 0u);
                        continue;
                    }
                    if (m.r32(slot + V::id) == m.r32(status + 4u))
                    {
                        if ((flags & 0x4000u) != 0u)
                            m.w16(slot + V::flags, flags & 0xBFFFu);
                        else if ((m.r16(status) & 0x80u) != 0u)
                            continue; // already reported ended
                    }
                    const uint32_t now = m.r16(slot + V::flags), id = m.r32(slot + V::id);
                    m.w16(status, now);
                    m.w32(status + 4u, id);
                    if ((now & 0x2u) != 0u)
                    {
                        const uint32_t envelope = sd.getParam(m.r16(slot + V::reg) | 0x500u);
                        if (s32(envelope << 16) > 0)
                        {
                            m.w32(slot + V::playing, m.r32(slot + V::playing) + 1u);
                            continue;
                        }
                        ended(st, slot, status);
                    }
                    else if ((now & 0x10u) != 0u)
                        ended(st, slot, status);
                }
            }

            // f_2FFC: the status block the next fno 2 sends (voices; the stream channels under the stream lock; the
            // counter words); the guest blocks on a held stream lock, the native declines there
            void stageStatus(uint32_t st)
            {
                copy(b + L::kStatusOut, b + L::kStatus, L::kVoices * L::kStatusSize);
                const int32_t lock = services->semaphoreCount(s32(m.r32(st + St::streamLock)));
                if (lock == 0)
                    decline("stream lock held");
                copy(b + L::kStatusOut + L::kStatusStreams, b + L::kStreams, 0x200u);
                const uint32_t words = b + L::kStatusOut + L::kStatusWords;
                m.w32(words + 0x0u, m.r32(st + St::passCount));
                m.w32(words + 0x4u, m.r32(st + St::tickBusy));
                m.w32(words + 0x8u, m.r32(st + St::tickBusy + 4u));
                m.w32(words + 0xCu, m.r32(st + St::workerBusy));
                m.w32(words + 0x10u, m.r32(st + St::workerBusy + 4u));
                m.w32(words + 0x14u, m.r32(st + St::rpcBusy));
                m.w32(words + 0x18u, m.r32(st + St::rpcBusy + 4u));
                if (m.r16(st + St::statusStaged) == 0u)
                    m.w16(st + St::statusStaged, 1u);
            }

            // f_3130: the EE's orders out of the command block (voice orders, stream orders, core records)
            void takeOrders(uint32_t st)
            {
                copy(b + L::kOrders, b + L::kCommand, L::kCommandOrders);
                copy(b + L::kStreamOrders, b + L::kCommand + L::kCommandOrders, L::kCommandStreams - L::kCommandOrders);
                copy(b + L::kCoreRecords, b + L::kCommand + L::kCommandStreams, L::kCommandEnd - L::kCommandStreams);
                if (m.r16(st + St::ordersTaken) == 0u)
                    m.w16(st + St::ordersTaken, 1u);
            }

            // f_0B48: per core, the EE's reverb record against the applied one; core 1 first takes its MMIX choice (f_0BEC).
            // A mode or parameter change calls libsd's SetEffectAttr (its work area cleared by DMA, f_09AC / f_0834's
            // tail): the module's code runs then
            void reverb()
            {
                using C = L::Core;
                for (uint32_t core = 0; core < 2u; ++core)
                {
                    const uint32_t record = b + L::kCoreRecords + core * 0x20u, applied = b + L::kState + St::appliedCore + core * 0x20u;
                    if (core == 1u && m.r16(record + C::h2) != m.r16(applied + C::h2))
                    {
                        const uint32_t flags = b + L::kState + St::coreChanged;
                        m.w32(flags, m.r32(flags) | 4u);
                        m.w16(applied + C::h2, m.r16(record + C::h2));
                    }
                    if (m.r16(record + C::mode) != m.r16(applied + C::mode))
                        decline("reverb mode change");
                    if (m.r16(record + C::mode) == 0u)
                        continue;
                    if (m.r32(record + C::wC) != m.r32(applied + C::wC))
                        decline("reverb mode change");
                    if (m.r16(record + C::depthL) != m.r16(applied + C::depthL) || m.r16(record + C::depthR) != m.r16(applied + C::depthR) ||
                        m.r16(record + C::delay) != m.r16(applied + C::delay) || m.r16(record + C::feedback) != m.r16(applied + C::feedback))
                        decline("reverb parameter change");
                }
            }

            // f_2D5C: the voice orders (f_320C), then per core the reverb sends (VMIXEL / VMIXER), core 1's MMIX, KON, KOFF
            void voicePass(uint32_t st)
            {
                m.w32(st + St::keyOff, 0u);
                m.w32(st + St::keyOn, 0u);
                m.w32(st + St::keyOff + 4u, 0u);
                m.w32(st + St::keyOn + 4u, 0u);
                voices();
                for (uint32_t core = 0; core < 2u; ++core)
                {
                    const uint32_t sends = m.r32(st + St::reverbSends + core * 4u);
                    const bool changed = (m.r32(st + St::coreChanged) & (1u << core)) != 0u ||
                                         sends != m.r32(st + St::reverbSendsWere + core * 4u);
                    if (changed)
                    {
                        if (m.r16(st + St::appliedCore + core * 0x20u) != 0u)
                        {
                            sd.setSwitch(core | 0x1900u, sends);
                            sd.setSwitch(core | 0x1B00u, m.r32(st + St::reverbSends + core * 4u));
                        }
                        else
                        {
                            sd.setSwitch(core | 0x1900u, 0u);
                            sd.setSwitch(core | 0x1B00u, 0u);
                        }
                    }
                    if (core == 1u && (m.r32(st + St::coreChanged) & 4u) != 0u)
                        sd.setParam(0x801u, (m.r16(st + St::appliedCore1Mix) & 1u) != 0u ? 0xFCFu : 0xFCCu);
                    sd.setSwitch(core | 0x1500u, m.r32(st + St::keyOn + core * 4u));
                    sd.setSwitch(core | 0x1600u, m.r32(st + St::keyOff + core * 4u));
                }
                m.w32(st + St::coreChanged, 0u);
            }

            // fno 0 (f_0F48): the EE's command and status block addresses
            uint32_t rpcInit(uint32_t buffer)
            {
                const uint32_t st = b + L::kState;
                m.w32(st + St::eeCommand, m.r32(buffer + 4u));
                m.w32(st + St::eeStatus, m.r32(buffer + 8u));
                return 0u;
            }

            // fno 3 / 6 (f_118C / f_12F4): eight words into a bank record (its index unchecked, as the guest's)
            uint32_t rpcBank(uint32_t table, uint32_t buffer)
            {
                const uint32_t index = m.r32(buffer + 4u), first = m.r32(buffer + 8u);
                const uint32_t record = b + table + (index << 5);
                m.w32(record, first);
                for (uint32_t w = 1; w < 8u; ++w)
                    m.w32(record + w * 4u, m.r32(buffer + 8u + w * 4u));
                return 0u;
            }

        private:
            static uint32_t bit(uint32_t n) { return 1u << (n & 31u); }

            // word copies in the guest's 16-byte steps (the ranges never overlap)
            void copy(uint32_t to, uint32_t from, uint32_t bytes)
            {
                const uint8_t *source = m.readSpan(from, bytes, 4u);
                uint8_t *target = m.writeSpan(to, bytes, 4u);
                std::memmove(target, source, bytes);
            }

            // f_2FB4: a voice ended: out of the reverb sends (the guest's mask also clears bits 24-31), status 0x80
            void ended(uint32_t st, uint32_t slot, uint32_t status)
            {
                const uint32_t mask = bit(m.r16(slot + V::voice)) ^ 0x00FFFFFFu;
                const uint32_t sends = st + St::reverbSends + (m.r16(slot + V::core) << 2);
                m.w32(sends, m.r32(sends) & mask);
                m.w16(status, m.r16(status) | 0x80u);
            }

            // f_320C: each voice order against its slot
            void voices()
            {
                for (uint32_t i = 0; i < L::kVoices; ++i)
                {
                    const uint32_t order = b + L::kOrders + i * L::kOrderSize, slot = b + L::kSlots + i * L::kSlotSize;
                    if (m.r16(order + O::flags) == 0u)
                    {
                        if (m.r16(slot + V::flags) != 0u)
                        {
                            m.w16(slot + V::flags, 0u);
                            m.w32(slot + V::id, 0u);
                            m.w32(slot + V::w18, 0u);
                        }
                        continue;
                    }
                    if (m.r32(order + O::id) != m.r32(slot + V::id))
                        newVoice(slot, order);
                    if (m.r16(slot + V::flags) == 0u)
                        continue;
                    const uint32_t merged = m.r16(order + O::flags) | m.r16(slot + V::pending6);
                    const uint32_t flags = m.r16(slot + V::pending8) | merged;
                    m.w16(slot + V::pending6, 0u);
                    m.w16(slot + V::pending8, 0u);
                    if ((flags & 0x4000u) != 0u)
                        restart(slot, flags);
                    if ((flags & 0x2u) != 0u)
                        start(slot);
                    if (m.r16(order + O::volL) != m.r16(slot + V::volL))
                        volume(slot, order);
                    if (m.r16(order + O::volR) != m.r16(slot + V::volR))
                        volume(slot, order);
                    if (m.r16(order + O::note) != m.r16(slot + V::note))
                        pitch(slot, order);
                    if ((flags & 0x20u) != 0u)
                        release(slot);
                    if ((flags & 0x10u) != 0u)
                        keyOff(slot, flags);
                }
            }

            // f_34BC: a new voice from its order; its sample from the bank (kinds 1 / 4) or the stream (kind 2)
            void newVoice(uint32_t slot, uint32_t order)
            {
                m.w8(slot + V::b4, m.ru8(order + O::b2));
                const uint32_t kind = m.ru8(order + O::kind);
                m.w16(slot + V::pending6, 0u);
                m.w16(slot + V::pending8, 0u);
                m.w32(slot + V::playing, 0u);
                m.w8(slot + V::kind, kind);
                m.w32(slot + V::id, m.r32(order + O::id));
                m.w32(slot + V::w18, m.r32(order + O::w8));
                m.w16(slot + V::bank, m.r16(order + O::bank));
                m.w16(slot + V::hE, m.r16(order + O::hE));
                m.w16(slot + V::program, m.r16(order + O::program));
                m.w16(slot + V::stream, m.r16(order + O::stream));
                m.w16(slot + V::h24, m.r16(order + O::h14));
                m.w16(slot + V::flags2, m.r16(order + O::flags2));
                m.w16(slot + V::note, m.r16(order + O::note));
                m.w16(slot + V::volL, m.r16(order + O::volL));
                m.w16(slot + V::volR, m.r16(order + O::volR));
                bool found = false;
                const uint32_t k = m.ru8(slot + V::kind);
                if (k == 1u)
                    found = fromBank(slot, L::kBankA);
                else if (k == 2u)
                    found = fromStream(slot);
                else if (k == 4u)
                    found = fromBank(slot, L::kBankB);
                if (found)
                    m.w16(slot + V::flags, 1u);
                else
                {
                    m.w32(slot + V::id, 0u);
                    m.w32(slot + V::w18, 0u);
                }
            }

            // f_35FC / f_3798: the sample's SPU2 address, rate and envelope from a bank record's entry
            bool fromBank(uint32_t slot, uint32_t table)
            {
                using B = L::Bank;
                using E = L::BankEntry;
                const uint32_t record = b + table + (u32(static_cast<int16_t>(m.r16(slot + V::bank))) << 5);
                const uint32_t entry = m.r32(record + B::entries) + (u32(static_cast<int16_t>(m.r16(slot + V::program))) << 4);
                const uint32_t spuBase = m.r32(record + B::spuBase);
                m.w32(slot + V::start, spuBase + m.r32(entry + E::offset));
                m.w32(slot + V::rate, m.r32(entry + E::rate));
                m.w16(slot + V::adsr1, m.r16(entry + E::adsr1));
                m.w16(slot + V::adsr2, m.r16(entry + E::adsr2));
                return true;
            }

            // f_365C: a stream voice: its channel's ring block (the CD streams: no channel is opened in this game)
            bool fromStream(uint32_t slot)
            {
                const uint32_t channel = u32(static_cast<int16_t>(m.r16(slot + V::stream)));
                if (channel == 0xFFFFFFFFu)
                    return false;
                const uint32_t stream = streamAt(channel);
                if (m.r16(stream + L::Stream::open) == 0u || m.r32(stream + L::Stream::id) != m.r32(slot + V::w18))
                    return false;
                streamBlock(slot, stream);
                return true;
            }

            uint32_t streamAt(uint32_t channel) const { return b + L::kStreams + (channel << 8); }

            // the stream ring block's address, rate and the stream envelope (f_365C / f_36EC, their loads and stores in order)
            void streamBlock(uint32_t slot, uint32_t stream)
            {
                const uint32_t block = u32(static_cast<int16_t>(m.r16(slot + V::h24)));
                const uint32_t size = m.r32(stream + L::Stream::blockSize);
                const uint32_t ring = m.r32(stream + L::Stream::ring);
                m.w32(slot + V::start, ring + size * block); // mult: the product's low word
                const uint32_t rate = m.r32(stream + L::Stream::rate);
                m.w16(slot + V::adsr1, 0xFFu);
                m.w16(slot + V::adsr2, 0x5FC1u);
                m.w32(slot + V::rate, rate);
            }

            // f_36EC: a stream voice's restart (flag 0x200), then flags 0x4000 on, 0x8000 off
            void restart(uint32_t slot, uint32_t flags)
            {
                if ((flags & 0x200u) != 0u)
                {
                    const uint32_t now = m.r16(slot + V::flags);
                    const uint32_t channel = u32(static_cast<int16_t>(m.r16(slot + V::stream)));
                    m.w32(slot + V::playing, 0u);
                    m.w16(slot + V::flags, now & 0xFF6Du);
                    if (channel != 0xFFFFFFFFu)
                    {
                        const uint32_t stream = streamAt(channel);
                        if (m.r16(stream + L::Stream::open) != 0u && m.r32(stream + L::Stream::id) == m.r32(slot + V::w18))
                            streamBlock(slot, stream);
                    }
                }
                m.w16(slot + V::flags, (m.r16(slot + V::flags) & 0x7FFFu) | 0x4000u);
            }

            // f_33A4: key on (once): pitch, SSA, ADSR, volumes, pitch register; reverb send and KON bits
            void start(uint32_t slot)
            {
                const uint32_t st = b + L::kState;
                if ((m.r16(slot + V::flags) & 0x2u) != 0u)
                    return;
                computePitch(slot);
                sd.setAddr(m.r16(slot + V::reg) | 0x2040u, m.r32(slot + V::start));
                sd.setParam(m.r16(slot + V::reg) | 0x300u, m.r16(slot + V::adsr1));
                sd.setParam(m.r16(slot + V::reg) | 0x400u, m.r16(slot + V::adsr2));
                sd.setParam(m.r16(slot + V::reg), m.r16(slot + V::volL));
                sd.setParam(m.r16(slot + V::reg) | 0x100u, m.r16(slot + V::volR));
                sd.setParam(m.r16(slot + V::reg) | 0x200u, m.r16(slot + V::pitch));
                if ((m.r16(slot + V::flags2) & 1u) != 0u)
                {
                    const uint32_t sends = st + St::reverbSends + (m.r16(slot + V::core) << 2);
                    m.w32(sends, m.r32(sends) | bit(m.r16(slot + V::voice)));
                }
                const uint32_t keyOn = st + St::keyOn + (m.r16(slot + V::core) << 2);
                m.w32(keyOn, m.r32(keyOn) | bit(m.r16(slot + V::voice)));
                m.w16(slot + V::flags, m.r16(slot + V::flags) | 0x2u);
            }

            // f_37F8 (and f_38E4's middle): the pitch register from the note (1/128 semitones) and the sample's rate:
            // Note2Pitch(12, 0, note / 128 + 12, note % 128) * rate / 48000 (0x057619F1 >> 42), clamped to 0x3FFF
            void computePitch(uint32_t slot)
            {
                const uint32_t note = u32(static_cast<int16_t>(m.r16(slot + V::note)));
                const uint32_t octaves = u32(s32(s32(note) >= 0 ? note : note + 0x7Fu) >> 7);
                const uint32_t fine = u32(static_cast<int16_t>((note - (octaves << 7)) & 0xFFFFu));
                const uint32_t pitch = sd.note2Pitch(0xCu, 0u, (octaves + 0xCu) & 0xFFFFu, fine);
                const uint32_t scaled = u32(static_cast<int16_t>(pitch)) * m.r32(slot + V::rate); // mult: the low word
                const uint32_t value = static_cast<uint32_t>((static_cast<uint64_t>(scaled) * 0x057619F1u) >> 32) >> 10;
                m.w16(slot + V::pitch, value);
                if ((value & 0xFFFFu) >= 0x4000u)
                    m.w16(slot + V::pitch, 0x3FFFu);
            }

            // f_38E4: a new note
            void pitch(uint32_t slot, uint32_t order)
            {
                m.w16(slot + V::note, m.r16(order + O::note));
                computePitch(slot);
                sd.setParam(m.r16(slot + V::reg) | 0x200u, m.r16(slot + V::pitch));
            }

            // f_3894: both volumes (raw, signed in Pro Logic II)
            void volume(uint32_t slot, uint32_t order)
            {
                const uint32_t left = m.r16(order + O::volL);
                m.w16(slot + V::volL, left);
                m.w16(slot + V::volR, m.r16(order + O::volR));
                sd.setParam(m.r16(slot + V::reg), left);
                sd.setParam(m.r16(slot + V::reg) | 0x100u, m.r16(slot + V::volR));
            }

            // f_3998: fast release (ADSR1 0xFF, ADSR2 0x5FC0), once
            void release(uint32_t slot)
            {
                if ((m.r16(slot + V::flags) & 0x20u) != 0u)
                    return;
                const uint32_t reg = m.r16(slot + V::reg);
                m.w16(slot + V::adsr1, 0xFFu);
                m.w16(slot + V::adsr2, 0x5FC0u);
                sd.setParam(reg | 0x300u, 0xFFu);
                sd.setParam(m.r16(slot + V::reg) | 0x400u, m.r16(slot + V::adsr2));
                m.w16(slot + V::flags, m.r16(slot + V::flags) | 0x20u);
            }

            // f_3A08: key off (once; a keyed-on voice's KOFF bit), 0x8000 kept from the order's flags
            void keyOff(uint32_t slot, uint32_t flags)
            {
                const uint32_t now = m.r16(slot + V::flags);
                if ((now & 0x10u) != 0u)
                    return;
                if ((now & 0x2u) != 0u)
                {
                    const uint32_t keyOff = b + L::kState + St::keyOff + (m.r16(slot + V::core) << 2);
                    m.w32(keyOff, m.r32(keyOff) | bit(m.r16(slot + V::voice)));
                }
                m.w16(slot + V::flags, m.r16(slot + V::flags) | ((flags & 0x8000u) != 0u ? 0x8010u : 0x10u));
            }

            Mem &m;
            uint32_t b;
            Sd &sd;
            NativeServices *services;
        };

        // ---- switch, statistics, the shadow ----
        enum class Mode
        {
            Off,
            Live,
            Shadow,
        };
        struct Stats
        {
            uint64_t calls = 0, checked = 0, matched = 0, declined = 0, skipped = 0, mismatches = 0;
        };
        enum Kind
        {
            kPoll,
            kStage,
            kTake,
            kReverbSite,
            kVoice,
            kInit,
            kBankASite,
            kBankBSite,
            kSites,
        };
        struct Site
        {
            const char *name;
            uint32_t offset;
            bool worker; // a worker pass function (SPU2 accesses observed; other threads' inputs checked)
            Mode mode = Mode::Off;
            Stats stats;
            std::string details;
            uint32_t loggedDeclines = 0, loggedMismatches = 0;
            std::vector<std::pair<std::string, uint64_t>> declines, skips;
        };
        std::array<Site, kSites> g_sites{{{"snd_envx_poll", L::kPollEnvelopes, true, Mode::Off, {}, {}, 0, 0, {}, {}},
                                           {"snd_stage_status", L::kStageStatus, true, Mode::Off, {}, {}, 0, 0, {}, {}},
                                           {"snd_take_orders", L::kTakeOrders, true, Mode::Off, {}, {}, 0, 0, {}, {}},
                                           {"snd_reverb", L::kReverb, true, Mode::Off, {}, {}, 0, 0, {}, {}},
                                           {"snd_voice_pass", L::kVoicePass, true, Mode::Off, {}, {}, 0, 0, {}, {}},
                                           {"snd_rpc_init", L::kRpcInit, false, Mode::Off, {}, {}, 0, 0, {}, {}},
                                           {"snd_rpc_bank_a", L::kRpcBankA, false, Mode::Off, {}, {}, 0, 0, {}, {}},
                                           {"snd_rpc_bank_b", L::kRpcBankB, false, Mode::Off, {}, {}, 0, 0, {}, {}}}};

        struct Pending // a shadowed call between its entry and its return
        {
            bool active = false;
            uint32_t base = 0u, sp = 0u, v0 = 0u;
            uint64_t cycle = 0u;
            std::vector<uint32_t> pages;   // what the native wrote, 128-byte pages
            std::vector<uint8_t> result;   // those pages as the native left them
            std::vector<uint8_t> entry;    // the module image at the entry
            std::vector<Spu2Access> spu2;  // the native's SPU2 accesses
        };
        std::mutex &g_mutex = iop_report::lock();
        // The module as the natives last saw it: for the SPU2's key-ons (voiceOwner)
        std::atomic<const uint8_t *> g_ram{nullptr};
        std::atomic<uint32_t> g_ramSize{0u}, g_base{0u};

        // The slot behind SPU2 voice (core, voice): slot core * 24 + voice (its +0xA / +0xC fields), as the pass left it.
        audio::VoiceOwner voiceOwner(uint32_t core, uint32_t voice)
        {
            const uint8_t *ram = g_ram.load(std::memory_order_acquire);
            const uint32_t size = g_ramSize.load(std::memory_order_relaxed), base = g_base.load(std::memory_order_relaxed);
            const uint32_t slot = base + L::kSlots + (core * 24u + voice) * L::kSlotSize;
            if (!ram || base == 0u || core > 1u || voice >= 24u || slot > size - L::kSlotSize)
                return {};
            auto rd = [&](uint32_t offset, uint32_t bytes) {
                uint32_t v = 0u;
                std::memcpy(&v, ram + slot + offset, bytes);
                return v;
            };
            return {true, rd(V::id, 4u), rd(V::kind, 1u), static_cast<int16_t>(rd(V::bank, 2u)), rd(V::rate, 4u)};
        }
        Journal g_journal;
        std::array<Pending, kSites> g_pending;
        std::vector<int32_t> g_pageIndex;

        // the module's own SPU2 accesses while a shadowed worker function runs interpreted: libsd's accessors (pc) on
        // the worker's CPU state (other threads and interrupts reach the SPU2 too)
        struct Observation
        {
            bool on = false;
            const void *cpu = nullptr;
            uint32_t pcLow = 0u, pcHigh = 0u;
            std::vector<Spu2Access> seen;
        };
        Observation g_observation;
        void observeSpu2(uint32_t physical, uint16_t value, bool write, uint32_t pc, const void *cpu)
        {
            Observation &o = g_observation;
            if (o.on && cpu == o.cpu && pc >= o.pcLow && pc < o.pcHigh)
                o.seen.push_back(Spu2Access{physical, value, write});
        }

        // module regions other threads write (fno 2's command block and RPC buffer, fno 3 / 6's bank records, the
        // tick's stream channels): a worker function's inputs; changed while its interpreted code ran: the call skips
        constexpr std::array<std::pair<uint32_t, uint32_t>, 4> kForeignInputs{{{L::kCommand, L::kCommand + 0x800u},
                                                                                 {L::kBankB, L::kSlots},
                                                                                 {L::kStreams, L::kCoreRecords},
                                                                                 {L::kBankA, L::kStreamOrders}}};
        // ... and never compared: the RPC buffer, the tick's counter, the tick's / worker loop's / fno 2's busy words
        constexpr std::array<std::pair<uint32_t, uint32_t>, 3> kForeignWords{{{L::kRpcBuffer, L::kRpcBufferEnd},
                                                                               {L::kState + St::tickCount, L::kState + St::tickCount + 4u},
                                                                               {L::kState + St::tickBusy, L::kState + St::rpcBusy + 8u}}};

        void count(std::vector<std::pair<std::string, uint64_t>> &list, const char *reason)
        {
            auto it = std::find_if(list.begin(), list.end(), [&](const auto &r) { return r.first == reason; });
            if (it == list.end())
                list.emplace_back(reason, 1u);
            else
                ++it->second;
        }
        void skip(Site &site, const char *reason)
        {
            ++site.stats.skipped;
            count(site.skips, reason);
        }

        std::string where(uint32_t address, uint32_t base)
        {
            char text[32];
            if (address >= base && address - base < L::kImageSize)
                std::snprintf(text, sizeof text, "+0x%X", address - base);
            else
                std::snprintf(text, sizeof text, "0x%06X", address);
            return text;
        }

        NativeResult run(NativeCall &call, int which)
        {
            Site &site = g_sites[which];
            std::lock_guard<std::mutex> guard(g_mutex);
            ++site.stats.calls;
            g_journal.attach(call.ram, call.ramSize);
            if (call.moduleBase <= call.ramSize - L::kImageSize)
            {
                g_ramSize.store(call.ramSize, std::memory_order_relaxed);
                g_base.store(call.moduleBase, std::memory_order_relaxed);
                g_ram.store(call.ram, std::memory_order_release);
            }
            Pending &pending = g_pending[which];
            const bool shadow = site.mode == Mode::Shadow;
            if (shadow)
            {
                if (pending.active) // its return never came (a state load in between)
                {
                    skip(site, "no return (a state load)");
                    pending.active = false;
                }
                if (call.moduleBase > call.ramSize - L::kImageSize)
                {
                    skip(site, "image past RAM's end");
                    return NativeResult::RunOriginal;
                }
                pending.entry.assign(call.ram + call.moduleBase, call.ram + call.moduleBase + L::kImageSize);
            }
            Mem mem(call.ram, call.ramSize, g_journal);
            std::vector<Spu2Access> spu2;
            uint32_t v0 = 0u, libsd = 0u;
            try
            {
                Sd sd(mem, call.services, spu2);
                libsd = sd.base();
                Snd snd(mem, call.moduleBase, sd, call.services);
                const uint32_t a0 = call.gpr[4];
                switch (which)
                {
                case kPoll:
                    snd.pollEnvelopes(a0);
                    break;
                case kStage:
                    snd.stageStatus(a0);
                    break;
                case kTake:
                    snd.takeOrders(a0);
                    break;
                case kReverbSite:
                    snd.reverb();
                    break;
                case kVoice:
                    snd.voicePass(a0);
                    break;
                case kInit:
                    v0 = snd.rpcInit(a0);
                    break;
                case kBankASite:
                    v0 = snd.rpcBank(L::kBankA, a0);
                    break;
                default:
                    v0 = snd.rpcBank(L::kBankB, a0);
                    break;
                }
            }
            catch (const Decline &d)
            {
                g_journal.rollback();
                ++site.stats.declined;
                count(site.declines, d.why);
                if (site.loggedDeclines < 8u)
                {
                    ++site.loggedDeclines;
                    std::fprintf(stderr, "[native-audio] %s declined at IOP cycle %llu: %s (0x%X); the module's code runs\n", site.name,
                                 static_cast<unsigned long long>(call.cycle), d.why, d.value);
                }
                return NativeResult::RunOriginal;
            }
            if (shadow)
            {
                const auto &pages = g_journal.pages();
                pending.pages = pages;
                pending.result.resize(pages.size() * Journal::kPage);
                for (size_t i = 0; i < pages.size(); ++i)
                    std::memcpy(pending.result.data() + i * Journal::kPage, call.ram + (static_cast<size_t>(pages[i]) << Journal::kPageBits),
                                Journal::kPage);
                g_journal.rollback();
                pending.spu2 = std::move(spu2);
                pending.v0 = v0;
                pending.base = call.moduleBase;
                pending.sp = call.gpr[29];
                pending.cycle = call.cycle;
                pending.active = true;
                if (site.worker)
                {
                    g_observation.on = true;
                    g_observation.cpu = &call.gpr;
                    g_observation.pcLow = libsd + L::kSdSetParam;
                    g_observation.pcHigh = libsd + L::kSdGetAddr;
                    g_observation.seen.clear();
                }
                return NativeResult::RunOriginal;
            }
            g_journal.clear();
            for (const Spu2Access &access : spu2) // the SPU2 writes in the guest's order, now that nothing can decline
                if (access.write && !call.services->spu2Write16(access.address, access.value))
                    std::fprintf(stderr, "[native-audio] %s: SPU2 write at 0x%08X refused\n", site.name, access.address);
            call.gpr[2] = v0; // the RPC handlers' result (the dispatcher stores it); the worker's loop reads none
            return NativeResult::Done;
        }

        void compare(NativeCall &call, int which)
        {
            Site &site = g_sites[which];
            std::lock_guard<std::mutex> guard(g_mutex);
            Pending &pending = g_pending[which];
            if (!pending.active)
                return;
            pending.active = false;
            std::vector<Spu2Access> seen;
            if (site.worker)
            {
                g_observation.on = false;
                seen = std::move(g_observation.seen);
            }
            const uint8_t *ram = call.ram;
            const uint32_t base = pending.base, sp = pending.sp;
            if (site.worker)
                for (const auto &[from, to] : kForeignInputs)
                    if (std::memcmp(pending.entry.data() + from, ram + base + from, to - from) != 0)
                    {
                        skip(site, "another thread wrote its inputs");
                        return;
                    }
            // the SPU2: the same accesses in the same order; a read that came back different (an envelope that moved
            // between the native's read at the entry and the module's) makes the call no proof either way
            std::string spu2Note;
            if (site.worker)
            {
                const size_t n = std::min(seen.size(), pending.spu2.size());
                for (size_t i = 0; i < n && spu2Note.empty(); ++i)
                {
                    const Spu2Access &a = pending.spu2[i], &o = seen[i];
                    if (a.address != o.address || a.write != o.write || (a.write && a.value != o.value))
                    {
                        char text[96];
                        std::snprintf(text, sizeof text, " SPU2 access %zu: native %s 0x%08X=%04X module %s 0x%08X=%04X;", i,
                                      a.write ? "w" : "r", a.address, a.value, o.write ? "w" : "r", o.address, o.value);
                        spu2Note = text;
                    }
                    else if (!a.write && a.value != o.value)
                    {
                        skip(site, "an SPU2 register read differently (timing)");
                        return;
                    }
                }
                if (spu2Note.empty() && seen.size() != pending.spu2.size())
                    spu2Note = " SPU2 accesses native " + std::to_string(pending.spu2.size()) + " module " + std::to_string(seen.size()) + ";";
            }
            ++site.stats.checked;
            if (!site.worker && call.gpr[2] != pending.v0)
                spu2Note += " v0 native " + std::to_string(pending.v0) + " module " + std::to_string(call.gpr[2]) + ";";
            const auto ignored = [&](uint32_t address)
            {
                if (address < sp && sp - address <= kStackWindow)
                    return true;
                for (const auto &[from, to] : kForeignWords)
                    if (address >= base + from && address < base + to)
                        return true;
                return false;
            };
            struct Run
            {
                uint32_t start, end;
            };
            std::vector<Run> runs;
            uint64_t bytes = 0;
            const auto differ = [&](uint32_t address)
            {
                ++bytes;
                if (!runs.empty() && runs.back().end == address)
                    runs.back().end = address + 1u;
                else
                    runs.push_back(Run{address, address + 1u});
            };
            if (g_pageIndex.size() != (call.ramSize >> Journal::kPageBits))
                g_pageIndex.assign(call.ramSize >> Journal::kPageBits, -1);
            for (size_t i = 0; i < pending.pages.size(); ++i)
            {
                const uint32_t page = pending.pages[i];
                g_pageIndex[page] = static_cast<int32_t>(i);
                const uint32_t start = page << Journal::kPageBits;
                const uint8_t *native = pending.result.data() + i * Journal::kPage;
                if (std::memcmp(native, ram + start, Journal::kPage) == 0)
                    continue;
                for (uint32_t k = 0; k < Journal::kPage; ++k)
                    if (native[k] != ram[start + k] && !ignored(start + k))
                        differ(start + k);
            }
            // the module image outside those pages: the module's code wrote what the native did not
            for (uint32_t off = 0; off < L::kImageSize;)
            {
                const uint32_t address = base + off;
                const uint32_t pageEnd = ((address >> Journal::kPageBits) + 1u) << Journal::kPageBits;
                const uint32_t n = std::min(pageEnd - address, L::kImageSize - off);
                if (g_pageIndex[address >> Journal::kPageBits] < 0 && std::memcmp(pending.entry.data() + off, ram + address, n) != 0)
                    for (uint32_t k = 0; k < n; ++k)
                        if (pending.entry[off + k] != ram[address + k] && !ignored(address + k))
                            differ(address + k);
                off += n;
            }
            std::sort(runs.begin(), runs.end(), [](const Run &a, const Run &c) { return a.start < c.start; });
            if (runs.empty() && spu2Note.empty())
                ++site.stats.matched;
            else
            {
                ++site.stats.mismatches;
                if (site.loggedMismatches < 16u)
                {
                    ++site.loggedMismatches;
                    std::string line = "  IOP cycle " + std::to_string(pending.cycle) + "," + spu2Note + " " + std::to_string(bytes) + " bytes:";
                    for (size_t r = 0; r < runs.size() && r < 6u; ++r)
                    {
                        const uint32_t a = runs[r].start;
                        int nativeByte = -1;
                        if (const int32_t page = g_pageIndex[a >> Journal::kPageBits]; page >= 0)
                            nativeByte = pending.result[static_cast<size_t>(page) * Journal::kPage + (a & (Journal::kPage - 1u))];
                        else if (a >= base && a - base < L::kImageSize)
                            nativeByte = pending.entry[a - base];
                        char text[96];
                        std::snprintf(text, sizeof text, " %s (%u) native %02X module %02X", where(a, base).c_str(), runs[r].end - a,
                                      static_cast<unsigned>(nativeByte & 0xFF), ram[a]);
                        line += text;
                    }
                    if (runs.size() > 6u)
                        line += " ...";
                    line += "\n";
                    site.details += line;
                    std::fprintf(stderr, "[native-audio] %s mismatch:%s", site.name, line.c_str() + 1);
                }
            }
            for (const uint32_t page : pending.pages)
                g_pageIndex[page] = -1;
            iop_report::writeIfDue();
        }

        template <int which>
        NativeResult entry(NativeCall &call)
        {
            return run(call, which);
        }
        template <int which>
        void onReturn(NativeCall &call)
        {
            compare(call, which);
        }
        using EntryFn = NativeResult (*)(NativeCall &);
        using ReturnFn = void (*)(NativeCall &);
        constexpr std::array<std::pair<EntryFn, ReturnFn>, kSites> kFns{{{&entry<kPoll>, &onReturn<kPoll>},
                                                                         {&entry<kStage>, &onReturn<kStage>},
                                                                         {&entry<kTake>, &onReturn<kTake>},
                                                                         {&entry<kReverbSite>, &onReturn<kReverbSite>},
                                                                         {&entry<kVoice>, &onReturn<kVoice>},
                                                                         {&entry<kInit>, &onReturn<kInit>},
                                                                         {&entry<kBankASite>, &onReturn<kBankASite>},
                                                                         {&entry<kBankBSite>, &onReturn<kBankBSite>}}};

        bool shadowing()
        {
            return std::any_of(g_sites.begin(), g_sites.end(), [](const Site &site) { return site.mode == Mode::Shadow; });
        }
        // the shared summary's section (iop_report.h; the caller holds the lock)
        void reportRows(std::FILE *f)
        {
            for (const Site &site : g_sites)
            {
                if (site.mode != Mode::Shadow)
                    continue;
                const Stats &s = site.stats;
                std::fprintf(f, "%s 0x%08X %llu %llu %llu %llu %llu 0 %llu (0 %llu 0) 0 0\n", site.name, site.offset,
                             static_cast<unsigned long long>(s.calls), static_cast<unsigned long long>(s.checked),
                             static_cast<unsigned long long>(s.matched), static_cast<unsigned long long>(s.declined),
                             static_cast<unsigned long long>(s.skipped), static_cast<unsigned long long>(s.mismatches),
                             static_cast<unsigned long long>(s.mismatches));
            }
        }
        void reportNotes(std::FILE *f)
        {
            std::fprintf(f, "# IOP natives (snddrv.irx, native audio step 2): addresses are module offsets; compared over what the "
                            "native wrote and the module image, less the %u bytes below the entry sp, the RPC buffer and the "
                            "other threads' counters, and for the worker's functions every SPU2 access through libsd's "
                            "accessors (address, value, order); skipped = a state load between the entry and the return, "
                            "another thread wrote the function's inputs (command block, bank records, stream channels), or an "
                            "SPU2 register read differently (an envelope moved)\n",
                         kStackWindow);
            for (const Site &site : g_sites)
            {
                for (const auto &[reason, n] : site.declines)
                    std::fprintf(f, "# %s declined %llu x: %s\n", site.name, static_cast<unsigned long long>(n), reason.c_str());
                for (const auto &[reason, n] : site.skips)
                    std::fprintf(f, "# %s skipped %llu x: %s\n", site.name, static_cast<unsigned long long>(n), reason.c_str());
            }
        }
        void reportDetails(std::FILE *f)
        {
            for (const Site &site : g_sites)
                if (!site.details.empty())
                    std::fprintf(f, "\n%s 0x%08X mismatches:\n%s", site.name, site.offset, site.details.c_str());
        }

        Mode parseMode(const char *variable, Mode unset, std::string &text)
        {
            const char *value = std::getenv(variable);
            text = value ? value : "";
            for (char &c : text)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            Mode mode = text.empty() ? unset : text == "live" || text == "1" ? Mode::Live : text == "shadow" ? Mode::Shadow : Mode::Off;
#if defined(KAMITE_RELEASE)
            if (mode == Mode::Shadow)
                mode = Mode::Off;
#endif
            return mode;
        }
        const char *modeName(Mode mode) { return mode == Mode::Live ? "live" : mode == Mode::Shadow ? "shadow" : "off"; }
    }

    void install(const char *output, const char *header, bool replaying)
    {
        std::string text, master;
        // step 2 part 1: unset = live (K's go, Dec 11, after his shadow run of 4f49fe5 (59,154 passes, all matched) and his
        // Twice of 049b31e (ram = the reference on all 70)); KAMITE_NATIVE_AUDIO=0: off
        (void)replaying;
        Mode mode = parseMode("KAMITE_NATIVE_AUDIO_SE", Mode::Live, text);
        if (parseMode("KAMITE_NATIVE_AUDIO", Mode::Live, master) == Mode::Off)
            mode = Mode::Off;
        for (Site &site : g_sites)
            site.mode = mode;
        if (mode == Mode::Off)
        {
            char nbuf[192];
            std::snprintf(nbuf, sizeof(nbuf), "[native-audio] snddrv=off (se=%s master=%s)",
                          text.empty() ? "unset" : text.c_str(), master.empty() ? "unset" : master.c_str());
            std::fprintf(stderr, "%s\n", nbuf);
            godhand_deep_prof_log_note(nbuf);
            return;
        }
        iop_report::setOutput(output, header);
        iop_report::add({&reportRows, &reportNotes, &reportDetails, &shadowing});
        ps2x::iop::NativeModule module;
        module.name = "snddrv (rd9_sound_driver 1.100): worker pass, fno 0 / 3 / 6";
        // words of this build away from the natives' entries (a marker sits there), none under a relocation
        module.signature = {{0x2C10u, 0xAFB3001Cu}, {0x2C14u, 0x00009821u}, {0x3000u, 0xAFB00010u}, {0x3004u, 0x00808021u},
                            {0x3148u, 0x8CA70000u}, {0x314Cu, 0x8CA80004u}, {0x2D60u, 0xAFB20018u}, {0x2D64u, 0x00809021u},
                            {0x0B4Cu, 0xAFB20018u}, {0x0B50u, 0x00009021u}, {0x33A8u, 0xAFB00010u}, {0x0F4Cu, 0x8C850004u},
                            {0x0F54u, 0xAC450028u}, {0x0EFCu, 0xAFB00010u}, {0x3A0Cu, 0x30A7FFFFu}};
        const bool compared = mode == Mode::Shadow;
        for (int i = 0; i < kSites; ++i)
            module.entries.push_back({g_sites[i].offset, kFns[i].first, compared ? kFns[i].second : nullptr, g_sites[i].name});
        if (compared)
            ps2x::iop::setSpu2Observer(&observeSpu2);
        ps2x::iop::registerNativeModule(std::move(module));
        audio::setVoiceOwnerLookup(&voiceOwner); // Gene's voice on the Voices slider; the port's lines on the game's voices
        {
            char nbuf[192];
            std::snprintf(nbuf, sizeof(nbuf), "[native-audio] snddrv=%s (se=%s)",
                          modeName(mode), text.empty() ? "unset" : text.c_str());
            std::fprintf(stderr, "%s\n", nbuf);
            godhand_deep_prof_log_note(nbuf);
        }
    }

    void end()
    {
        if (!std::any_of(g_sites.begin(), g_sites.end(), [](const Site &site) { return site.mode != Mode::Off; }))
            return;
        std::lock_guard<std::mutex> guard(g_mutex);
        iop_report::write();
        for (const Site &site : g_sites)
        {
            const Stats &s = site.stats;
            std::fprintf(stderr, "[native-audio] %s: %llu calls, %llu declined", site.name, static_cast<unsigned long long>(s.calls),
                         static_cast<unsigned long long>(s.declined));
            if (site.mode == Mode::Shadow)
                std::fprintf(stderr, ", %llu compared, %llu matched, %llu mismatched, %llu skipped",
                             static_cast<unsigned long long>(s.checked), static_cast<unsigned long long>(s.matched),
                             static_cast<unsigned long long>(s.mismatches), static_cast<unsigned long long>(s.skipped));
            std::fprintf(stderr, "\n");
        }
    }
}
