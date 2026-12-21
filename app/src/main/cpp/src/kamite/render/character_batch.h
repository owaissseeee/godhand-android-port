// The character programs' shared native core (spec: claude/native-vu1.md "Character", "Character + specular"). Two
// microprograms draw a skinned model's batch as a triangle strip: the plain character program (c7e9 / d905 0x00B8,
// character_skin.cpp) and character + specular (eab1 0x00B8, character_specular.cpp). Both read the same vertex
// layout, constants and carried data, and build the same packet; character + specular adds a specular term (the
// normal against data 208, clamped, squared data 210.x times) multiplied into the vertex alpha, which the GS adds to
// the colour (TEX0.TFX HIGHLIGHT2), and runs on its own schedule (cycles, end state). runBatch<Specular> is the one
// loop, each file's run() a thin call.
//
// Layers: decode (the registers the init program loaded, the constants at data qwords 200+, the batch at TOP) /
// transform (pure maths) / emit (the GS packet in VU memory, then XGKICK; rung 5: its native record, the same vertices
// as the GS decodes them, when the runtime asks for one). Exactness: every float operation is the microprogram's own,
// in its order, in the VU's float environment (vu_vec.h), so the results are the VU's bit for bit; the back-face sign
// and the last multiply-add's flags are taken from the exact result (as the runtime's VU does). After the batch the
// VU state is left exactly as the microprogram leaves it, including what its software pipeline already computed from
// the data past the batch: later programs read some of those registers.
#pragma once

#include "kamite/native/vu_vec.h"

#include "runtime/ps2_native_draw.h"
#include "runtime/ps2_vu1.h"
#include "runtime/ps2_vu1_native.h"

#include <cfloat>
#include <cmath>
#include <cstring>

namespace kamite::render::chr
{
    // ---- decode -----------------------------------------------------------------------------------------------------

    constexpr uint32_t kCallPc = 0x00B8;     // MSCAL entry (both programs)
    constexpr int32_t kOutputOffset = 0x100; // the packet is built at TOP + 0x100
    constexpr int32_t kVertexQwords = 6;
    constexpr int32_t kLightQword = 200;     // 200-202: light directions (rows); 201 also gives the fog (.w)
    constexpr int32_t kColourScaleQword = 203;
    constexpr int32_t kLightColourQword = 204; // 204-206
    constexpr int32_t kSpecularQword = 208;  // character + specular: the highlight direction (.xyz)
    constexpr int32_t kPowerQword = 210;     // character + specular: .x (ILW, s16) = how many times the term is squared
    constexpr int32_t kStqOffsetQword = 211;
    constexpr int32_t kPrev1Qword = 215;     // the last two screen positions, carried from batch to batch
    constexpr int32_t kPrev2Qword = 216;
    constexpr uint32_t kWeightScaleBits = 0x3C23D70Au; // LOI 0.01 (weights are percentages)
    constexpr uint32_t kNormalScaleBits = 0x3C010204u; // LOI 1/127
    constexpr uint32_t kColourMaxBits = 0x437F0000u;   // LOI 255 (vf14.w)

    // Where each program's code differs.
    struct ProgramPcs
    {
        uint32_t endPc;   // where the program stops; MSCNT enters here ("b 0x00B8")
        uint32_t fcandPc; // "fcand vi01, mask": the clip test's planes (near_geometry patches it)
        uint32_t kickPc;
        uint32_t drawProgram; // the native record's program (runtime/ps2_native_draw.h)
    };

    struct Constants
    {
        Vec4 toScreen[4];    // vf01-vf04 (init 0x0000, data qwords 192-195)
        Vec4 toClip[4];      // vf09-vf12 (196-199; the culling test only)
        Vec4 ambient;        // vf25 (207): .xyz added to the light colour, .w scales alpha
        Vec4 lightDir[3];    // data 200-202
        Vec4 lightColour[3]; // data 204-206
        Vec4 colourScale;    // data 203
        Vec4 stqOffset;      // data 211
        Vec4 fogRaw;         // data 201 as loaded (vf22)
        float fog;           // XYZF.w: data 201.w + 0
        Vec4 weightScale, normalScale, colourMax;
        Vec4 specularDir;    // data 208 (character + specular)
        int32_t power;       // data 210.x (character + specular)
        int32_t adcBit;      // vi03 (0x8000, sign-extended)
        int32_t countMask;   // vi08 (0x7FFF)
        uint32_t clipMask;   // the FCAND immediate: 0x03FFFF (every plane), 0x010410 (far only, near_geometry)
    };

