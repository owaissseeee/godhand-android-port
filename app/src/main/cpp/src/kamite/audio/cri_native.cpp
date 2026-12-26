// Native audio steps 1a / 1b: CRI's IOP work as IOP natives (cri_native.h). The reference is the audio kit's
// find/S1a_tree.c (1b: S1b_tree.c, S1c_tree.c: register-level C of the module's functions, proven against the original
// words); module offsets are the kit's find/S1a_c.md (section 4 the globals, section 3 the ring vtables). Every guest
// integer is u32 here, as in a register: signed compares, shifts and divisions cast where the guest uses slt / sra / div.

#include "kamite/audio/cri_native.h"
#include "kamite/audio/cri_layout.h"
#include "kamite/audio/iop_guest.h"
#include "kamite/audio/iop_report.h"

#include "ps2x/iop/iop_native.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

extern "C" int godhand_deep_prof_is_active();
extern "C" void godhand_deep_prof_log_note(const char *line);

namespace kamite::audio::cri_native
{
    namespace
    {
        using ps2x::iop::NativeCall;
        using ps2x::iop::NativeResult;
        namespace L = cri_layout;
        using L::Mix;
        using L::Rbf;
        using L::Rcv;
        using L::RingVtable;
        using L::Slot;
        using L::Uni;
        using L::UniNode;

        // ---- cri_adxi.irx (module-relative) ----
        constexpr uint32_t kImageSize = 0x162D0u; // .text .. the end of .bss
        constexpr uint32_t kRcvPass = 0x6398u, kMixer = 0x50ECu, kMainTick = 0x11B4u, kPsmoutPeriod = 0x55F8u, kRpcServer = 0x0720u;
        constexpr uint32_t kSlots = L::kSlot.offset, kSlotSize = L::kSlot.stride, kSlotCount = L::kSlot.count; // PSMSLT
        constexpr uint32_t kPsmNest = L::kPsmLockNest, kPsmResult = L::kPsmLockResult, kPsmSaved = L::kPsmLockSaved; // f_3188 / f_31D4
        constexpr uint32_t kSjNest = L::kSjLockNest, kSjResult = L::kSjLockResult, kSjSaved = L::kSjLockSaved;       // f_69A8 / f_69F4
        constexpr uint32_t kAccumulator = L::kAccumulator; // -> the 256 x s32 mix accumulator (module +0x113D0)
        constexpr uint32_t kIsrFlags = L::kIsrFlags;       // [core]: the ADMA interrupt sets it while the callback runs
        // the module's SIF RPC server buffer (sceSifRegisterRpc at +0x820; the server data follows at +0xEB00): the EE's sync
        // RPCs write their arguments there between IOP batches, so also while the interpreted callback runs (K's run, Dec 9)
        constexpr uint32_t kRpcBuffer = L::kRpcBuffer, kRpcBufferSize = L::kRpcBufferEnd - L::kRpcBuffer;
        // ring functions as the vtables hold them (wrappers: SJ lock, body, unlock)
        constexpr uint32_t kRbfNum = 0x6FA8u, kRbfGet = 0x709Cu, kRbfPut = 0x7330u, kRbfUnget = 0x7524u; // SJRBF
        constexpr uint32_t kUniNum = 0x82A8u, kUniGet = 0x83A8u, kUniPut = 0x8560u, kUniUnget = 0x870Cu; // SJUNI
        constexpr uint32_t kVtGet = RingVtable::get, kVtUnget = RingVtable::unget, kVtPut = RingVtable::put, kVtNum = RingVtable::num;
        constexpr uint32_t kConvCopy = 0xA6D4u, kConv2x = 0xA7C4u; // the only RCV converters this disc starts
        constexpr uint32_t kFree = L::kFree, kData = L::kData;     // ring lines
        constexpr uint32_t kStackWindow = 0x800u; // below the entry $sp: the interpreted frames (the natives keep none)
        constexpr uint32_t kListLimit = 1u << 16; // a ring's node list longer than this is a cycle (the guest would hang)
        constexpr uint32_t kLoopLimit = 1u << 16; // RCV convert iterations (the guest has no progress guard)

        // guest memory, declines and the integer helpers (iop_guest.h)
        using iop_guest::Decline;
        using iop_guest::decline;
        using iop_guest::Journal;
        using iop_guest::load16;
        using iop_guest::load32;
        using iop_guest::Mem;
        using iop_guest::quotient;
        using iop_guest::remainder;
        using iop_guest::s32;
        using iop_guest::store16;
        using iop_guest::store32;
        using iop_guest::u32;

        struct Chunk // {addr, len}: the guest keeps these on its stack
        {
            uint32_t addr = 0u, len = 0u;
        };

        // f_8B90: src split at n bytes into dst1 (the first part) and dst2 (the rest; addr 0 when empty)
        void split(const Chunk &src, uint32_t n, Chunk &dst1, Chunk &dst2)
        {
            dst1 = src;
            dst2.len = dst1.len;
            if (s32(n) < s32(dst1.len))
                dst1.len = n;
            dst2.len -= dst1.len;
            dst2.addr = dst2.len == 0u ? 0u : dst1.addr + dst1.len;
        }

        class Cri
        {
        public:
            Cri(Mem &mem, uint32_t base, uint32_t interruptControl) : m(mem), m_base(base), m_ictrl(interruptControl) {}
            [[nodiscard]] uint32_t interruptControl() const { return m_ictrl; }

            // f_6398: every used PSMSLT, in index order, through f_632C
            void rcvPass()
            {
                for (uint32_t i = 0; i < kSlotCount; ++i)
                {
                    const uint32_t slot = at(kSlots) + i * kSlotSize;
                    if (m.rs8(slot + Slot::used) != 1u)
                        continue;
                    // f_632C(slot)
                    if (m.rs8(slot + Slot::started) != 1u)
                        continue;
                    lock(kPsmNest, kPsmResult, kPsmSaved);
                    execHandle(m.r32(slot + Slot::rcv));
                    unlock(kPsmNest, kPsmResult, kPsmSaved);
                    uint32_t rcv = m.r32(slot + Slot::rcv);
                    if (rcv == 0u)
                        decline("RCV handle 0 (RCV_GetTotalIn)"); // f_B504's report
                    const uint32_t in = m.r32(rcv + Rcv::totalIn);
                    rcv = m.r32(slot + Slot::rcv);
                    m.w32(slot + Slot::totalIn, in);
                    if (rcv == 0u)
                        decline("RCV handle 0 (RCV_GetTotalOut)");
                    m.w32(slot + Slot::totalOut, m.r32(rcv + Rcv::totalOut));
                }
            }

            // f_50EC: the mixer of one core (a0 = its PSMMIX)
            void mixer(uint32_t mix)
            {
                if (mix == 0u || m.rs8(mix + Mix::running) != 1u)
                    return;
                const uint32_t total = m.r32(mix + Mix::total), channels = m.r32(mix + Mix::channels);
                const uint32_t perChannel = quotient(total, channels);
                const uint32_t half = u32(s32(perChannel + (perChannel >> 31)) >> 1);
                const int32_t steps = (s32(half) >= 0 ? s32(half) : s32(half + 0x1FFu)) >> 9;
                const uint32_t room = numData(m.r32(mix + Mix::output), kFree);
                if (s32(room) < s32(half) || steps <= 0)
                    return;
                if (channels == 0u || channels > 2u) // the step's stack arrays and the output pair (+0x90 / +0x94) hold 2
                    decline("PSMMIX channel count", channels);
                for (int32_t i = 0; i < steps; ++i)
                    mixStep(mix);
            }