    // A vertex as uploaded: six quadwords.
    struct InVertex
    {
        Vec4 position; // float x, y, z; w: flags (low 16 bits; bit 15: no triangle, bits 0-14: nonzero = the
                       // strip's winding is reversed at this vertex)
        Vec4 colour;   // int32 r, g, b, a
        Vec4 uv;       // int32 s, t (12-bit fraction)
        Vec4 bones;    // .y .z .w: data qword addresses of three 4-qword bone matrices (low 16 bits)
        Vec4 weights;  // int32 x, y, z: the bones' weights in percent
        Vec4 normal;   // int32 x, y, z (x 1/127)
    };

    struct Memory
    {
        uint8_t *data;
        uint8_t *qw(int32_t address) const { return data + ((static_cast<uint32_t>(address) & 0x3FFu) << 4); }
        Vec4 load(int32_t address) const { return kamite::render::load(qw(address)); }
        InVertex vertex(int32_t address) const
        {
            return {load(address), load(address + 1), load(address + 2), load(address + 3), load(address + 4), load(address + 5)};
        }
        int32_t word16(int32_t address, int lane) const // ILW: the low 16 bits, sign-extended
        {
            uint32_t w;
            std::memcpy(&w, qw(address) + 4 * lane, 4);
            return static_cast<int16_t>(w);
        }
    };

    inline Vec4 reg(const VU1State &st, int r) { return kamite::render::load(st.vf[r]); }
    inline void setReg(VU1State &st, int r, Vec4 v) { kamite::render::store(st.vf[r], v); }
    inline int32_t s16(int32_t v) { return static_cast<int16_t>(v); }

    inline Vec4 vf00() { return bitsOf(0u, 0u, 0u, 0x3F800000u); }

    // ---- transform --------------------------------------------------------------------------------------------------

    // MULAx / MADDAy / MADDAz: (m0 x + m1 y) + m2 z, each step rounded.
    inline Vec4 transform3(const Vec4 m[3], Vec4 p)
    {
        Vec4 acc = mul(m[0], splat<0>(p));
        acc = add(acc, mul(m[1], splat<1>(p)));
        return add(acc, mul(m[2], splat<2>(p)));
    }
    // ... then MADDw with vf00w: + m3.
    inline Vec4 transform(const Vec4 m[4], Vec4 p) { return add(transform3(m, p), m[3]); }

    // The three bone matrices a vertex names, blended by its weights: row r = (A_r wx + B_r wy) + C_r wz.
    struct Skin
    {
        Vec4 row[4];
    };

    struct BoneRefs
    {
        int32_t at[3]; // vi11, vi12, vi13
    };

    inline BoneRefs boneRefs(const Memory &mem, int32_t vertexAddress)
    {
        return {{mem.word16(vertexAddress + 3, 1), mem.word16(vertexAddress + 3, 2), mem.word16(vertexAddress + 3, 3)}};
    }

    // The bone matrices' rows as FMAC operands (normalized), kept while consecutive vertices name the same bones
    // (the program writes no bone matrix during a run: runBatch declines such batches).
    struct BoneCache
    {
        int32_t at[3] = {-1, -1, -1};
        Vec4 rows[3][4];

        const Vec4 *bone(const Memory &mem, int slot, int32_t address)
        {
            if (at[slot] != address)
            {
                at[slot] = address;
                for (int r = 0; r < 4; ++r)
                    rows[slot][r] = norm(mem.load(address + r));
            }
            return rows[slot];
        }
    };

    inline Skin blendBones(const Memory &mem, BoneCache &cache, const BoneRefs &b, Vec4 weights)
    {
        const Vec4 wx = splat<0>(weights), wy = splat<1>(weights), wz = splat<2>(weights);
        const Vec4 *a = cache.bone(mem, 0, b.at[0]);
        const Vec4 *bb = cache.bone(mem, 1, b.at[1]);
        const Vec4 *c = cache.bone(mem, 2, b.at[2]);
        Skin s;
        for (int r = 0; r < 4; ++r)
        {
            Vec4 acc = mul(a[r], wx);
            acc = add(acc, mul(bb[r], wy));
            s.row[r] = add(acc, mul(c[r], wz));
        }
        return s;
    }

    inline Vec4 weightsOf(const Constants &k, Vec4 raw) { return mul(itof(raw), k.weightScale); }
    inline Vec4 normalOf(const Constants &k, Vec4 raw) { return mul(itof(raw), k.normalScale); }