        private:
            [[nodiscard]] uint32_t at(uint32_t offset) const { return m_base + offset; }

            // f_3188 / f_31D4 (the PSM lock) and f_69A8 / f_69F4 (the SJ lock): a nest count, CpuSuspendIntr at the
            // outermost lock and CpuResumeIntr at the outermost unlock. Our kernel (iop_intrman.cpp ordinals 17 / 18):
            // CpuSuspendIntr writes I_CTRL to *oldstat, clears it and returns 0; CpuResumeIntr sets I_CTRL to oldstat != 0
            // and returns 0. The natives run atomically: only what the guest leaves in RAM is kept, I_CTRL is modelled.
            void lock(uint32_t nest, uint32_t result, uint32_t saved)
            {
                if (m.r32(at(nest)) == 0u)
                {
                    m.w32(at(saved), m_ictrl);
                    m_ictrl = 0u;
                    m.w32(at(result), 0u);
                }
                m.w32(at(nest), m.r32(at(nest)) + 1u);
            }
            void unlock(uint32_t nest, uint32_t result, uint32_t saved)
            {
                const uint32_t count = m.r32(at(nest)) - 1u;
                m.w32(at(nest), count);
                if (m.r32(at(nest)) != 0u || m.r32(at(result)) != 0u)
                    return;
                m_ictrl = m.r32(at(saved)) != 0u ? 1u : 0u;
                m.w32(at(result), 0u);
            }

            // ---- the rings through their vtables (obj+0 -> vtable; S1a_c.md section 3) ----
            uint32_t target(uint32_t sj, uint32_t slot)
            {
                if (sj == 0u)
                    decline("ring handle 0");
                return m.r32(m.r32(sj + L::Rbf::vtable) + slot) - m_base;
            }
            uint32_t numData(uint32_t sj, uint32_t line)
            {
                const uint32_t fn = target(sj, kVtNum);
                if (fn != kRbfNum && fn != kUniNum)
                    decline("GetNumData target", fn);
                lock(kSjNest, kSjResult, kSjSaved);
                const uint32_t n = fn == kRbfNum ? rbfNum(sj, line) : uniNum(sj, line);
                unlock(kSjNest, kSjResult, kSjSaved);
                return n;
            }
            void get(uint32_t sj, uint32_t line, uint32_t request, Chunk &chunk)
            {
                const uint32_t fn = target(sj, kVtGet);
                if (fn != kRbfGet && fn != kUniGet)
                    decline("GetChunk target", fn);
                lock(kSjNest, kSjResult, kSjSaved);
                if (fn == kRbfGet)
                    rbfGet(sj, line, request, chunk);
                else
                    uniGet(sj, line, request, chunk);
                unlock(kSjNest, kSjResult, kSjSaved);
            }
            void put(uint32_t sj, uint32_t line, Chunk &chunk)
            {
                const uint32_t fn = target(sj, kVtPut);
                if (fn != kRbfPut && fn != kUniPut)
                    decline("PutChunk target", fn);
                lock(kSjNest, kSjResult, kSjSaved);
                if (fn == kRbfPut)
                    rbfPut(sj, line, chunk);
                else
                    uniPut(sj, line, chunk);
                unlock(kSjNest, kSjResult, kSjSaved);
            }
            void unget(uint32_t sj, uint32_t line, Chunk &chunk)
            {
                const uint32_t fn = target(sj, kVtUnget);
                if (fn != kRbfUnget && fn != kUniUnget)
                    decline("UngetChunk target", fn);
                lock(kSjNest, kSjResult, kSjSaved);
                if (fn == kRbfUnget)
                    rbfUnget(sj, line, chunk);
                else
                    uniUnget(sj, line, chunk);
                unlock(kSjNest, kSjResult, kSjSaved);
            }

            // ---- SJRBF (0x40 B: +4 valid, +0xC DATA bytes, +0x10 FREE bytes, +0x14 write pos, +0x18 read pos, +0x1C
            // buffer, +0x20 size, +0x24 extra, +0x28..+0x34 counters, +0x38 / +0x3C error callback / argument) ----
            void rbfValid(uint32_t obj)
            {
                if (m.r32(obj + Rbf::valid) == 0u)
                    decline("SJRBF not valid (f_6A88 spins)");
            }
            void rbfError(uint32_t obj) // the error callback: the default one prints and spins
            {
                if (const uint32_t callback = m.r32(obj + Rbf::errorCallback); callback != 0u)
                    decline("SJRBF error callback", callback - m_base);
            }
            uint32_t rbfNum(uint32_t obj, uint32_t line) // f_6FF0
            {
                rbfValid(obj);
                if (line == kData)
                    return m.r32(obj + Rbf::data);
                if (line == kFree)
                    return m.r32(obj + Rbf::free);
                rbfError(obj);
                return 0u;
            }
            void rbfGet(uint32_t obj, uint32_t line, uint32_t request, Chunk &chunk) // f_7100
            {
                rbfValid(obj);
                const uint32_t size = m.r32(obj + Rbf::size);
                if (size == 0u)
                    decline("SJRBF size 0 (f_6A88 spins)");
                uint32_t pos, count, taken;
                if (line == kFree)
                    pos = Rbf::writePos, count = Rbf::free, taken = Rbf::takenFree;
                else if (line == kData)
                    pos = Rbf::readPos, count = Rbf::data, taken = Rbf::takenData;
                else
                {
                    chunk = Chunk{};
                    rbfError(obj);
                    return;
                }
                uint32_t avail = size - m.r32(obj + pos) + m.r32(obj + Rbf::extra);
                const uint32_t have = m.r32(obj + count);
                if (s32(have) < s32(avail))
                    avail = have;
                const uint32_t n = s32(avail) < s32(request) ? avail : request;
                chunk.len = n;
                chunk.addr = m.r32(obj + Rbf::buffer) + m.r32(obj + pos);
                m.w32(obj + pos, remainder(m.r32(obj + pos) + n, m.r32(obj + Rbf::size)));
                m.w32(obj + count, m.r32(obj + count) - n);
                m.w32(obj + taken, m.r32(obj + taken) + n);
            }
            void rbfPut(uint32_t obj, uint32_t line, Chunk &chunk) // f_7384
            {
                rbfValid(obj);
                const uint32_t len = chunk.len;
                if (s32(len) <= 0 || chunk.addr == 0u)
                    return;
                if (line == kData)
                {
                    // a chunk in the first `extra` bytes is mirrored past the end, one crossing the end is copied to
                    // the start: the ring stays linear for its readers
                    {
                        const uint32_t buffer = m.r32(obj + Rbf::buffer), extra = m.r32(obj + Rbf::extra);
                        const uint32_t offset = chunk.addr - buffer;
                        if (s32(offset) < s32(extra))
                        {
                            uint32_t n = extra - offset;
                            if (s32(len) < s32(n))
                                n = len;
                            copyGuest(buffer + m.r32(obj + Rbf::size) + offset, chunk.addr, n);
                        }
                    }
                    {
                        const uint32_t buffer = m.r32(obj + Rbf::buffer), clen = chunk.len, size = m.r32(obj + Rbf::size);
                        const uint32_t end = chunk.addr - buffer + clen;
                        if (s32(size) < s32(end))
                        {
                            uint32_t n = end - size;
                            if (s32(clen) < s32(n))
                                n = clen;
                            copyGuest(buffer, buffer + (end - n), n);
                        }
                    }
                    m.w32(obj + Rbf::data, m.r32(obj + Rbf::data) + chunk.len);
                    m.w32(obj + Rbf::putData, m.r32(obj + Rbf::putData) + chunk.len);
                }
                else if (line == kFree)
                {
                    m.w32(obj + Rbf::free, m.r32(obj + Rbf::free) + len);
                    m.w32(obj + Rbf::putFree, m.r32(obj + Rbf::putFree) + chunk.len);
                }
                else
                {
                    chunk = Chunk{};
                    rbfError(obj);
                }
            }
            void rbfUnget(uint32_t obj, uint32_t line, Chunk &chunk) // f_7578
            {
                rbfValid(obj);
                const uint32_t size = m.r32(obj + Rbf::size);
                if (size == 0u)
                    decline("SJRBF size 0 (f_6A88 spins)");
                const uint32_t len = chunk.len;
                if (s32(len) <= 0 || chunk.addr == 0u)
                    return;
                uint32_t pos, count, taken;
                if (line == kFree)
                    pos = Rbf::writePos, count = Rbf::free, taken = Rbf::takenFree;
                else if (line == kData)
                    pos = Rbf::readPos, count = Rbf::data, taken = Rbf::takenData;
                else
                {
                    chunk = Chunk{};
                    rbfError(obj);
                    return;
                }
                // the chunk must end where the position stands: the position steps back over it
                const uint32_t back = remainder(m.r32(obj + pos) + size - len, size);
                const uint32_t where = remainder(chunk.addr - m.r32(obj + Rbf::buffer), size);
                if (back == where)
                {
                    m.w32(obj + pos, back);
                    m.w32(obj + count, m.r32(obj + count) + chunk.len);
                }
                else
                    rbfError(obj);
                m.w32(obj + taken, m.r32(obj + taken) - chunk.len);
            }