    // DIV q, 1, w.
    inline float reciprocal(float w)
    {
        if (w == 0.0f)
            return std::signbit(w) ? -bitsFloat(0x7F7FFFFFu) : bitsFloat(0x7F7FFFFFu);
        const float q = 1.0f / w;
        return lane<0>(norm(splat(q)));
    }

    // CLIP c.xyz, c.w: six bits (+x -x +y -y +z -z), compared as sign-magnitude integers.
    inline uint32_t clipCode(Vec4 c)
    {
        const uint32_t w = laneBits<3>(c);
        const int32_t limit = (w & 0x7F800000u) != 0u ? static_cast<int32_t>(w & 0x7FFFFFFFu) : 0x007FFFFF;
        const uint32_t lanes[3] = {laneBits<0>(c), laneBits<1>(c), laneBits<2>(c)};
        uint32_t code = 0u;
        for (int i = 0; i < 3; ++i)
        {
            if (static_cast<int32_t>(lanes[i]) > limit)
                code |= 1u << (2 * i);
            if (static_cast<int32_t>(lanes[i] ^ 0x80000000u) > limit)
                code |= 2u << (2 * i);
        }
        return code;
    }

    // OPMULA acc, a, b: (a.y b.z, a.z b.x, a.x b.y).
    inline Vec4 crossProducts(Vec4 a, Vec4 b)
    {
        const Vec4 l = shuffle<1, 2, 0, 3>(a);
        const Vec4 r = shuffle<2, 0, 1, 3>(b);
        return blend<0x8>(mul(l, r), bitsOf(0u, 0u, 0u, 0u));
    }

    // The sign flag of OPMSUB's z lane after OPMULA acc, a, b: acc.z - b.x a.y, taken exactly (the runtime's VU
    // takes the flags of a cancelling or saturating multiply-subtract from the exact result).
    inline bool crossNegative(float accZ, Vec4 a, Vec4 b)
    {
        const double product = static_cast<double>(lane<0>(b)) * static_cast<double>(lane<1>(a));
        const double result = static_cast<double>(accZ) - product;
        return std::signbit(result);
    }

    // MAC and status (low four bits) of MADD a + s t, every lane, as the runtime's VU sets them: zero / sign /
    // underflow / overflow of the exact result (the same as the rounded one's except when it cancels or saturates).
    inline uint32_t maddFlags(Vec4 a, Vec4 s, Vec4 t, uint32_t &statusLow)
    {
        const float av[4] = {lane<0>(a), lane<1>(a), lane<2>(a), lane<3>(a)};
        const float sv[4] = {lane<0>(s), lane<1>(s), lane<2>(s), lane<3>(s)};
        const float tv[4] = {lane<0>(t), lane<1>(t), lane<2>(t), lane<3>(t)};
        uint32_t mac = 0u;
        for (int l = 0; l < 4; ++l)
        {
            const double e = static_cast<double>(av[l]) + static_cast<double>(sv[l]) * static_cast<double>(tv[l]);
            const double m = std::fabs(e);
            const uint32_t bit = 8u >> l; // x is the high bit of each nibble
            const bool small = m < static_cast<double>(FLT_MIN);
            if (small)
                mac |= bit;
            if (std::signbit(e))
                mac |= bit << 4;
            if (small && m != 0.0)
                mac |= bit << 8;
            if (m > static_cast<double>(FLT_MAX))
                mac |= bit << 12;
        }
        statusLow = ((mac & 0x000Fu) != 0u ? 1u : 0u) | ((mac & 0x00F0u) != 0u ? 2u : 0u) |
                    ((mac & 0x0F00u) != 0u ? 4u : 0u) | ((mac & 0xF000u) != 0u ? 8u : 0u);
        return mac;
    }

    // ERLENG: 1 / sqrt(x x + y y + z z).
    inline float reciprocalLength(Vec4 v)
    {
        const Vec4 sq = mul(v, v);
        volatile float sum = lane<0>(sq) + lane<1>(sq);
        sum = sum + lane<2>(sq);
        volatile float length = std::sqrt(static_cast<float>(sum));
        const float r = length != 0.0f ? 1.0f / length : static_cast<float>(length);
        return lane<0>(norm(splat(r)));
    }

    // A vertex through the skinning and the screen / clip transforms.
    struct Placed
    {
        Skin skin;
        Vec4 position; // vf05: the blended position
        Vec4 screenH;  // vf26: homogeneous screen position
        Vec4 clip;     // vf13: clip-space position
        Vec4 normal;   // vf23: the blended normal (plain: + 0, 0, 0, 1; specular: .xyz only)
        float q;       // 1 / screenH.w
    };