            // ---- SJUNI (0x30 B: +4 valid (byte), +5 merge (byte), +0x14 free node list, +0x18 + 4 * line the lines'
            // node lists, +0x28 / +0x2C error callback / argument; node 16 B: next, -, addr +8, len +0xC) ----
            void uniValid(uint32_t obj)
            {
                if (m.rs8(obj + Uni::valid) == 0u)
                    decline("SJUNI not valid (f_7D28 spins)");
            }
            void uniError(uint32_t obj)
            {
                if (const uint32_t callback = m.r32(obj + Uni::errorCallback); callback != 0u)
                    decline("SJUNI error callback", callback - m_base);
            }
            uint32_t uniNum(uint32_t obj, uint32_t line) // f_82F0
            {
                uniValid(obj);
                if (line >= 4u)
                {
                    uniError(obj);
                    return 0u;
                }
                uint32_t total = 0u, steps = 0u;
                for (uint32_t node = m.r32(obj + Uni::lines + line * 4u); node != 0u; node = m.r32(node + UniNode::next))
                {
                    if (++steps > kListLimit)
                        decline("SJUNI list cycle");
                    total += m.r32(node + UniNode::len);
                }
                return total;
            }
            void uniGet(uint32_t obj, uint32_t line, uint32_t request, Chunk &chunk) // f_840C
            {
                uniValid(obj);
                if (line >= 4u)
                {
                    uniError(obj);
                    chunk = Chunk{};
                    return;
                }
                const uint32_t head = obj + Uni::lines + line * 4u;
                const uint32_t node = m.r32(head);
                if (node == 0u)
                {
                    chunk = Chunk{};
                    return;
                }
                const Chunk first{m.r32(node + UniNode::addr), m.r32(node + UniNode::len)};
                if (s32(request) < s32(first.len))
                {
                    if (m.rs8(obj + Uni::merge) != 1u)
                    {
                        chunk = Chunk{};
                        return;
                    }
                    Chunk rest;
                    split(first, request, chunk, rest);
                    m.w32(node + UniNode::addr, rest.addr);
                    m.w32(node + UniNode::len, rest.len);
                    return;
                }
                chunk = first;
                m.w32(head, m.r32(node + UniNode::next));
                m.w32(node + UniNode::next, m.r32(obj + Uni::freeNodes));
                m.w32(obj + Uni::freeNodes, node);
            }
            void uniPut(uint32_t obj, uint32_t line, Chunk &chunk) // f_85B4: to the line's tail (merged if contiguous)
            {
                uniValid(obj);
                if (line >= 4u)
                {
                    uniError(obj);
                    return;
                }
                if (s32(chunk.len) <= 0 || chunk.addr == 0u)
                    return;
                uint32_t link = obj + Uni::lines + line * 4u, tail = 0u, steps = 0u;
                if (m.r32(link) != 0u)
                {
                    do
                    {
                        if (++steps > kListLimit)
                            decline("SJUNI list cycle");
                        tail = m.r32(link);
                        link = tail;
                    } while (m.r32(tail + UniNode::next) != 0u);
                }
                if (m.rs8(obj + Uni::merge) == 1u && tail != 0u)
                {
                    const uint32_t tailLen = m.r32(tail + UniNode::len);
                    if (m.r32(tail + UniNode::addr) + tailLen == chunk.addr)
                    {
                        m.w32(tail + UniNode::len, tailLen + chunk.len);
                        return;
                    }
                }
                const uint32_t node = m.r32(obj + Uni::freeNodes);
                if (node == 0u)
                {
                    uniError(obj);
                    return;
                }
                m.w32(obj + Uni::freeNodes, m.r32(node + UniNode::next));
                m.w32(node + UniNode::next, 0u);
                m.w32(node + UniNode::addr, chunk.addr);
                m.w32(node + UniNode::len, chunk.len);
                m.w32(link, node);
            }
            void uniUnget(uint32_t obj, uint32_t line, Chunk &chunk) // f_8760: back to the line's head (merged if contiguous)
            {
                uniValid(obj);
                if (line >= 4u)
                {
                    uniError(obj);
                    return;
                }
                const uint32_t len = chunk.len, addr = chunk.addr;
                if (s32(len) <= 0 || addr == 0u)
                    return;
                const uint32_t headLink = obj + Uni::lines + line * 4u;
                const uint32_t head = m.r32(headLink);
                if (m.rs8(obj + Uni::merge) == 1u && head != 0u && addr + len == m.r32(head + UniNode::addr))
                {
                    const uint32_t headLen = m.r32(head + UniNode::len);
                    m.w32(head + UniNode::addr, addr);
                    m.w32(head + UniNode::len, headLen + chunk.len);
                    return;
                }
                const uint32_t node = m.r32(obj + Uni::freeNodes);
                if (node == 0u)
                {
                    uniError(obj);
                    return;
                }
                m.w32(obj + Uni::freeNodes, m.r32(node + UniNode::next));
                m.w32(node + UniNode::next, 0u);
                m.w32(node + UniNode::addr, chunk.addr);
                m.w32(node + UniNode::len, chunk.len);
                m.w32(node + UniNode::next, m.r32(headLink));
                m.w32(headLink, node);
            }

            // ---- sysclib memcpy / memset as our kernel runs them (iop_sysclib.cpp: byte by byte, forward) ----
            void copyGuest(uint32_t to, uint32_t from, uint32_t bytes)
            {
                if (bytes == 0u)
                    return;
                const uint8_t *src = m.readSpan(from, bytes, 1u);
                uint8_t *dst = m.writeSpan(to, bytes, 1u);
                if (!Mem::overlap(to, bytes, from, bytes))
                    std::memcpy(dst, src, bytes);
                else
                    for (uint32_t i = 0; i < bytes; ++i)
                        dst[i] = src[i];
            }
            void fillGuest(uint32_t to, uint32_t value, uint32_t bytes)
            {
                if (bytes == 0u)
                    return;
                std::memset(m.writeSpan(to, bytes, 1u), static_cast<int>(value & 0xFFu), bytes);
            }

            // ---- the RCV pass ----
            void execHandle(uint32_t rcv) // f_A17C
            {
                if (rcv == 0u)
                    decline("RCV handle 0 (RCV_ExecHndl)");
                if (m.r32(rcv + Rcv::started) == 1u)
                    convert(rcv);
            }
            // f_A1C4: as much input as the output ring has room for (min 0x20, max 0x200 samples), chunk by chunk
            void convert(uint32_t rcv)
            {
                const uint32_t samplesIn = u32(s32(numData(m.r32(rcv + Rcv::input), kData)) >> 1);
                if (s32(samplesIn) <= 0)
                    return;
                const uint32_t room = u32(s32(numData(m.r32(rcv + Rcv::output), kFree)) >> 1);
                if (s32(room) <= 0)
                    return;
                const uint32_t mult = m.r32(rcv + Rcv::mult);
                uint32_t want = static_cast<uint32_t>(static_cast<int64_t>(s32(samplesIn)) * s32(mult));
                if (s32(room) < s32(want))
                    want = room;
                if (s32(want) < s32(m.r32(rcv + Rcv::least)))
                    return;
                if (const uint32_t most = m.r32(rcv + Rcv::most); s32(most) < s32(want))
                    want = most;
                const uint32_t inWant = quotient(want, mult) + 1u;
                if (s32(want) <= 0)
                    return;
                uint32_t used = 0u, made = 0u, loops = 0u;
                do
                {
                    if (++loops > kLoopLimit)
                        decline("RCV convert makes no progress");
                    Chunk in, out, rest;
                    get(m.r32(rcv + Rcv::input), kData, (inWant - used) << 1, in);
                    get(m.r32(rcv + Rcv::output), kFree, (want - made) << 1, out);
                    uint32_t countIn = u32(s32(in.len) >> 1), countOut = u32(s32(out.len) >> 1);
                    const uint32_t converter = m.r32(rcv + Rcv::converter) - m_base;
                    if (converter == kConvCopy)
                        convertCopy(rcv, in.addr, countIn, out.addr, countOut);
                    else if (converter == kConv2x)
                        convert2x(rcv, in.addr, countIn, out.addr, countOut);
                    else
                        decline("RCV converter", converter);
                    split(in, countIn << 1, in, rest);
                    put(m.r32(rcv + Rcv::input), kFree, in);
                    unget(m.r32(rcv + Rcv::input), kData, rest);
                    split(out, countOut << 1, out, rest);
                    put(m.r32(rcv + Rcv::output), kData, out);
                    unget(m.r32(rcv + Rcv::output), kFree, rest);
                    used += countIn;
                    made += countOut;
                } while (s32(made) < s32(want));
            }
            // f_A6D4 (48k -> 48k): n = min(in, out); copies whole 64-byte blocks but reports n. Its do-while wraps for
            // n < 32 (a run over all memory): the module never gets there (A1C4's 0x20 minimum, the EE's 0x40-byte feeds).
            void convertCopy(uint32_t rcv, uint32_t in, uint32_t &countIn, uint32_t out, uint32_t &countOut)
            {
                uint32_t n;
                if (s32(countIn) < s32(countOut))
                    countOut = n = countIn;
                else
                    countIn = n = countOut;
                if (s32(n) < 32)
                    decline("copy converter under 32 samples", n);
                const uint32_t bytes = ((n << 1) >> 6) << 6;
                if (Mem::overlap(in, bytes, out, bytes))
                    decline("copy converter overlap");
                const uint8_t *src = m.readSpan(in, bytes, 4u);
                std::memcpy(m.writeSpan(out, bytes, 4u), src, bytes);
                const uint32_t totalIn = m.r32(rcv + Rcv::totalIn), totalOut = m.r32(rcv + Rcv::totalOut);
                m.w32(rcv + Rcv::totalIn, totalIn + n);
                m.w32(rcv + Rcv::totalOut, totalOut + n);
            }
            // f_A7C4 (24k -> 48k): each input sample x after prev gives (prev + x) >> 1, x; a half pair left over at the
            // end of the output carries into the next call (+0x14 flag, +0x18 the last sample).
            void convert2x(uint32_t rcv, uint32_t in, uint32_t &countIn, uint32_t out, uint32_t &countOut)
            {
                const uint32_t flag = m.r32(rcv + Rcv::half);
                const uint32_t room = countOut - flag;
                uint32_t pairs = u32(s32(room) >> 1);
                if (const uint32_t inputs = countIn - 1u; s32(inputs) < s32(pairs))
                    pairs = inputs;
                if (s32(pairs) < 0)
                    decline("2x converter with no input"); // its end pointer lies behind the start: a run over all memory
                uint32_t prev = m.r32(rcv + Rcv::last);
                const bool odd = (room & 1u) != 0u;
                const uint32_t readCount = pairs + (odd ? 1u : 0u);
                const uint32_t writeCount = (flag != 0u ? 1u : 0u) + pairs * 2u + (odd ? 1u : 0u);
                if (Mem::overlap(in, readCount * 2u, out, writeCount * 2u))
                    decline("2x converter overlap");
                const uint8_t *src = m.readSpan(in, readCount * 2u, 2u);
                uint8_t *dst = m.writeSpan(out, writeCount * 2u, 2u);
                uint32_t made = pairs << 1, carry = flag;
                if (flag != 0u)
                {
                    store16(dst, prev);
                    dst += 2;
                    made += 1u;
                    carry = 0u;
                }
                for (uint32_t i = 0; i < pairs; ++i)
                {
                    const auto x = u32(static_cast<int16_t>(load16(src + i * 2u)));
                    store16(dst, u32(s32(prev + x) >> 1));
                    store16(dst + 2, x);
                    dst += 4;
                    prev = x;
                }
                uint32_t used = pairs;
                if (odd)
                {
                    made += 1u;
                    carry = 1u;
                    const auto x = u32(static_cast<int16_t>(load16(src + pairs * 2u)));
                    used += 1u;
                    store16(dst, u32(s32(prev + x) >> 1));
                    prev = x;
                }
                const uint32_t totalIn = m.r32(rcv + Rcv::totalIn), totalOut = m.r32(rcv + Rcv::totalOut);
                m.w32(rcv + Rcv::half, carry);
                m.w32(rcv + Rcv::last, prev);
                m.w32(rcv + Rcv::totalIn, totalIn + used);
                m.w32(rcv + Rcv::totalOut, totalOut + made);
                countIn = used;
                countOut = made;
            }