    template <bool Specular>
    inline Placed place(const Constants &k, const Memory &mem, BoneCache &cache, const InVertex &in, const BoneRefs &bones)
    {
        Placed p;
        p.skin = blendBones(mem, cache, bones, weightsOf(k, in.weights));
        p.position = transform(p.skin.row, norm(in.position));
        p.screenH = transform(k.toScreen, p.position);
        p.clip = transform(k.toClip, p.position);
        if constexpr (Specular)
            p.normal = transform3(p.skin.row, normalOf(k, in.normal)); // MADDz vf23 (no + vf00); .w is never read
        else
            p.normal = add(transform3(p.skin.row, normalOf(k, in.normal)), vf00());
        p.q = reciprocal(lane<3>(p.screenH));
        return p;
    }

    struct OutVertex
    {
        Vec4 stq;    // s q, t q, q (float), w: the previous vertex's times q
        Vec4 rgba;   // int32
        Vec4 xyzf;   // int32: x, y, z in 1/16, fog in 1/16
        Vec4 screen; // float x, y, z of the perspective-divided position (the back-face test's input)
        Vec4 light;  // plain vf31 / specular vf30 after the lighting: colour .xyz, clamped direction term .w
        Vec4 lightAcc; // the colour matrix's sum before ambient (.w: the end state's acc, unused)
    };

    // Character + specular: s = min(max((n.x d.x + n.y d.y) + n.z d.z, 0), 1), then s = s s, power times (MUL.xyz,
    // ADDy.x, ADDz.x, MAXx.x, MINIw.x, the MULx.x loop); .yz keep the products (the end state's vf31).
    inline Vec4 specularTerm(const Constants &k, Vec4 normal)
    {
        Vec4 t = mul(normal, k.specularDir);
        float s = lane<0>(add(splat<0>(t), splat<1>(t)));
        s = lane<0>(add(splat(s), splat<2>(t)));
        s = lane<0>(vmin(vmax(splat(s), splat(0.0f)), splat(1.0f)));
        for (int32_t i = 0; i < k.power; ++i)
            s = lane<0>(mul(splat(s), splat(s)));
        return blend<0x1>(t, splat(s));
    }

    // The colour (float, clamped: the specular program's end-state vf07) and its light, from a placed vertex.
    struct Lit
    {
        Vec4 colour;   // before FTOI0
        Vec4 light;
        Vec4 lightAcc;
        Vec4 specular; // character + specular: specularTerm
    };

    template <bool Specular>
    inline Lit light(const Constants &k, const InVertex &in, const Placed &p)
    {
        Lit l;
        // Light: the clamped directional term, through the colour matrix, plus ambient.
        const Vec4 n = blend<0x7>(vf00(), p.normal); // .xyz (the w lane is not read)
        const Vec4 dir = vmax(add(transform3(k.lightDir, n), vf00()), splat(0.0f));
        l.lightAcc = transform3(k.lightColour, dir);
        const Vec4 colourLight = add(l.lightAcc, k.ambient);
        l.light = blend<0x7>(dir, colourLight);
        // Colour: scaled, alpha by ambient.w, rgb by the light (specular: alpha by the term), clamped to 255.
        Vec4 colour = mul(itof(in.colour), k.colourScale);
        colour = blend<0x8>(colour, mul(colour, k.ambient));
        colour = blend<0x7>(colour, mul(colour, colourLight));
        if constexpr (Specular)
        {
            l.specular = specularTerm(k, p.normal);
            colour = blend<0x8>(colour, mul(colour, splat<0>(l.specular)));
        }
        l.colour = vmin(colour, k.colourMax);
        return l;
    }

    template <bool Specular>
    inline OutVertex shade(const Constants &k, const InVertex &in, const Placed &p, float stqW)
    {
        OutVertex out;
        const Vec4 q = splat(p.q);
        out.screen = mul(p.screenH, q);
        out.xyzf = ftoi4(blend<0x8>(out.screen, splat(k.fog)));
        const Lit l = light<Specular>(k, in, p);
        out.light = l.light;
        out.lightAcc = l.lightAcc;
        out.rgba = ftoi(l.colour);
        // STQ: (s, t, 1) + offset, all four lanes times q (w carries the previous vertex's w).
        const Vec4 st = blend<0x3>(bitsOf(0u, 0u, 0x3F800000u, 0u), itof12(in.uv));
        out.stq = mul(blend<0x8>(add(k.stqOffset, st), splat(stqW)), q);
        return out;
    }