            // ---- the mixer step (f_33B4): 256 samples of each slot with a full 0x200-byte chunk ----
            void mixStep(uint32_t mix)
            {
                struct Active
                {
                    uint32_t ring;
                    Chunk chunk;
                    std::array<uint32_t, 2> gain;
                };
                std::array<Active, 32> active;
                uint32_t count = 0u;
                for (uint32_t slot = 0; slot < 32u; ++slot)
                {
                    const uint32_t ring = m.r32(mix + Mix::ring + slot * 4u);
                    if (ring == 0u)
                        continue;
                    Chunk chunk;
                    get(ring, kData, 0x200u, chunk);
                    if (s32(chunk.len) < 512)
                    {
                        unget(m.r32(mix + Mix::ring + slot * 4u), kData, chunk);
                        continue;
                    }
                    Active &a = active[count];
                    a.ring = m.r32(mix + Mix::ring + slot * 4u);
                    a.chunk = chunk;
                    for (uint32_t ch = 0; s32(ch) < s32(m.r32(mix + Mix::channels)); ++ch)
                    {
                        if (ch >= 2u)
                            decline("PSMMIX channel count");
                        a.gain[ch] = m.r32(mix + Mix::gain + slot * 8u + ch * 4u);
                    }
                    ++count;
                }
                if (count == 0u)
                {
                    // nothing to play: silence into each output
                    for (uint32_t ch = 0; s32(ch) < s32(m.r32(mix + Mix::channels)); ++ch)
                    {
                        Chunk out;
                        get(m.r32(mix + Mix::output + ch * 4u), kFree, 0x200u, out);
                        fillGuest(out.addr, 0u, out.len);
                        put(m.r32(mix + Mix::output + ch * 4u), kData, out);
                    }
                    return;
                }
                if ((m.r32(mix + Mix::used) & 0xFFFF0000u) == 0x01000000u) // Mix::core 0 with Mix::digital 1
                {
                    if (count == 1u)
                    {
                        Chunk out;
                        get(m.r32(mix + Mix::output), kFree, 0x200u, out);
                        copyGuest(out.addr, active[0].chunk.addr, out.len);
                        put(m.r32(mix + Mix::output), kData, out);
                        get(m.r32(mix + Mix::output + 4u), kFree, 0x200u, out);
                        fillGuest(out.addr, 0u, out.len);
                        put(m.r32(mix + Mix::output + 4u), kData, out);
                    }
                    else
                        std::fprintf(stderr, "Multiple streams are output from CORE0(DIGITAL OUT).\n"); // the module's printf
                }
                else
                {
                    for (uint32_t ch = 0; s32(ch) < s32(m.r32(mix + Mix::channels)); ++ch)
                    {
                        if (ch >= 2u)
                            decline("PSMMIX channel count");
                        for (uint32_t k = 0; k < count; ++k)
                            accumulate(m.r32(at(kAccumulator)), active[k].chunk.addr, active[k].gain[ch], k == 0u);
                        Chunk out;
                        get(m.r32(mix + Mix::output + ch * 4u), kFree, 0x200u, out);
                        clampOut(out.addr, m.r32(at(kAccumulator)));
                        put(m.r32(mix + Mix::output + ch * 4u), kData, out);
                    }
                }
                for (uint32_t k = 0; k < count; ++k)
                    put(active[k].ring, kFree, active[k].chunk);
            }
            // one slot into the accumulator: gain 0xFF = the sample, else (s * gain) >> 8 (the module's 0x80 / 0x40 / 0
            // classes are the same numbers); the first slot assigns, the others add (a gain of 0 adds nothing).
            void accumulate(uint32_t acc, uint32_t in, uint32_t gain, bool first)
            {
                if (!first && gain == 0u)
                    return;
                uint8_t *sum = m.writeSpan(acc, 1024u, 4u);
                if (first && gain == 0u)
                {
                    std::memset(sum, 0, 1024u);
                    return;
                }
                if (Mem::overlap(acc, 1024u, in, 512u))
                    decline("mixer accumulator overlap");
                const uint8_t *src = m.readSpan(in, 512u, 2u);
                const auto g = s32(gain);
                for (uint32_t i = 0; i < 256u; ++i)
                {
                    const int32_t s = static_cast<int16_t>(load16(src + i * 2u));
                    const uint32_t term = gain == 0xFFu ? u32(s) : u32(s32(static_cast<uint32_t>(static_cast<int64_t>(s) * g)) >> 8);
                    store32(sum + i * 4u, first ? term : load32(sum + i * 4u) + term);
                }
            }
            void clampOut(uint32_t out, uint32_t acc)
            {
                if (Mem::overlap(acc, 1024u, out, 512u))
                    decline("mixer output overlap");
                const uint8_t *sum = m.readSpan(acc, 1024u, 4u);
                uint8_t *dst = m.writeSpan(out, 512u, 2u);
                for (uint32_t i = 0; i < 256u; ++i)
                {
                    const int32_t v = s32(load32(sum + i * 4u));
                    store16(dst + i * 2u, u32(v > 0x7FFF ? 0x7FFF : v < -32767 ? -32767 : v));
                }
            }

        private:
#include "kamite/audio/cri_psm.inc"
#include "kamite/audio/cri_tick.inc"
#include "kamite/audio/cri_psmout.inc"
#include "kamite/audio/cri_rpc.inc"

            Mem &m;
            uint32_t m_base;
            uint32_t m_ictrl;
        };

        // ---- switch, statistics, the shadow ----
        enum class Mode
        {
            Off,
            Live,
            Shadow, // compared over the native's pages and the module image
        };

        struct Stats
        {
            uint64_t calls = 0, checked = 0, matched = 0, declined = 0, skipped = 0, mismatches = 0;
        };
        struct Site
        {
            const char *name;
            uint32_t offset;
            Mode mode;
            Stats stats;
            std::string details; // the first mismatches (the summary)
            uint32_t loggedDeclines = 0, loggedMismatches = 0;
            std::vector<std::pair<std::string, uint64_t>> reasons; // declines by reason
        };
        enum
        {
            kSiteRcv,
            kSiteMixer,
            kSiteTick,
            kSitePsmout,
            kSiteRpc,
        };

        struct DmaCopy // one SIF DMA transfer: where from, where to, its bytes
        {
            uint32_t source = 0u, destination = 0u;
            std::vector<uint8_t> bytes;
        };

        struct Pending // a shadowed call between its entry and its return
        {
            bool active = false;
            uint32_t base = 0u, sp = 0u;
            uint64_t cycle = 0u;
            std::vector<uint32_t> pages;  // what the native wrote, 128-byte pages
            std::vector<uint8_t> result;  // those pages as the native left them
            std::vector<uint8_t> entry;   // the module image at the entry
            std::vector<DmaCopy> dma;     // the main tick: the replies the native would send
            std::vector<uint32_t> dmaIds; // ... and where their ids are kept
            uint64_t psmoutCalls = 0u;    // the main tick: the PSMOUT side's calls at the entry (see compare)
            uint64_t tickCalls = 0u;      // the PSMOUT period: the main tick's calls at the entry (see compare)
            uint64_t rpcCalls = 0u;       // the main tick / PSMOUT period: the RPC server's calls at the entry
            uint32_t buffer = 0u;         // the RPC server: its argument buffer (the reply)
        };

        std::mutex &g_mutex = iop_report::lock(); // the stats: written on the IOP thread, read at exit (shared, iop_report.h)
        std::array<Site, 5> g_sites{{{"cri_rcv_pass", kRcvPass, Mode::Off, {}, {}, 0, 0, {}},
                                     {"cri_mixer", kMixer, Mode::Off, {}, {}, 0, 0, {}},
                                     {"cri_main_tick", kMainTick, Mode::Off, {}, {}, 0, 0, {}},
                                     {"cri_psmout_period", kPsmoutPeriod, Mode::Off, {}, {}, 0, 0, {}},
                                     {"cri_rpc_server", kRpcServer, Mode::Off, {}, {}, 0, 0, {}}}};
        Journal g_journal;
        std::array<Pending, 5> g_pending;
        uint64_t g_rpcPassed = 0u; // RPC server calls left to the module's code (0x40C..0x40F: kernel / libsd)
        // the PSMOUT side's calls (the period's, or the callback's natives when the period runs interpreted)
        uint64_t psmoutSideCalls()
        {
            return g_sites[kSiteRcv].stats.calls + g_sites[kSiteMixer].stats.calls + g_sites[kSitePsmout].stats.calls;
        }
        // the module's own sceSifSetDma transfers while a shadowed main tick runs interpreted (iop_native.h observer)
        bool g_observing = false;
        std::vector<DmaCopy> g_observed;
        std::vector<int32_t> g_pageIndex; // page -> index into Pending::pages during a compare