    // ---- emit -------------------------------------------------------------------------------------------------------

    inline void emitVertex(const Memory &mem, int32_t at, const OutVertex &v, bool adc, int32_t adcBit)
    {
        store(mem.qw(at), v.stq);
        store(mem.qw(at + 1), v.rgba);
        store(mem.qw(at + 2), v.xyzf);
        if (adc)
        {
            // ISW of vi09 = MTIR(xyzf.w) + vi03: the low 16 bits with the ADC bit added, zero-extended.
            const uint32_t w = static_cast<uint32_t>(s16(s16(static_cast<int32_t>(laneBits<3>(v.xyzf))) + adcBit)) & 0xFFFFu;
            std::memcpy(mem.qw(at + 2) + 12, &w, 4);
        }
    }

    // The native draw's vertex (runtime/ps2_native_draw.h): what the GS takes from the three qwords emitVertex writes
    // (PACKED STQ, RGBAQ, XYZF2 / XYZF3), field for field (as scenery_strip.cpp's).
    inline NativeDrawVertex drawVertex(const OutVertex &v, bool adc, int32_t adcBit)
    {
        NativeDrawVertex d;
        d.s = lane<0>(v.stq);
        d.t = lane<1>(v.stq);
        d.q = lane<2>(v.stq);
        d.rgba = (laneBits<0>(v.rgba) & 0xFFu) | (laneBits<1>(v.rgba) & 0xFFu) << 8 | (laneBits<2>(v.rgba) & 0xFFu) << 16 |
                 (laneBits<3>(v.rgba) & 0xFFu) << 24;
        d.x = static_cast<uint16_t>(laneBits<0>(v.xyzf));
        d.y = static_cast<uint16_t>(laneBits<1>(v.xyzf));
        d.z = (laneBits<2>(v.xyzf) >> 4) & 0xFFFFFFu;
        const uint32_t w = adc ? static_cast<uint32_t>(s16(s16(static_cast<int32_t>(laneBits<3>(v.xyzf))) + adcBit)) & 0xFFFFu
                               : laneBits<3>(v.xyzf);
        d.fog = static_cast<uint8_t>(w >> 4);
        d.adc = static_cast<uint8_t>((w >> 15) & 1u);
        d.pad = 0;
        return d;
    }

    // ---- the program ------------------------------------------------------------------------------------------------

    // Qword ranges [begin, end) in data memory (no wrapping: such runs are declined).
    inline bool overlaps(int32_t aBegin, int32_t aEnd, int32_t bBegin, int32_t bEnd) { return aBegin < bEnd && bBegin < aEnd; }

    // The VU cycles (the runtime's count, XGKICK transfer included; measured on every traced run, exact), 2 more when
    // entered by MSCNT ("b 0x00B8"). Plain: 84 + 72 per vertex, 1 more when the last vertex has ADC (its ISW).
    // Specular: 165 + 75 per vertex + 4 per squaring of each of the N + 1 terms (vertex N's included: the pipeline
    // runs ahead), 1 more per vertex with ADC.
    template <bool Specular>
    inline uint64_t cyclesFor(uint32_t entryPc, int32_t count, int32_t power, int32_t adcCount, bool lastAdc)
    {
        const uint64_t entry = entryPc != kCallPc ? 2u : 0u;
        if constexpr (Specular)
            return 165u + entry + 75u * static_cast<uint64_t>(count) + 4u * static_cast<uint64_t>(power) * static_cast<uint64_t>(count + 1) +
                   static_cast<uint64_t>(adcCount);
        else
            return 84u + entry + 72u * static_cast<uint64_t>(count) + (lastAdc ? 1u : 0u);
    }