        bool shadowing()
        {
            return std::any_of(g_sites.begin(), g_sites.end(), [](const Site &site) { return site.mode == Mode::Shadow; });
        }
        bool anyOn()
        {
            return std::any_of(g_sites.begin(), g_sites.end(), [](const Site &site) { return site.mode != Mode::Off; });
        }

        void observeDma(uint32_t source, uint32_t destination, const uint8_t *bytes, uint32_t size)
        {
            std::lock_guard<std::mutex> guard(g_mutex);
            if (g_observing)
                g_observed.push_back(DmaCopy{source, destination, std::vector<uint8_t>(bytes, bytes + size)});
        }

        std::string where(uint32_t address, uint32_t base)
        {
            char text[32];
            if (address >= base && address - base < kImageSize)
                std::snprintf(text, sizeof text, "+0x%X", address - base);
            else
                std::snprintf(text, sizeof text, "0x%06X", address);
            return text;
        }

        void countDecline(Site &site, const Decline &d, const NativeCall &call)
        {
            ++site.stats.declined;
            std::string reason = d.why;
            auto it = std::find_if(site.reasons.begin(), site.reasons.end(), [&](const auto &r) { return r.first == reason; });
            if (it == site.reasons.end())
                site.reasons.emplace_back(reason, 1u);
            else
                ++it->second;
            if (site.loggedDeclines < 8u)
            {
                ++site.loggedDeclines;
                std::fprintf(stderr, "[native-audio] %s declined at IOP cycle %llu: %s (0x%X); the module's code runs\n", site.name,
                             static_cast<unsigned long long>(call.cycle), d.why, d.value);
            }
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
            std::fprintf(f, "# IOP natives (cri_adxi.irx, native audio steps 1a / 1b): addresses are module offsets; compared over "
                            "what the native wrote and the module image, less the %u bytes below the entry sp, the ADMA "
                            "interrupt's flags (+0x%X, 8 bytes) and the RPC server's buffer (+0x%X, 0x%X bytes: the EE's "
                            "sync RPCs; the RPC server's own compare keeps it: its reply), and for the main tick every SIF DMA "
                            "reply (bytes and id); skipped = a state load between the entry and the return, or the PSMOUT "
                            "side ran inside the main tick or the main tick inside the PSMOUT period, or either inside the "
                            "RPC server or it inside them\n",
                         kStackWindow, kIsrFlags, kRpcBuffer, kRpcBufferSize);
            if (g_sites[kSiteRpc].mode == Mode::Shadow)
                std::fprintf(f, "# cri_rpc_server left %llu calls to the module's own handlers (0x40C..0x40F: kernel / libsd)\n",
                             static_cast<unsigned long long>(g_rpcPassed));
            for (const Site &site : g_sites)
                for (const auto &[reason, count] : site.reasons)
                    std::fprintf(f, "# %s declined %llu x: %s\n", site.name, static_cast<unsigned long long>(count), reason.c_str());
        }
        void reportDetails(std::FILE *f)
        {
            for (const Site &site : g_sites)
                if (!site.details.empty())
                    std::fprintf(f, "\n%s 0x%08X mismatches:\n%s", site.name, site.offset, site.details.c_str());
        }

        NativeResult run(NativeCall &call, int which)
        {
            Site &site = g_sites[which];
            std::lock_guard<std::mutex> guard(g_mutex);
            if (which == kSiteRpc) // a handler the natives leave to the module: its code runs, not counted
            {
                g_journal.attach(call.ram, call.ramSize);
                Mem mem(call.ram, call.ramSize, g_journal);
                Cri cri(mem, call.moduleBase, call.interruptControl);
                bool native = false;
                try
                {
                    native = cri.rpcNative(call.gpr[4]);
                }
                catch (const Decline &)
                {
                }
                if (!native)
                {
                    ++g_rpcPassed;
                    static uint32_t s_rpcLogsLeft = 64u;
                    if (s_rpcLogsLeft != 0u && godhand_deep_prof_is_active() != 0)
                    {
                        --s_rpcLogsLeft;
                        char nbuf[160];
                        std::snprintf(nbuf, sizeof(nbuf), "[cri-diag] RPC passthrough fno=0x%x cycle=%llu",
                                      call.gpr[4], static_cast<unsigned long long>(call.cycle));
                        std::fprintf(stderr, "%s\n", nbuf);
                        godhand_deep_prof_log_note(nbuf);
                    }
                    return NativeResult::RunOriginal;
                }
            }
            ++site.stats.calls;
            g_journal.attach(call.ram, call.ramSize);
            Pending &pending = g_pending[which];
            const bool shadow = site.mode == Mode::Shadow;
            if (shadow)
            {
                if (pending.active) // its return never came (a state load in between)
                {
                    ++site.stats.skipped;
                    pending.active = false;
                }
                if (call.moduleBase > call.ramSize - kImageSize) // an image past RAM's end: nothing to compare
                {
                    ++site.stats.skipped;
                    return NativeResult::RunOriginal;
                }
                pending.entry.assign(call.ram + call.moduleBase, call.ram + call.moduleBase + kImageSize);
            }
            Mem mem(call.ram, call.ramSize, g_journal);
            Cri cri(mem, call.moduleBase, call.interruptControl);
            Cri::DmaPlan plan;
            plan.services = call.services;
            plan.nextId = call.services != nullptr ? call.services->sifNextDmaId() : 1u;
            cri.setDmaPlan(&plan);
            try
            {
                if (which == kSiteRcv)
                    cri.rcvPass();
                else if (which == kSiteMixer)
                    cri.mixer(call.gpr[4]);
                else if (which == kSiteTick)
                    cri.mainTick();
                else if (which == kSitePsmout)
                    cri.psmoutPeriod(call.gpr[4]);
                else
                    pending.buffer = cri.rpcServer(call.gpr[4], call.gpr[5]);
                if (cri.interruptControl() != call.interruptControl)
                    decline("locks left unbalanced", cri.interruptControl());
            }
            catch (const Decline &d)
            {
                g_journal.rollback();
                countDecline(site, d, call);
                return NativeResult::RunOriginal;
            }
            if (shadow)
            {
                // the replies the native would send, as sceSifSetDma would copy them now
                pending.dma.clear();
                pending.dmaIds.clear();
                for (const auto &request : plan.requests)
                {
                    uint32_t words[3];
                    std::memcpy(words, call.ram + (request.descriptor & (call.ramSize - 1u)), sizeof words);
                    const uint32_t from = words[0] & (call.ramSize - 1u), size = words[2];
                    DmaCopy copy{words[0], words[1], {}};
                    if (from <= call.ramSize && size <= call.ramSize - from)
                        copy.bytes.assign(call.ram + from, call.ram + from + size);
                    pending.dma.push_back(std::move(copy));
                    pending.dmaIds.push_back(request.channel + L::Dtx::dmaId);
                }
                if (which == kSiteTick)
                {
                    g_observed.clear();
                    g_observing = true;
                    pending.psmoutCalls = psmoutSideCalls();
                }
                if (which == kSitePsmout || which == kSiteRpc)
                    pending.tickCalls = g_sites[kSiteTick].stats.calls;
                if (which == kSiteRpc)
                    pending.psmoutCalls = psmoutSideCalls();
                pending.rpcCalls = g_sites[kSiteRpc].stats.calls;
                // keep what the native wrote, put the entry state back: the module's code runs on it, then compare
                const auto &pages = g_journal.pages();
                pending.pages = pages;
                pending.result.resize(pages.size() * Journal::kPage);
                for (size_t i = 0; i < pages.size(); ++i)
                    std::memcpy(pending.result.data() + i * Journal::kPage,
                                call.ram + (static_cast<size_t>(pages[i]) << Journal::kPageBits), Journal::kPage);
                g_journal.rollback();
                pending.active = true;
                pending.base = call.moduleBase;
                pending.sp = call.gpr[29];
                pending.cycle = call.cycle;
                return NativeResult::RunOriginal;
            }
            g_journal.clear();
            // the main tick's replies, now that nothing can decline: sceSifSetDma as the module calls it
            for (const auto &request : plan.requests)
            {
                const uint32_t id = call.services->sifSetDma(request.descriptor, 1u);
                if (id != request.id)
                {
                    std::fprintf(stderr, "[native-audio] cri_main_tick: sceSifSetDma gave id %u, planned %u\n", id, request.id);
                    std::memcpy(call.ram + ((request.channel + L::Dtx::dmaId) & (call.ramSize - 1u)), &id, 4u);
                }
            }
            call.gpr[2] = 0u; // $v0: no caller reads it (f_2030 calls f_2028 next; f_06F4's caller waits for the vblank;
                              // the PSMOUT thread's loop waits on its semaphore)
            if (which == kSiteRpc)
                call.gpr[2] = pending.buffer; // the RPC server's result: where the reply is (its argument buffer)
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
            ++site.stats.checked;
            const uint8_t *ram = call.ram;
            const uint32_t base = pending.base, sp = pending.sp;
            // the main tick: the module's replies against the native's (in order); a transfer of someone else's in
            // between (an interrupt's) moves the ids, which are then left out of the compare
            std::string dmaNote;
            bool foreignDma = false;
            if (which == kSiteTick)
            {
                g_observing = false;
                // the PSMOUT thread ran inside the interpreted tick (an ADMA interrupt between its locked parts): the
                // module then saw rings the native did not, so this call proves nothing either way
                if (psmoutSideCalls() != pending.psmoutCalls)
                {
                    --site.stats.checked;
                    ++site.stats.skipped;
                    g_observed.clear();
                    return;
                }
                size_t k = 0;
                for (const DmaCopy &seen : g_observed)
                {
                    const bool ours = k < pending.dma.size() && seen.source == pending.dma[k].source &&
                                      seen.destination == pending.dma[k].destination;
                    if (!ours)
                    {
                        foreignDma = true;
                        continue;
                    }
                    if (seen.bytes != pending.dma[k].bytes && dmaNote.empty())
                        dmaNote = " reply " + std::to_string(k) + " bytes differ;";
                    ++k;
                }
                if (k != pending.dma.size())
                    dmaNote += " replies native " + std::to_string(pending.dma.size()) + " module " + std::to_string(k) + ";";
                g_observed.clear();
            }
            // the main tick ran inside the interpreted period (the main thread has the PSMOUT thread's priority, 39:
            // an interrupt between the period's locked parts can hand it the CPU): the same, the other way round
            if (which == kSitePsmout && g_sites[kSiteTick].stats.calls != pending.tickCalls)
            {
                --site.stats.checked;
                ++site.stats.skipped;
                return;
            }
            // the RPC server: the main thread or the PSMOUT side ran while its interpreted handler did (its call thread can
            // be preempted outside the handler's locks); and any site with an RPC native inside it: the same
            if ((which == kSiteRpc && (g_sites[kSiteTick].stats.calls != pending.tickCalls || psmoutSideCalls() != pending.psmoutCalls)) ||
                (which != kSiteRpc && g_sites[kSiteRpc].stats.calls != pending.rpcCalls))
            {
                --site.stats.checked;
                ++site.stats.skipped;
                if (which == kSiteTick)
                    g_observed.clear();
                return;
            }
            const auto ignored = [&](uint32_t address)
            {
                if (foreignDma)
                    for (const uint32_t id : pending.dmaIds)
                        if (address >= id && address < id + 4u)
                            return true;
                return (address < sp && sp - address <= kStackWindow) ||
                       (address >= base + kIsrFlags && address < base + kIsrFlags + 8u) ||
                       (which != kSiteRpc && address >= base + kRpcBuffer && address < base + kRpcBuffer + kRpcBufferSize);
            };
            // the differing bytes, as runs of addresses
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
                for (uint32_t b = 0; b < Journal::kPage; ++b)
                    if (native[b] != ram[start + b] && !ignored(start + b))
                        differ(start + b);
            }
            // the module image outside those pages: the module's code wrote what the native did not
            for (uint32_t off = 0; off < kImageSize;)
            {
                const uint32_t address = base + off;
                const uint32_t pageEnd = ((address >> Journal::kPageBits) + 1u) << Journal::kPageBits;
                const uint32_t n = std::min(pageEnd - address, kImageSize - off);
                if (g_pageIndex[address >> Journal::kPageBits] < 0 &&
                    std::memcmp(pending.entry.data() + off, ram + address, n) != 0)
                    for (uint32_t b = 0; b < n; ++b)
                        if (pending.entry[off + b] != ram[address + b] && !ignored(address + b))
                            differ(address + b);
                off += n;
            }
            std::sort(runs.begin(), runs.end(), [](const Run &a, const Run &b) { return a.start < b.start; });
            if (runs.empty() && dmaNote.empty())
                ++site.stats.matched;
            else
            {
                ++site.stats.mismatches;
                if (site.loggedMismatches < 16u)
                {
                    ++site.loggedMismatches;
                    std::string line = "  IOP cycle " + std::to_string(pending.cycle) + "," + dmaNote + " " + std::to_string(bytes) + " bytes:";
                    for (size_t r = 0; r < runs.size() && r < 6u; ++r)
                    {
                        const Run &run = runs[r];
                        line += " " + where(run.start, base) + " (" + std::to_string(run.end - run.start) + ")";
                        // its first byte as the native left it / as the module's code left it
                        const uint32_t a = run.start;
                        int nativeByte = -1;
                        if (const int32_t page = g_pageIndex[a >> Journal::kPageBits]; page >= 0)
                            nativeByte = pending.result[static_cast<size_t>(page) * Journal::kPage + (a & (Journal::kPage - 1u))];
                        else if (a >= base && a - base < kImageSize)
                            nativeByte = pending.entry[a - base]; // untouched by the native
                        char text[64];
                        std::snprintf(text, sizeof text, " native %02X module %02X", static_cast<unsigned>(nativeByte & 0xFF), ram[a]);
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

        NativeResult rcvEntry(NativeCall &call) { return run(call, kSiteRcv); }
        NativeResult mixerEntry(NativeCall &call) { return run(call, kSiteMixer); }
        NativeResult tickEntry(NativeCall &call) { return run(call, kSiteTick); }
        NativeResult psmoutEntry(NativeCall &call) { return run(call, kSitePsmout); }
        void rcvReturn(NativeCall &call) { compare(call, kSiteRcv); }
        void mixerReturn(NativeCall &call) { compare(call, kSiteMixer); }
        void tickReturn(NativeCall &call) { compare(call, kSiteTick); }
        void psmoutReturn(NativeCall &call) { compare(call, kSitePsmout); }
        NativeResult rpcEntry(NativeCall &call) { return run(call, kSiteRpc); }
        void rpcReturn(NativeCall &call) { compare(call, kSiteRpc); }
        void dmaObserver(uint32_t source, uint32_t destination, const uint8_t *bytes, uint32_t size)
        {
            observeDma(source, destination, bytes, size);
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
        // step 1a (the RCV pass + the mixer): KAMITE_NATIVE_AUDIO; unset = live (K's shadow run of aa3bcad: 232,698 calls,
        // 0 declined; his Twice of 0cdf245: 0 declined, ram =)
        std::string text, criText, tickText;
        const Mode audio = parseMode("KAMITE_NATIVE_AUDIO", Mode::Live, text);
        // Optional per-subsystem override so audio HLE can be disabled without turning off pad_native.
        const Mode criAudio = parseMode("KAMITE_NATIVE_AUDIO_CRI", audio, criText);
        // step 1b part 1 (the main tick): KAMITE_NATIVE_AUDIO_TICK; unset = live (K's shadow run of 7d7bccd: 75,163 calls,
        // 75,163 matched, 0 declined; his Twice of 85e1e11: runs equal; his go for play, Dec 10)
        const Mode tick = parseMode("KAMITE_NATIVE_AUDIO_TICK", Mode::Live, tickText);
        // step 1b part 2 (the PSMOUT thread's period: the block frees, then the callback's work): KAMITE_NATIVE_AUDIO_PSMOUT;
        // unset = live (K's go, Dec 10, after his shadow run of 2838468: 123,265 calls matched, and his Twice of 4f8998f: ram
        // moved nowhere); off with the RCV pass + mixer off (its callback is their code)
        std::string psmoutText;
        Mode psmout = parseMode("KAMITE_NATIVE_AUDIO_PSMOUT", Mode::Live, psmoutText);
        if (criAudio == Mode::Off)
            psmout = Mode::Off;
        // step 1b part 3 (the RPC server f_0720 and its memory-only handlers): KAMITE_NATIVE_AUDIO_RPC; unset = live (K's go,
        // Dec 11, after his shadow run of e75b7c9 (3,252 calls, all matched) and his Twice of 7778310)
        std::string rpcText;
        const Mode rpc = parseMode("KAMITE_NATIVE_AUDIO_RPC", Mode::Live, rpcText);
        (void)replaying;
        g_sites[kSiteRcv].mode = g_sites[kSiteMixer].mode = criAudio;
        g_sites[kSiteTick].mode = tick;
        g_sites[kSitePsmout].mode = psmout;
        g_sites[kSiteRpc].mode = rpc;
        {
            char nbuf[256];
            std::snprintf(nbuf, sizeof(nbuf),
                          "[native-audio] cri=%s tick=%s psmout=%s rpc=%s (master=%s cri_ov=%s)",
                          modeName(criAudio), modeName(tick), modeName(psmout), modeName(rpc),
                          text.empty() ? "unset" : text.c_str(), criText.empty() ? "unset" : criText.c_str());
            std::fprintf(stderr, "%s\n", nbuf);
            godhand_deep_prof_log_note(nbuf);
        }
        if (!anyOn())
            return;
        iop_report::setOutput(output, header);
        iop_report::add({&reportRows, &reportNotes, &reportDetails, &shadowing});
        ps2x::iop::NativeModule module;
        module.name = "cri_adxi (CRI ADX 9.67): PSMOUT RCV pass + mixer, main tick, PSMOUT period, RPC server";
        // prologues and the digital-out message of this build (the natives' own entries left out: a marker sits there)
        module.signature = {{0x2030u, 0x27BDFFE0u}, {0x639Cu, 0xAFB20018u}, {0x50F0u, 0xAFB20018u}, {0x33B4u, 0x27BDFCC0u},
                            {0x632Cu, 0x27BDFFE8u}, {0xA1C4u, 0x27BDFFA8u}, {0xA6D4u, 0x8FA90010u}, {0xA7C4u, 0x8FAF0010u},
                            {0x8B90u, 0x8C880000u}, {0xCA40u, 0x746C754Du}, {0x0B2Cu, 0x27BDFFE8u}, {0x0E14u, 0x27BDFFE0u},
                            {0x0EA0u, 0x27BDFFD0u}, {0x9360u, 0x27BDFFD8u}, {0x940Cu, 0x27BDFFC0u}, {0x11B8u, 0xAFB20018u},
                            {0x55FCu, 0xAFB30024u}, {0x5638u, 0x00022602u}, {0x0724u, 0xAFB00010u}, {0x0728u, 0x00A08021u},
                            {0x1240u, 0x00A08821u}, {0x25E4u, 0xAFB50024u}, {0x2814u, 0xAFB20018u}, {0x9554u, 0x00A08821u},
                            {0x8F64u, 0x00A08021u}, {0x6C24u, 0x00001821u}};
        if (audio != Mode::Off)
        {
            const bool compared = audio == Mode::Shadow;
            module.entries.push_back({kRcvPass, &rcvEntry, compared ? &rcvReturn : nullptr, "cri RCV pass"});
            module.entries.push_back({kMixer, &mixerEntry, compared ? &mixerReturn : nullptr, "cri mixer"});
        }
        if (tick != Mode::Off)
        {
            module.entries.push_back({kMainTick, &tickEntry, tick == Mode::Shadow ? &tickReturn : nullptr, "cri main tick"});
            if (tick == Mode::Shadow)
                ps2x::iop::setSifDmaObserver(&dmaObserver);
        }
        if (psmout != Mode::Off)
            module.entries.push_back({kPsmoutPeriod, &psmoutEntry, psmout == Mode::Shadow ? &psmoutReturn : nullptr,
                                      "cri PSMOUT period"});
        if (rpc != Mode::Off)
            module.entries.push_back({kRpcServer, &rpcEntry, rpc == Mode::Shadow ? &rpcReturn : nullptr, "cri RPC server"});
        ps2x::iop::registerNativeModule(std::move(module));
        std::fprintf(stderr, "[native-audio] CRI's RCV pass + mixer: %s (KAMITE_NATIVE_AUDIO=%s cri=%s); main tick: %s "
                             "(KAMITE_NATIVE_AUDIO_TICK=%s); PSMOUT period: %s (KAMITE_NATIVE_AUDIO_PSMOUT=%s); RPC server: %s "
                             "(KAMITE_NATIVE_AUDIO_RPC=%s)\n",
                     modeName(criAudio), text.empty() ? "unset" : text.c_str(),
                     criText.empty() ? "unset" : criText.c_str(), modeName(tick),
                     tickText.empty() ? "unset" : tickText.c_str(), modeName(psmout),
                     psmoutText.empty() ? "unset" : psmoutText.c_str(), modeName(rpc), rpcText.empty() ? "unset" : rpcText.c_str());
    }

    void end()
    {
        if (!anyOn())
            return;
        std::lock_guard<std::mutex> guard(g_mutex);
        iop_report::write();
        for (const Site &site : g_sites)
        {
            if (site.mode == Mode::Off)
                continue;
            const Stats &s = site.stats;
            std::fprintf(stderr, "[native-audio] %s: %llu calls, %llu declined", site.name, static_cast<unsigned long long>(s.calls),
                         static_cast<unsigned long long>(s.declined));
            if (site.mode == Mode::Shadow)
                std::fprintf(stderr, ", %llu compared, %llu matched, %llu mismatched, %llu skipped",
                             static_cast<unsigned long long>(s.checked), static_cast<unsigned long long>(s.matched),
                             static_cast<unsigned long long>(s.mismatches), static_cast<unsigned long long>(s.skipped));
            std::fprintf(stderr, "\n");
        }
        if (g_sites[kSiteRpc].mode != Mode::Off)
            std::fprintf(stderr, "[native-audio] cri_rpc_server: %llu calls left to the module's own handlers (0x40C..0x40F)\n",
                         static_cast<unsigned long long>(g_rpcPassed));
    }
}