    template <bool Specular>
    bool runBatch(Vu1NativeRun &r, const ProgramPcs &pcs)
    {
        VU1State &st = *r.state;
        const Memory mem{r.data};
        if (r.dataSize != 0x4000u)
            return vu1Decline(r, kVu1DeclineDataSize);

        // decode: the batch at TOP
        const int32_t top = static_cast<int32_t>(st.top & 0x3FFu);
        const int32_t count = mem.word16(top, 0) & st.vi[8];
        const int32_t base = top + 2;              // vertex 0
        const int32_t out = top + kOutputOffset;
        const int32_t outEnd = out + 1 + 3 * count;
        // The pipeline reads ahead: plain, vertex N + 1's bones and weights; specular, its normal too.
        const int32_t batchEnd = base + kVertexQwords * (count + 1) + (Specular ? 6 : 5);
        // Declined (the AOT runs it): an empty batch (the VU would loop 65536 times); a batch or packet that wraps
        // round data memory or overlaps the other or the qwords the program reads and writes (the order of reads
        // and writes would matter).
        if (count <= 0 || outEnd > 0x400 || batchEnd > 0x400 || overlaps(top, batchEnd, out, outEnd) ||
            overlaps(top, batchEnd, kPrev1Qword, kPrev2Qword + 1) || overlaps(out, outEnd, kLightQword, kPrev2Qword + 1))
            return vu1Decline(r, kVu1DeclineBatchRange);

        Constants k;
        for (int i = 0; i < 4; ++i)
        {
            k.toScreen[i] = norm(reg(st, 1 + i));
            k.toClip[i] = norm(reg(st, 9 + i));
        }
        k.ambient = norm(reg(st, 25));
        for (int i = 0; i < 3; ++i)
        {
            k.lightDir[i] = norm(mem.load(kLightQword + i));
            k.lightColour[i] = norm(mem.load(kLightColourQword + i));
        }
        k.colourScale = norm(mem.load(kColourScaleQword));
        k.stqOffset = norm(mem.load(kStqOffsetQword));
        k.fogRaw = mem.load(kLightQword + 1);
        k.fog = lane<3>(add(norm(k.fogRaw), splat(0.0f)));
        k.weightScale = splat(bitsFloat(kWeightScaleBits));
        k.normalScale = splat(bitsFloat(kNormalScaleBits));
        k.colourMax = splat(bitsFloat(kColourMaxBits));
        k.specularDir = norm(mem.load(kSpecularQword));
        k.power = mem.word16(kPowerQword, 0);
        // Declined (specular): a power of 0 or less (the VU's loop would run 65536+ times; never seen).
        if (Specular && k.power <= 0)
            return vu1Decline(r, kVu1DeclinePower);
        k.adcBit = st.vi[3];
        k.countMask = st.vi[8];
        std::memcpy(&k.clipMask, r.code + pcs.fcandPc, 4);
        if ((k.clipMask & 0xFF000000u) != 0x24000000u) // FCAND vi01 (the code hash leaves this word out)
            return vu1Decline(r, kVu1DeclineClipMask);
        k.clipMask &= 0xFFFFFFu;

        // Declined: a bone matrix the program would read after this run wrote it (the packet, the carried
        // positions). First the span of every bone address; the exact test only when that span reaches them.
        const auto boneClash = [&](const BoneRefs &b, int rows) {
            for (int j = 0; j < 3; ++j)
                for (int row = 0; row < rows; ++row)
                {
                    const int32_t a = (b.at[j] + row) & 0x3FF;
                    if ((a >= out && a < outEnd) || a == kPrev1Qword || a == kPrev2Qword)
                        return true;
                }
            return false;
        };
        const BoneRefs afterNextBones = boneRefs(mem, base + kVertexQwords * (count + 1));
        {
            int32_t low = 0x3FF, high = 0;
            for (int32_t i = 0; i <= count + 1; ++i)
            {
                const BoneRefs b = boneRefs(mem, base + kVertexQwords * i);
                for (int j = 0; j < 3; ++j)
                {
                    const int32_t a = b.at[j] & 0x3FF;
                    low = a < low ? a : low;
                    high = a > high ? a : high;
                }
            }
            if (high + 4 > 0x400 || overlaps(low, high + 4, out, outEnd) || overlaps(low, high + 4, kPrev1Qword, kPrev2Qword + 1))
            {
                for (int32_t i = 0; i <= count; ++i)
                    if (boneClash(boneRefs(mem, base + kVertexQwords * i), 4))
                        return vu1Decline(r, kVu1DeclineBones);
                if (boneClash(afterNextBones, 1))
                    return vu1Decline(r, kVu1DeclineBones);
            }
        }

        const uint32_t entryPc = st.pc;
        if (cyclesFor<Specular>(entryPc, count, k.power, count, true) > r.budget)
            return vu1Decline(r, kVu1DeclineBudget);
        const VuFloatEnv env;

        uint32_t clipFlags = st.clip & 0xFFFFFFu;
        Vec4 prev1 = mem.load(kPrev1Qword); // data[215].xyz: the last screen position
        Vec4 prev2 = mem.load(kPrev2Qword); // data[216].xyz: the one before
        const Vec4 vf20In = reg(st, 20), vf21In = reg(st, 21), vf31In = reg(st, 31);
        float stqW = lane<3>(norm(reg(st, 6))); // vf06.w: never loaded, multiplied by every vertex's q
        Vec4 lastA{}, lastB{}, loadedPrev1 = prev1;
        OutVertex last{};
        uint32_t lastClipHit = 0;
        int32_t lastFlags = 0, adcCount = 0;
        bool lastNegative = false, lastAdc = false, divideByZero = false;

        // header: the GIF tag goes first in the packet
        store(mem.qw(out), mem.load(top));
        // The native draw (rung 5; only when the runtime asks for one): count <= 168 by the declines above (the batch
        // and its two look-ahead vertices end inside data memory).
        constexpr int32_t kMaxDrawn = 170;
        const bool record = r.draw && count <= kMaxDrawn;
        NativeDrawVertex drawn[kMaxDrawn];

        BoneCache bones;
        InVertex in = mem.vertex(base);
        Placed placed = place<Specular>(k, mem, bones, in, boneRefs(mem, base));
        float firstReciprocalLength = 0.0f;
        if constexpr (!Specular)
            firstReciprocalLength = reciprocalLength(placed.normal); // ERLENG p, vf31 (vertex 0)
        for (int32_t i = 0; i < count; ++i)
        {
            const int32_t at = base + kVertexQwords * i;
            const InVertex nextIn = mem.vertex(at + kVertexQwords);
            const Placed next = place<Specular>(k, mem, bones, nextIn, boneRefs(mem, at + kVertexQwords));

            divideByZero = divideByZero || lane<3>(placed.screenH) == 0.0f;
            const OutVertex v = shade<Specular>(k, in, placed, stqW);
            stqW = lane<3>(v.stq);

            // ADC: the clip test of this triangle's three vertices, flagged in the data, or facing away.
            clipFlags = ((clipFlags << 6) | clipCode(placed.clip)) & 0xFFFFFFu;
            const uint32_t clipHit = (clipFlags & k.clipMask) != 0u ? 1u : 0u;
            const int32_t flags = mem.word16(at, 3);
            const Vec4 p1 = norm(prev1), p2 = norm(prev2);
            const Vec4 a = sub(p2, p1);       // vf20 = prev2 - prev1
            const Vec4 b = sub(v.screen, p1); // vf21 = this - prev1
            const bool reversed = (flags & k.countMask) != 0;
            const Vec4 acc = reversed ? crossProducts(b, a) : crossProducts(a, b);
            const bool negative = reversed ? crossNegative(lane<2>(acc), b, a) : crossNegative(lane<2>(acc), a, b);
            const bool adc = clipHit != 0u || (flags & k.adcBit) != 0 || negative;

            emitVertex(mem, out + 1 + 3 * i, v, adc, k.adcBit);
            if (record)
                drawn[i] = drawVertex(v, adc, k.adcBit);

            loadedPrev1 = prev1;
            prev2 = prev1;     // data[216].xyz <- data[215].xyz
            prev1 = v.screen;  // data[215].xyz <- the screen position
            lastA = a;
            lastB = b;
            last = v;
            lastAdc = adc;
            adcCount += adc ? 1 : 0;
            lastClipHit = clipHit;
            lastFlags = flags;
            lastNegative = negative;

            in = nextIn;
            placed = next;
        }

        // The microprogram's software pipeline ran ahead: what it computed from the data past the batch stays in
        // registers (placed: vertex N, past the batch; the weights and bone references of vertex N + 1).
        const int32_t afterNext = base + kVertexQwords * (count + 1);
        const Vec4 afterNextWeights = mem.load(afterNext + 4);
        divideByZero = divideByZero || lane<3>(placed.screenH) == 0.0f;

        // data memory: the carried positions
        store(mem.qw(kPrev1Qword), blend<0x7>(mem.load(kPrev1Qword), prev1));
        store(mem.qw(kPrev2Qword), blend<0x7>(mem.load(kPrev2Qword), prev2));

        // registers
        setReg(st, 5, placed.position);
        setReg(st, 6, last.stq);
        setReg(st, 8, last.xyzf);
        setReg(st, 13, placed.clip);
        setReg(st, 14, blend<0x8>(weightsOf(k, afterNextWeights), k.colourMax));
        for (int row = 0; row < 4; ++row)
            setReg(st, 15 + row, placed.skin.row[row]);
        setReg(st, 19, blend<0x7>(mem.load(kColourScaleQword), loadedPrev1));
        setReg(st, 20, blend<0x7>(vf20In, lastA));
        setReg(st, 21, blend<0x7>(vf21In, lastB));
        setReg(st, 22, k.fogRaw);
        setReg(st, 26, placed.screenH);
        for (int j = 0; j < 3; ++j)
            setReg(st, 27 + j, mem.load(afterNextBones.at[j]));
        if constexpr (Specular)
        {
            // Vertex N's colour (float, clamped) and its integer form, its light, its specular term (vf31.w is never
            // written); vertex N + 1's normal as loaded and scaled (the pipeline's next skin step reads it).
            const Lit lit = light<true>(k, in, placed);
            setReg(st, 7, lit.colour);
            setReg(st, 24, ftoi(lit.colour));
            setReg(st, 23, normalOf(k, mem.load(afterNext + 5)));
            setReg(st, 30, lit.light);
            setReg(st, 31, blend<0x7>(vf31In, lit.specular));
            st.i = bitsFloat(kNormalScaleBits);
            st.vi[10] = 0; // the squaring loop's counter
        }
        else
        {
            setReg(st, 7, last.rgba);
            setReg(st, 23, placed.normal);
            const BoneRefs nb = boneRefs(mem, base + kVertexQwords * count);
            setReg(st, 30, mem.load(nb.at[2] + 3));
            setReg(st, 31, add(placed.normal, vf00()));
            st.p = firstReciprocalLength;
            st.i = bitsFloat(kWeightScaleBits);
        }
        // acc: the last MADDAz of vertex N's clip transform.
        const Vec4 clipAcc = transform3(k.toClip, placed.position);
        store(st.acc, clipAcc);
        st.q = placed.q;
        st.vi[1] = static_cast<int32_t>(lastClipHit) | (lastFlags & k.adcBit) | (lastNegative ? 0x20 : 0);
        st.vi[2] = lastFlags & k.countMask;
        st.vi[4] = s16(base + kVertexQwords * count);
        st.vi[5] = s16(out);
        st.vi[6] = s16(outEnd);
        st.vi[7] = 0;
        st.vi[9] = s16(s16(static_cast<int32_t>(laneBits<3>(last.xyzf))) + k.adcBit);
        for (int j = 0; j < 3; ++j)
            st.vi[11 + j] = afterNextBones.at[j];
        st.vi[14] = lastNegative ? 0x20 : 0;
        st.vi[15] = lastFlags;
        st.clip = clipFlags;
        // Flags: the last multiply-add is MADDw vf13, vf12, vf00w (vertex N's clip position); the last DIV the
        // one for vertex N; the sticky bits gather every DIV's divide-by-zero (the others are set).
        {
            uint32_t statusLow = 0u;
            st.mac = maddFlags(clipAcc, k.toClip[3], splat(1.0f), statusLow);
            const bool nextDivZero = lane<3>(placed.screenH) == 0.0f;
            st.status = (st.status & 0xFC0u) | kStatusStickyFlags | statusLow | (nextDivZero ? 0x20u : 0u) |
                        (divideByZero ? 0x800u : 0u);
        }
        st.pc = pcs.endPc;

        uint64_t tag = 0, tagRegs = 0;
        std::memcpy(&tag, mem.qw(out), 8);
        std::memcpy(&tagRegs, mem.qw(out) + 8, 8);
        // The record stands for the packet only in the shape it decodes: PACKED, NLOOP = the vertices, registers
        // STQ, RGBAQ, XYZF2 (every traced batch: PRE, PRIM 0x7C). Any other shape: no record, the GS alone draws it.
        const bool recordable = (tag & 0x7FFFu) == static_cast<uint32_t>(count) && ((tag >> 58) & 3u) == 0u &&
                                ((tag >> 60) & 0xFu) == 3u && (tagRegs & 0xFFFu) == 0x412u;
        if (record && recordable)
        {
            NativeDraw d;
            d.program = pcs.drawProgram;
            d.kickPc = pcs.kickPc;
            d.hasPrim = ((tag >> 46) & 1u) != 0u;
            d.prim = (tag >> 47) & 0x7FFu;
            d.count = static_cast<uint32_t>(count);
            d.tag[0] = tag;
            d.tag[1] = tagRegs;
            d.vertices = drawn;
            r.draw(r.drawUser, d);
        }
        r.kick(r.user, static_cast<uint32_t>(out), pcs.kickPc);
        r.cycles = cyclesFor<Specular>(entryPc, count, k.power, adcCount, lastAdc);
        return true;
    }
}
