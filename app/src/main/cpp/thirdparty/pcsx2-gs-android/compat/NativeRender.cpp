// Rung 5 build 1e: the native draw's own derivation (compat/NativeCapture.h says what and why; the tech deck's
// claude/rung5-map.md "1e map", "1e grilled", "Build 1e"). API-neutral: no device calls here.
//
// GSRendererHW::Draw's main path for the scenery strip (census 3: the same 5 paths and 35 branch blocks at 1x and 2x) is
// mirrored with the native draw's own vertices and trace; every branch the strip's pairs never took is declined to the GS
// (counted by reason). In shadow the cache's answers (the source, the targets, the height cache's size, and the targets
// after CombineAlignedInsideTargets) are the GS's own, captured at Draw's capture points; everything the native side
// derives from them is compared with what the GS computed, field by field.

#include "NativeRender.h"
#include "NativeCapture.h"
#include "NativeTextures.h"
#include "GSDeepProfiler.h"
#include "pcsx2gs_api.h"

#include "GS/GSState.h"
#include "GS/GSUtil.h"
#include "GS/Renderers/Common/GSVertexTrace.h"
#include "GS/Renderers/HW/GSRendererHW.h"
#include "GS/Renderers/HW/GSTextureCache.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

namespace pcsx2gs
{
	extern std::atomic<int> g_crunchy; // compat/Bridge.cpp: Texture Filtering's crunchy modes
	extern bool g_nativeShadowPair;    // compat/Bridge.cpp: the open batch is shadowed (the GS draws it; compared)
	extern bool g_nativeLivePair;      // ... live (GSRendererHW::Draw asks HW::Live first)
	extern bool g_nativeCap;           // ... Draw's capture points record
	extern std::atomic<bool> g_nativeChecks; // compat/Bridge.cpp native_checks=1: live's per-draw dev checks (dev replays)
	extern std::atomic<bool> g_nativeNoRt;        // compat/Bridge.cpp native_no_rt=0: draws with no colour target to the GS
	extern std::atomic<bool> g_nativeQuads;       // compat/Bridge.cpp native_quads=1: quads from the screen's origin native too
	bool TrianglesAreQuads(const GSVertex* v, const u16* index, size_t count); // GSState.cpp: the GS's own quad test
}

namespace
{
	u64 g_pair = 0; // native draws begun (pcsx2gs::native::Begin)
	u64 g_covered = 0; // derivations of quads from the origin (Draw's FullCover), for render.txt
	// below: the native draw's vertices and trace, at Draw's entry
	void NativeTrace(const GSState* state, const GIFRegPRIM* prim, const GSDrawingContext& ctx, const GSVector4i& xyof, bool nativeres,
		bool accurate_stq);

	void SnapTarget(const GSTextureCache::Target* t, pcsx2gs::native::TargetView& v)
	{
		v = {};
		if (!t)
			return;
		v.id = t;
		v.texture = t->m_texture;
		v.tex_size = t->m_texture ? t->m_texture->GetSize() : GSVector2i(0, 0);
		v.TEX0 = t->m_TEX0;
		v.unscaled = t->m_unscaled_size;
		v.scale = t->m_scale;
		v.age = t->m_age;
		v.end_block = t->m_end_block;
		v.b32 = t->m_32_bits_fmt;
		v.alpha_max = t->m_alpha_max;
		v.alpha_min = t->m_alpha_min;
		v.alpha_range = t->m_alpha_range;
		v.valid_alpha_low = t->m_valid_alpha_low;
		v.valid_alpha_high = t->m_valid_alpha_high;
		v.valid_rgb = t->m_valid_rgb;
		v.rt_alpha_scale = t->m_rt_alpha_scale;
		v.downscaled = t->m_downscaled;
		v.last_draw = t->m_last_draw;
		v.modxy = t->OffsetHack_modxy;
		v.valid = t->m_valid;
		v.drawn = t->m_drawn_since_read;
		v.dirty = t->m_dirty;
	}

	void SnapSource(const GSTextureCache::Source* s, pcsx2gs::native::SourceView& v)
	{
		v = {};
		if (!s)
			return;
		v.id = s;
		v.texture = s->m_texture;
		v.tex_size = s->m_texture ? s->m_texture->GetSize() : GSVector2i(0, 0);
		v.tex_mips = s->m_texture ? s->m_texture->GetMipmapLevels() : 1;
		v.tex_depth_like = s->m_texture && s->m_texture->IsDepthLike();
		v.TEX0 = s->m_TEX0;
		v.unscaled = s->m_unscaled_size;
		v.scale = s->m_scale;
		v.target = s->m_target;
		v.target_direct = s->m_target_direct;
		v.shared_texture = s->m_shared_texture;
		v.b32 = s->m_32_bits_fmt;
		v.from_target = s->m_from_target;
		v.valid_alpha_minmax = s->m_valid_alpha_minmax;
		v.alpha_min = s->m_alpha_minmax.first;
		v.alpha_max = s->m_alpha_minmax.second;
		v.region = s->m_region.bits;
		v.valid_rect = s->m_valid_rect;
		v.palette = s->m_palette;
		v.from_hash_cache = s->m_from_hash_cache != nullptr;
		v.hash_replacement = s->m_from_hash_cache && s->m_from_hash_cache->is_replacement;
	}
}

void pcsx2gs::native::Begin1e()
{
	++g_pair;
}

// ---- Draw's capture points (shadow, dev) ----

void pcsx2gs::native::HW::Entry(GSRendererHW& r)
{
	Capture& c = r.m_km_cap;
	c = Capture{};
	c.pair = g_pair;
	c.site = S_ENTRY;
	c.s_n = GSState::s_n;
	const GSVertexTrace& vt = r.m_vt;
	c.primclass = static_cast<u8>(vt.m_primclass);
	c.c_min = vt.m_min.c;
	c.c_max = vt.m_max.c;
	c.p_min = vt.m_min.p;
	c.p_max = vt.m_max.p;
	c.t_min = vt.m_min.t;
	c.t_max = vt.m_max.t;
	c.eq = vt.m_eq.value;
	c.filter = vt.m_filter.mmag | (vt.m_filter.mmin << 1) | (vt.m_filter.linear << 2) | (vt.m_filter.opt_linear << 3);
	c.lod = vt.m_lod;
	c.accurate_stq = vt.m_accurate_stq;
	c.channel_shuffle = r.m_channel_shuffle;
	c.split_clear = r.m_split_clear_pages != 0;
	c.split_texture_shuffle = r.m_split_texture_shuffle_pages != 0;
	c.gsc = r.m_gsc != nullptr;
	c.oi = r.m_oi != nullptr;
	c.colclip = g_gs_device->GetColorClipTexture() != nullptr;
	c.skip = r.m_skip;
	std::memcpy(static_cast<void*>(&c.draw_env), r.m_draw_env, sizeof(c.draw_env));
	std::memcpy(static_cast<void*>(&c.env), &r.m_env, sizeof(c.env));
	c.flush_reason = static_cast<u8>(r.m_state_flush_reason);
	c.backed_up_ctx = r.m_backed_up_ctx;
	// the native draw's own vertices and trace, at the moment the GS's draw starts
	NativeTrace(&r, r.PRIM, *r.m_context, r.m_xyof, r.m_nativeres, r.m_vt.m_accurate_stq);
}

void pcsx2gs::native::HW::Early(GSRendererHW& r, u32 fm, u32 zm, bool no_rt, bool no_ds)
{
	Capture& c = r.m_km_cap;
	c.site = S_EARLY;
	c.fm = fm;
	c.zm = zm;
	c.ate = r.m_cached_ctx.TEST.ATE;
	c.ztst = static_cast<u8>(r.m_cached_ctx.TEST.ZTST);
	c.no_rt = no_rt;
	c.no_ds = no_ds;
	c.texture_shuffle = static_cast<bool>(r.m_texture_shuffle);
	c.r = r.m_r;
	c.r_ns = r.m_r_no_scissor;
	c.ate_amin = r.m_km_ate_alpha_min;
	c.ate_amax = r.m_km_ate_alpha_max;
}

void pcsx2gs::native::HW::Main(GSRendererHW& r, bool preserve_depth, bool preserve_rgb, bool preserve_alpha, bool force_preload)
{
	Capture& c = r.m_km_cap;
	c.site = S_MAIN;
	c.process_texture = r.m_process_texture;
	c.covers = static_cast<u8>(r.m_primitive_covers_without_gaps);
	c.preserve_depth = preserve_depth;
	c.preserve_rgb = preserve_rgb;
	c.preserve_alpha = preserve_alpha;
	c.force_preload = force_preload;
}

void pcsx2gs::native::HW::SrcIn(GSRendererHW& r, const GIFRegTEX0& TEX0, const GIFRegCLAMP& CLAMP, const GSVector4i& coverage,
	u8 uses_boundary, const GSVector2i* hash_lod_range, bool possible_shuffle, bool req_color, bool req_alpha)
{
	Capture& c = r.m_km_cap;
	c.site = S_SRC_IN;
	c.src_called = true;
	c.src_TEX0 = TEX0;
	c.src_TEXA = r.m_cached_ctx.TEXA;
	c.src_CLAMP = CLAMP;
	c.coverage = coverage;
	c.uses_boundary = uses_boundary;
	c.hash_lod = hash_lod_range != nullptr;
	c.hash_lod_range = hash_lod_range ? *hash_lod_range : GSVector2i(0, 0);
	c.possible_shuffle = possible_shuffle;
	c.linear = r.m_vt.IsLinear();
	c.src_FRAME = r.m_cached_ctx.FRAME;
	c.req_color = req_color;
	c.req_alpha = req_alpha;
}

void pcsx2gs::native::HW::SrcOut(GSRendererHW& r, const GSTextureCache::Source* src)
{
	Handback(S_SRC_OUT, src, nullptr, nullptr);
	r.m_km_cap.site = S_SRC_OUT;
	SnapSource(src, r.m_km_cap.src);
}

void pcsx2gs::native::HW::Alpha2(GSRendererHW& r, u32 fm, u32 zm, bool no_rt, bool no_ds)
{
	Capture& c = r.m_km_cap;
	c.site = S_ALPHA2;
	c.ate2_valid = r.m_km_ate2_valid;
	c.ate2_amin = r.m_km_ate2_alpha_min;
	c.ate2_amax = r.m_km_ate2_alpha_max;
	c.ate_after = r.m_cached_ctx.TEST.ATE;
	c.fm2 = fm;
	c.zm2 = zm;
	c.no_rt2 = no_rt;
	c.no_ds2 = no_ds;
}

void pcsx2gs::native::HW::Size(GSRendererHW& r, const GSVector2i& valid_size, bool can_expand)
{
	r.m_km_cap.valid_size = valid_size;
	r.m_km_cap.can_expand = can_expand;
}

void pcsx2gs::native::HW::Scale(GSRendererHW& r, const GSVector2i& t_size, float target_scale, int scale_draw, bool scaled_copy)
{
	Handback(S_SCALE, nullptr, nullptr, &t_size);
	Capture& c = r.m_km_cap;
	c.site = S_SCALE;
	c.t_size = t_size;
	c.target_scale = target_scale;
	c.scale_draw = scale_draw;
	c.scaled_copy = scaled_copy;
	c.downscale_source = r.m_downscale_source;
}

void pcsx2gs::native::HW::DsIn(GSRendererHW& r, const GIFRegTEX0& TEX0, const GSVector2i& size, float scale, bool used,
	bool force_preload, bool preserve, const GSVector4i& rect, bool is_shuffle, bool possible_clear, bool preserve_scale,
	const GSTextureCache::Source* src)
{
	Capture& c = r.m_km_cap;
	c.site = S_DS_IN;
	c.ds_TEX0 = TEX0;
	c.ds_size = size;
	c.ds_scale = scale;
	c.ds_used = used;
	c.ds_force_preload = force_preload;
	c.ds_preserve = preserve;
	c.ds_rect = rect;
	c.ds_shuffle = is_shuffle;
	c.ds_clear = possible_clear;
	c.ds_preserve_scale = preserve_scale;
	c.ds_src = src;
}

void pcsx2gs::native::HW::DsOut(GSRendererHW& r, const GSTextureCache::Target* ds)
{
	Handback(S_DS_OUT, ds, nullptr, nullptr);
	r.m_km_cap.site = S_DS_OUT;
	SnapTarget(ds, r.m_km_cap.ds_pre);
}

void pcsx2gs::native::HW::RtIn(GSRendererHW& r, const GIFRegTEX0& TEX0, const GSVector2i& size, float scale, u32 fm,
	bool force_preload, bool preserve_rgb, bool preserve_alpha, const GSVector4i& rect, bool possible_shuffle,
	bool possible_clear, bool preserve_scale, const GSTextureCache::Source* src, const GSTextureCache::Target* ds, int offset)
{
	Capture& c = r.m_km_cap;
	c.site = S_RT_IN;
	c.rt_TEX0 = TEX0;
	c.rt_size = size;
	c.rt_scale = scale;
	c.rt_fm = fm;
	c.rt_force_preload = force_preload;
	c.rt_preserve_rgb = preserve_rgb;
	c.rt_preserve_alpha = preserve_alpha;
	c.rt_rect = rect;
	c.rt_possible_shuffle = possible_shuffle;
	c.rt_clear = possible_clear;
	c.rt_preserve_scale = preserve_scale;
	c.rt_src = src;
	c.rt_ds = ds;
	c.rt_offset = offset;
}

void pcsx2gs::native::HW::RtOut(GSRendererHW& r, const GSTextureCache::Target* rt, const GSTextureCache::Target* ds)
{
	Handback(S_RT_OUT, rt, ds, nullptr);
	Capture& c = r.m_km_cap;
	c.site = S_RT_OUT;
	SnapTarget(rt, c.rt_pre);
	SnapTarget(ds, c.ds_rt);
	c.tempz = g_texture_cache->GetTemporaryZ() != nullptr;
	c.tempz_zbp = c.tempz ? g_texture_cache->GetTemporaryZInfo().ZBP : 0;
}

void pcsx2gs::native::HW::Post(GSRendererHW& r, float target_scale, bool preserve_alpha)
{
	Capture& c = r.m_km_cap;
	c.site = S_POST;
	c.r_clamped = r.m_r;
	c.scale_after = target_scale;
	c.preserve_alpha_final = preserve_alpha;
}

void pcsx2gs::native::HW::Mid(GSRendererHW& r, const GSTextureCache::Target* rt, const GSTextureCache::Target* ds, bool after)
{
	if (after)
		Handback(S_MID, rt, ds, nullptr);
	Capture& c = r.m_km_cap;
	c.site = after ? S_MID : S_MID_PRE;
	SnapTarget(rt, after ? c.rt_mid : c.rt_mid_pre);
	SnapTarget(ds, after ? c.ds_mid : c.ds_mid_pre);
}

void pcsx2gs::native::HW::Resize(GSRendererHW& r, int new_w, int new_h, bool merge_targets)
{
	Capture& c = r.m_km_cap;
	c.site = S_RESIZE;
	c.new_w = new_w;
	c.new_h = new_h;
	c.merge_targets = merge_targets;
}

void pcsx2gs::native::HW::PreDraw(GSRendererHW& r, const GSTextureCache::Target* rt, const GSTextureCache::Target* ds,
	const GSTextureCache::Source* src)
{
	Capture& c = r.m_km_cap;
	c.site = S_PRE_DRAW;
	SnapTarget(rt, c.rt_draw);
	SnapTarget(ds, c.ds_draw);
	SnapSource(src, c.src_draw);
}

void pcsx2gs::native::HW::Conf(GSRendererHW& r, const GSTextureCache::Target* rt, const GSTextureCache::Target* ds)
{
	Capture& c = r.m_km_cap;
	c.site = S_CONF;
	const GSHWDrawConfig& m = r.m_conf;
	c.vertex_scale = m.cb_vs.vertex_scale;
	c.vertex_offset = m.cb_vs.vertex_offset;
	c.st_scale = m.cb_ps.STScale;
	c.scissor = m.scissor;
	c.drawarea = m.drawarea;
	c.sampler = m.sampler.key;
	c.sw_aniso = m.ps.sw_aniso;
	c.automatic_lod = m.ps.automatic_lod;
	c.rta_correction = m.ps.rta_correction;
	c.tfx = static_cast<u8>(m.ps.tfx);
	c.ltf = m.ps.ltf;
	c.wms = static_cast<u8>(m.ps.wms);
	c.wmt = static_cast<u8>(m.ps.wmt);
	c.aem_fmt = static_cast<u8>(m.ps.aem_fmt);
	c.pal_fmt = static_cast<u8>(m.ps.pal_fmt);
	c.depth_fmt = static_cast<u8>(m.ps.depth_fmt);
	c.adjs = m.ps.adjs;
	c.adjt = m.ps.adjt;
	c.tex_is_fb = m.ps.tex_is_fb;
	c.region_rect = m.ps.region_rect;
	c.point_sampler = m.ps.point_sampler;
	c.manual_lod = m.ps.manual_lod;
	c.tcoffsethack = m.ps.tcoffsethack;
	c.pal = m.pal != nullptr;
	c.alpha_min = r.GetAlphaMinMax().min;
	c.alpha_max = r.GetAlphaMinMax().max;
	c.conf_tex = m.tex;
	c.conf_rt = m.rt;
	c.conf_ds = m.ds;
	SnapTarget(rt, c.rt_conf);
	SnapTarget(ds, c.ds_conf);
}

void pcsx2gs::native::HW::PostDraw(GSRendererHW& r, const GSTextureCache::Target* rt, const GSTextureCache::Target* ds,
	const GSVector4i& real_rect)
{
	Capture& c = r.m_km_cap;
	c.site = S_POST_DRAW;
	SnapTarget(rt, c.rt_post);
	SnapTarget(ds, c.ds_post);
	c.real_rect = real_rect;
}

void pcsx2gs::native::HW::InvalFb(GSRendererHW& r, bool clut_dirty, u32 fm)
{
	Capture& c = r.m_km_cap;
	c.site = S_INVAL_FB;
	c.inval_fb = true;
	c.clut_dirty = clut_dirty;
	c.inval_fb_mask = fm;
}

void pcsx2gs::native::HW::InvalZb(GSRendererHW& r, u32 zm)
{
	Capture& c = r.m_km_cap;
	c.site = S_INVAL_ZB;
	c.inval_zb = true;
	c.inval_zb_mask = zm;
}

// ---- the native derivation ----

namespace
{
	using pcsx2gs::native::Capture;
	using pcsx2gs::native::SourceView;
	using pcsx2gs::native::TargetView;
	using namespace pcsx2gs::native;

	// The native draw's vertices and trace, made at Draw's entry (the moment the native draw would take the GS's place).
	struct NatTrace
	{
		u64 pair = 0;
		bool built = false;
		bool ok = false;
		std::vector<GSVertex> buf; // the vertex buffer FlushPrim had, [0, next) (the drawn vertices), after its texel rounding
		std::vector<u16> idx;
		std::unique_ptr<GSVertexTrace> vt;
		const GSState* vt_state = nullptr;
	};
	NatTrace g_nt;

	void NativeTrace(const GSState* state, const GIFRegPRIM* prim, const GSDrawingContext& ctx, const GSVector4i& xyof, bool nativeres,
		bool accurate_stq)
	{
		if (g_nt.pair == g_pair && g_nt.built)
			return; // this batch's (the gate at FlushPrim built it; Draw's entry asks again)
		g_nt.pair = g_pair;
		g_nt.built = true;
		g_nt.ok = false;
		if (!prim || !StripOrFan(prim->PRIM))
			return;
		if (!pcsx2gs::native::Vertices(ctx, xyof, nativeres, g_nt.buf, g_nt.idx) || g_nt.idx.empty())
			return;
		if (!g_nt.vt || g_nt.vt_state != state)
		{
			g_nt.vt.reset(new GSVertexTrace(state));
			g_nt.vt_state = state;
		}
		GSVertexTrace& vt = *g_nt.vt;
		// The GS's float-overflow flag only ever turns on, and stays on for every later draw: the native trace starts
		// from it (in the draw that turns it on, the GS's FindMinMax ran without it: that draw can differ, counted).
		vt.m_accurate_stq = accurate_stq;
		vt.Update(g_nt.buf.data(), g_nt.idx.data(), static_cast<int>(g_nt.buf.size()), static_cast<int>(g_nt.idx.size()),
			GS_TRIANGLE_CLASS);
		// GSState::FlushPrim's texel rounding of flat-depth STQ draws, and the lower texture bound it moves
		if (prim->TME && vt.m_eq.z && !prim->FST)
		{
			const auto mask = [](int exp, int max_exp) { return static_cast<u32>((1 << std::min(9 + (max_exp - exp), 23)) - 1); };
			for (int i = static_cast<int>(g_nt.idx.size()) - 1; i >= 0; i--)
			{
				GSVertex* v = &g_nt.buf[g_nt.idx[i]];
				int T = std::bit_cast<int>(v->ST.T);
				int Q = std::bit_cast<int>(v->RGBAQ.Q);
				int S = std::bit_cast<int>(v->ST.S);
				const int expS = (S >> 23) & 0xff, expT = (T >> 23) & 0xff, expQ = (Q >> 23) & 0xff;
				S &= ~mask(expS, std::max(expS, expQ));
				v->ST.S = std::bit_cast<float>(S);
				T &= ~mask(expT, std::max(expT, expQ));
				v->ST.T = std::bit_cast<float>(T);
				Q &= ~0xff;
				v->RGBAQ.Q = std::bit_cast<float>(Q);
				vt.m_min.t.x = std::min(vt.m_min.t.x, (v->ST.S / v->RGBAQ.Q) * (1 << ctx.TEX0.TW));
				vt.m_min.t.y = std::min(vt.m_min.t.y, (v->ST.T / v->RGBAQ.Q) * (1 << ctx.TEX0.TH));
			}
		}
		g_nt.ok = true;
	}

	// Why the native derivation stopped short of the whole draw. Up to X_NO_TEXTURE_USED: decided before the first
	// cache call (a clean hand-back to the GS live); from X_SRC_FAILED on: after one (the live grill decides those).
	enum Decline : u8
	{
		X_NONE,           // derived the whole draw
		X_NO_RECORD,      // no native vertices (not a strip record)
		X_BATCH,          // the batch's records are not the GS's pending draw (a flush inside a record's packet)
		X_STATE,          // renderer state outside the path: channel shuffle, split clear / shuffle, skip hacks, colclip
		X_PRIM,           // not a triangle strip or fan, texel coordinates (FST), AA1
		X_FRAME,          // a 16-bit frame (texture shuffles), a frame mask, DATE
		X_CONFIG,         // a setting that opens a path the strip never took (CPU sprite / CLUT render, region estimate, ...)
		X_NO_OUTPUT,      // Draw's own skip: no colour nor depth output
		X_EMPTY_RECT,     // Draw's own skip: an empty rectangle
		X_NO_TARGETS,     // no colour target or no depth target (another of Draw's paths)
		X_QUADS,          // triangles in sixes from the screen's origin, native_quads off
		X_CLEAR,          // plain quads Draw takes for a memory clear (a fade; its own target rules)
		X_MIPMAP,
		X_REGION,         // a region-repeat clamp
		X_PAGE_COPY,
		X_SCALING,        // native scaling's own paths (a scaling draw, a scaled copy)
		X_DEPTH_SOURCE,
		X_NO_TEXTURE_USED, // Draw needs nothing from the texture (no source lookup: census 3's 456 / 485)
		X_SRC_FAILED,
		X_SRC_TARGET,     // the source is (part of) a target
		X_LATE_CANCEL,    // Draw's own late cancel after the source's alpha range
		X_DS_CREATE,      // the depth target is created (round 2: declined, mirrored when we own targets)
		X_DS_ALPHA,
		X_RT_CREATE,      // the colour target is created
		X_OFFSET,         // a target found at an offset
		X_TEMPZ,          // a temporary Z (offset targets) or one alive
		X_DS_SCALE,
		X_CLAMP_FIX,      // REPEAT on a source of another size (the clamp rewritten)
		X_WIDTH,          // a width change (validity cut, page rearranging)
		X_PRELOAD,        // a preload of a taller target
		X_MERGE,          // CombineAlignedInsideTargets after the resize
		X_DOUBLE_BUFFER,  // a target grown past its old end (the double-buffer copy)
		X_UPDATE,         // a target that needs Update (dirty rects or drawn this draw)
		X_OI,             // a game's draw hack
		X_HAZARD,         // the texture is the colour or depth target
		X_BLEND_AD,       // blending by Ad (rt alpha scaling)
		X_UNSCALE,        // the target's alpha has to be unscaled
		X_GS_ELSEWHERE,   // the GS stopped before the point the native derivation reached (a path difference)
		X_COUNT
	};
	const char* const kDeclineNames[X_COUNT] = {"derived", "no record", "batch vertices", "state", "prim", "frame", "config", "no output",
		"empty rect", "no targets", "quad test", "plain clear", "mipmap", "region repeat", "page copy", "scaling", "depth source",
		"no texture used", "source failed", "source from target", "late cancel", "depth target created", "depth alpha",
		"colour target created", "target offset", "temporary Z", "depth scale", "clamp rewritten", "width change", "preload",
		"merge", "double buffer", "target update", "game hack", "texture hazard", "blend by Ad", "rt alpha unscale",
		"GS stopped elsewhere"};

	struct Cached
	{
		GIFRegTEX0 TEX0;
		GIFRegTEXA TEXA;
		GIFRegCLAMP CLAMP;
		GIFRegTEST TEST;
		GIFRegFRAME FRAME;
		GIFRegZBUF ZBUF;
		bool DepthWrite() const
		{
			if (TEST.ATE && TEST.ATST == ATST_NEVER && TEST.AFAIL != AFAIL_ZB_ONLY)
				return false;
			if (TEST.ZTE && TEST.ZTST == ZTST_NEVER)
				return false;
			return ZBUF.ZMSK == 0 && TEST.ZTE != 0;
		}
	};

	// GSRendererHW's predicates on the native draw's own data (the registers as Draw saw them, its own trace and
	// vertices), each written as its GS original.
	// kInvalidAlphaMinMax (GSState.h, protected there)
	constexpr int kInvalidAlphaMinMax = 500;
	// GSState::TextureMinMaxResult (protected there)
	struct TexMinMaxResult
	{
		GSVector4i coverage;
		u8 uses_boundary;
		static constexpr u8 USES_BOUNDARY_U = 1 | 4, USES_BOUNDARY_V = 2 | 8;
	};

	// What the derivation reads of the renderer besides the capture (HW::Own fills it: the one friend).
	struct RendererState
	{
		GSClut* clut = nullptr;          // m_mem.m_clut: the palette Draw's Read32 loaded
		bool mipmap = false;             // m_mipmap
		bool coverage_alpha_supported = false;
		float upscale = 1.0f;            // GetUpscaleMultiplier()
		GSVector2i resolution = {};      // PCRTCDisplays.GetResolution()
		bool tcoffset = false;           // m_userhacks_tcoffset
		bool skip_no_output = false, skip_empty_rect = false; // where the GS's Draw stopped (m_km_skip_*)
	};

	struct Der
	{
		const RendererState& r;
		const Capture& c;
		const GSDrawingEnvironment& denv; // *m_draw_env
		const GSDrawingEnvironment& nenv; // m_env
		const GIFRegPRIM& prim;           // *PRIM
		const GSDrawingContext& ctx;      // *m_context
		GSVertexTrace& t;
		std::vector<GSVertex>& buf;
		std::vector<u16>& idx;
		Cached cc;
		bool live = false, unscale = false; // the live draw; it unscales the target's alpha itself (X_UNSCALE else)

		bool CoverageAlphaFixedOne() const
		{
			return prim.AA1 && (t.m_primclass == GS_LINE_CLASS || t.m_primclass == GS_TRIANGLE_CLASS) && !prim.ABE &&
				   !r.coverage_alpha_supported;
		}
		void CalcAlpha(int tex_alpha_min, int tex_alpha_max)
		{
			if (t.m_alpha.valid && tex_alpha_min == 0 && tex_alpha_max == 255)
				return;
			int min = tex_alpha_min, max = std::min(tex_alpha_max, 255);
			if (CoverageAlphaFixedOne())
			{
				min = 128;
				max = 128;
			}
			else
			{
				GSVector4i a = t.m_min.c.uph32(t.m_max.c).zzww();
				if (prim.TME && ctx.TEX0.TCC)
				{
					switch (GSLocalMemory::m_psm[ctx.TEX0.PSM].fmt)
					{
						case 0:
							a.y = min;
							a.w = max;
							break;
						case 1:
							a.y = (tex_alpha_max < kInvalidAlphaMinMax) ? min : (denv.TEXA.AEM ? 0 : denv.TEXA.TA0);
							a.w = (tex_alpha_max < kInvalidAlphaMinMax) ? max : denv.TEXA.TA0;
							break;
						case 2:
							a.y = (tex_alpha_max < kInvalidAlphaMinMax) ? min : (denv.TEXA.AEM ? 0 : std::min(denv.TEXA.TA0, denv.TEXA.TA1));
							a.w = (tex_alpha_max < kInvalidAlphaMinMax) ? max : std::max(denv.TEXA.TA0, denv.TEXA.TA1);
							break;
						case 3:
							if (tex_alpha_max < kInvalidAlphaMinMax)
							{
								a.y = min;
								a.w = max;
							}
							else
							{
								int amin = 0, amax = 0;
								r.clut->GetAlphaMinMax32(amin, amax); // the palette Draw's Read32 loaded
								a.y = amin;
								a.w = amax;
							}
							break;
						default:
							break;
					}
					switch (ctx.TEX0.TFX)
					{
						case TFX_MODULATE:
							a.x = (a.x * a.y) >> 7;
							a.z = (a.z * a.w) >> 7;
							if (a.x > 0xff)
								a.x = 0xff;
							if (a.z > 0xff)
								a.z = 0xff;
							break;
						case TFX_DECAL:
							a.x = a.y;
							a.z = a.w;
							break;
						case TFX_HIGHLIGHT:
							a.x = a.x + a.y;
							a.z = a.z + a.w;
							if (a.x > 0xff)
								a.x = 0xff;
							if (a.z > 0xff)
								a.z = 0xff;
							break;
						case TFX_HIGHLIGHT2:
							a.x = a.y;
							a.z = a.w;
							break;
						default:
							break;
					}
				}
				min = a.x;
				max = a.z;
			}
			t.m_alpha.min = min;
			t.m_alpha.max = max;
			t.m_alpha.depth_min = min;
			t.m_alpha.depth_max = max;
			t.m_alpha.valid = true;
			if (r.coverage_alpha_supported)
			{
				if (prim.ABE)
				{
					if (min <= 128 && 128 <= max)
						t.m_alpha.min = std::min(0, min);
				}
				else
				{
					t.m_alpha.min = 0;
					t.m_alpha.max = 128;
					t.m_alpha.depth_min = 128;
					t.m_alpha.depth_max = 128;
				}
			}
		}
		GSVertexTrace::VertexAlpha& Alpha()
		{
			if (!t.m_alpha.valid)
				CalcAlpha(0, kInvalidAlphaMinMax);
			return t.m_alpha;
		}
		void CorrectATEAlpha(u32 atst, int aref)
		{
			const GSVertexTrace::VertexAlpha& am = Alpha();
			int amin = am.min, amax = am.max;
			switch (atst)
			{
				case ATST_LESS:
					amin = std::min(amin, std::max(aref - 1, amin));
					amax = std::min(amax, std::max(aref - 1, amin));
					break;
				case ATST_LEQUAL:
					amin = std::min(amin, std::max(aref, amin));
					amax = std::min(amax, std::max(aref, amin));
					break;
				case ATST_EQUAL:
					amax = aref;
					amin = aref;
					break;
				case ATST_GEQUAL:
					amax = std::max(amax, std::min(aref, amax));
					amin = std::max(amin, std::min(aref, amax));
					break;
				case ATST_GREATER:
					amax = std::max(amax, std::min(aref + 1, amax));
					amin = std::max(amin, std::min(aref + 1, amax));
					break;
				default:
					break;
			}
			t.m_alpha.min = amin;
			t.m_alpha.max = amax;
		}
		// GSState::TryAlphaTest (on the context's TEST / FRAME, as the GS's)
		bool TryAlpha(u32& fm, u32& zm)
		{
			if (ctx.TEST.ATST == ATST_ALWAYS)
				return true;
			const u32 framemask = GSLocalMemory::m_psm[ctx.FRAME.PSM].fmsk;
			const u32 framemaskalpha = framemask & 0xFF000000;
			const u32 fail_type = ctx.TEST.GetAFAIL(ctx.FRAME.PSM);
			switch (fail_type)
			{
				case AFAIL_KEEP:
					break;
				case AFAIL_FB_ONLY:
					if (zm == 0xFFFFFFFF)
						return true;
					break;
				case AFAIL_ZB_ONLY:
					if ((fm & framemask) == framemask)
						return true;
					break;
				case AFAIL_RGB_ONLY:
					if (zm == 0xFFFFFFFF && (fm & framemaskalpha) == framemaskalpha)
						return true;
					break;
				default:
					break;
			}
			enum { UNKNOWN, ALL_PASS, ALL_FAIL } result, depth_result;
			if (ctx.TEST.ATST == ATST_NEVER)
			{
				result = ALL_FAIL;
				depth_result = ALL_FAIL;
			}
			else
			{
				const GSVertexTrace::VertexAlpha& am = Alpha();
				const int aref = ctx.TEST.AREF;
				const auto get = [&](int amin, int amax) {
					switch (ctx.TEST.ATST)
					{
						case ATST_NEVER: return ALL_FAIL;
						case ATST_ALWAYS: return ALL_PASS;
						case ATST_LESS: return amax < aref ? ALL_PASS : amin >= aref ? ALL_FAIL : UNKNOWN;
						case ATST_LEQUAL: return amax <= aref ? ALL_PASS : amin > aref ? ALL_FAIL : UNKNOWN;
						case ATST_EQUAL: return (amin == aref && amax == aref) ? ALL_PASS : (amin > aref || amax < aref) ? ALL_FAIL : UNKNOWN;
						case ATST_GEQUAL: return amin >= aref ? ALL_PASS : amax < aref ? ALL_FAIL : UNKNOWN;
						case ATST_GREATER: return amin > aref ? ALL_PASS : amax <= aref ? ALL_FAIL : UNKNOWN;
						case ATST_NOTEQUAL: return (amin == aref && amax == aref) ? ALL_FAIL : (amin > aref || amax < aref) ? ALL_PASS : UNKNOWN;
						default: return UNKNOWN;
					}
				};
				result = get(am.min, am.max);
				depth_result = (result != UNKNOWN) ? result : get(am.depth_min, am.depth_max);
			}
			const u32 fail_fm = (result == ALL_FAIL) ? 0xffffffff : 0x0;
			const u32 fail_zm = (depth_result == ALL_FAIL) ? 0xffffffff : 0x0;
			switch (fail_type)
			{
				case AFAIL_KEEP:
					fm |= fail_fm;
					zm |= fail_zm;
					break;
				case AFAIL_FB_ONLY:
					zm |= fail_zm;
					break;
				case AFAIL_ZB_ONLY:
					fm |= fail_fm;
					break;
				case AFAIL_RGB_ONLY:
					fm |= (fail_fm & 0xff000000);
					zm |= fail_zm;
					break;
				default:
					break;
			}
			return result != UNKNOWN;
		}
		bool NeedsBlending() const
		{
			const u32 temp_fbmask = (GSLocalMemory::m_psm[cc.FRAME.PSM].bpp == 16) ? 0x00F8F8F8 : 0x00FFFFFF;
			return prim.ABE && !((cc.FRAME.FBMSK & temp_fbmask) == temp_fbmask);
		}
		bool IsRTWritten()
		{
			const GIFRegTEST TEST = cc.TEST;
			if (TEST.ATE && TEST.ATST == ATST_NEVER && TEST.AFAIL == AFAIL_ZB_ONLY)
				return false;
			const u32 written_bits = (~cc.FRAME.FBMSK & GSLocalMemory::m_psm[cc.FRAME.PSM].fmsk);
			const GIFRegALPHA ALPHA = ctx.ALPHA;
			return ((written_bits & 0xFF000000u) != 0) ||
				   (((written_bits & 0x00FFFFFFu) != 0) &&
					   (!prim.ABE || ALPHA.D != 1 ||
						   (ALPHA.A != ALPHA.B &&
							   (ALPHA.C == 1 || (ALPHA.C == 2 && ALPHA.FIX != 0) || (ALPHA.C == 0 && Alpha().max != 0)))));
		}
		bool DepthAlwaysPassing() const
		{
			const u32 max_z = (0xFFFFFFFF >> (GSLocalMemory::m_psm[cc.ZBUF.PSM].fmt * 8));
			const int check_index = t.m_primclass == GS_SPRITE_CLASS ? 1 : 0;
			return (!cc.TEST.ZTE || cc.TEST.ZTST <= ZTST_ALWAYS) ||
				   (cc.TEST.ZTST == ZTST_GEQUAL && t.m_eq.z && std::min(buf[check_index].XYZ.Z, max_z) == max_z);
		}
		bool UsingCs()
		{
			const GIFRegALPHA ALPHA = ctx.ALPHA;
			const bool blend_zero = (ALPHA.A == ALPHA.B || (ALPHA.C == 2 && ALPHA.FIX == 0) || (ALPHA.C == 0 && Alpha().max == 0));
			return (NeedsBlending() && ((ALPHA.IsUsingCs() && !blend_zero) || ctx.ALPHA.D == 0));
		}
		bool UsingAs() { return NeedsBlending() && ctx.ALPHA.IsUsingAs() && Alpha().max != 0; }
		bool IsOpaque()
		{
			if (prim.AA1)
				return false;
			if (!prim.ABE)
				return true;
			const u32 fmsk = GSLocalMemory::m_psm[ctx.FRAME.PSM].fmsk;
			if ((ctx.FRAME.FBMSK & fmsk) == (fmsk & 0x00FFFFFF))
				return true;
			int amin = 0, amax = 0xff;
			if (ctx.ALPHA.A != ctx.ALPHA.B)
			{
				if (ctx.ALPHA.C == 0)
				{
					amin = Alpha().min;
					amax = Alpha().max;
				}
				else if (ctx.ALPHA.C == 1)
				{
					if (ctx.FRAME.PSM == PSMCT24 || ctx.FRAME.PSM == PSMZ24)
						amin = amax = 0x80;
				}
				else if (ctx.ALPHA.C == 2)
				{
					amin = amax = ctx.ALPHA.FIX;
				}
			}
			return ctx.ALPHA.IsOpaque(amin, amax);
		}
		bool AnyPixelsDiscarded() const
		{
			return (denv.SCANMSK.MSK & 2) ||
				   (cc.TEST.ATE && cc.TEST.GetAFAIL(cc.FRAME.PSM) != AFAIL_FB_ONLY && cc.TEST.ATST != ATST_ALWAYS) ||
				   (cc.TEST.DATE && cc.FRAME.PSM != PSMCT24) || !DepthAlwaysPassing();
		}
		bool DiscardingDstRGB()
		{
			return ((!prim.ABE || IsOpaque() || ctx.ALPHA.IsBlack() || !ctx.ALPHA.IsCdInBlend()) &&
					((cc.FRAME.FBMSK & GSLocalMemory::m_psm[cc.FRAME.PSM].fmsk) & 0xFFFFFFu) == 0);
		}
		bool DiscardingDstAlpha() const
		{
			return ((!prim.ABE || ctx.ALPHA.C != 1) && ((cc.FRAME.FBMSK & GSLocalMemory::m_psm[cc.FRAME.PSM].fmsk) & 0xFF000000u) == 0) &&
				   (!cc.TEST.ATE || !(cc.TEST.ATST == ATST_NEVER && cc.TEST.AFAIL == AFAIL_RGB_ONLY && cc.FRAME.PSM == PSMCT32));
		}
		// m_env.CTXT[the next draw's context] (null when the index is not one: Draw's own reads would be out of range)
		const GSDrawingContext* NextCtx() const
		{
			const int i = (c.flush_reason == GSState::CONTEXTCHANGE) ? static_cast<int>(nenv.PRIM.CTXT) : c.backed_up_ctx;
			return (i == 0 || i == 1) ? &nenv.CTXT[i] : nullptr;
		}
		bool NextDrawMatchesShuffle(const GSDrawingContext& next) const
		{
			return !(((ctx.TEX0.U64 ^ next.TEX0.U64) & (~0x3FFF)) != 0 || ctx.TEX1.U64 != next.TEX1.U64 ||
					 ctx.CLAMP.U64 != next.CLAMP.U64 || ctx.TEST.U64 != next.TEST.U64 ||
					 ((ctx.FRAME.U64 ^ next.FRAME.U64) & (~0x1FF)) != 0 || ctx.ZBUF.ZMSK != next.ZBUF.ZMSK);
		}
		bool IsMipMapDraw() const { return ctx.TEX1.MXL > 0 && ctx.TEX1.MMIN >= 2 && ctx.TEX1.MMIN <= 5 && t.m_lod.y > 0; }

		// GSState::GetTextureMinMax (clamp_to_tsize false), without region repeat (X_REGION). covers: quads from the
		// origin (CalculatePrimitiveCoversWithoutGaps), whose texels a scissor cut leaves out.
		TexMinMaxResult TexMinMax(GIFRegTEX0 TEX0, GIFRegCLAMP CLAMP, bool linear, bool covers) const
		{
			const int tw = TEX0.TW, th = TEX0.TH;
			const int w = 1 << tw, h = 1 << th;
			const int tw_mask = (1 << tw) - 1, th_mask = (1 << th) - 1;
			GSVector4i tr(0, 0, w, h);
			const int wms = CLAMP.WMS, wmt = CLAMP.WMT;
			const int minu = static_cast<int>(CLAMP.MINU), minv = static_cast<int>(CLAMP.MINV);
			const int maxu = static_cast<int>(CLAMP.MAXU), maxv = static_cast<int>(CLAMP.MAXV);
			GSVector4i vr = tr;
			if (wms == CLAMP_REGION_CLAMP)
			{
				vr.x = minu;
				vr.z = maxu + 1;
			}
			if (wmt == CLAMP_REGION_CLAMP)
			{
				vr.y = minv;
				vr.w = maxv + 1;
			}
			tr = tr.runion(vr);
			u8 uses_border = 0;
			if (t.m_max.t.x >= FLT_MAX || t.m_min.t.x <= -FLT_MAX || t.m_max.t.y >= FLT_MAX || t.m_min.t.y <= -FLT_MAX)
			{
				uses_border = 0xF;
			}
			else
			{
				GSVector4 st = t.m_min.t.xyxy(t.m_max.t);
				if (linear)
				{
					st += GSVector4(-0.5f, 0.5f).xxyy();
					const u32 mask = (t.m_min.t.floor() == GSVector4::zero()).mask();
					if (mask & 1)
						st.x = st.max(GSVector4::zero()).x;
					if (mask & 2)
						st.y = st.max(GSVector4::zero()).y;
				}
				const GSVector2 pos_range(std::max(t.m_max.p.x - t.m_min.p.x, 1.0f), std::max(t.m_max.p.y - t.m_min.p.y, 1.0f));
				const GSVector2 uv_range(t.m_max.t.x - t.m_min.t.x, t.m_max.t.y - t.m_min.t.y);
				const GSVector2 grad(uv_range / pos_range);
				if (covers && grad.x == 1.0f && grad.y == 1.0f)
				{
					const GSVector4i int_rc(t.m_min.p.ceil().xyxy(t.m_max.p.floor()));
					const GSVector4i scissored_rc(int_rc.rintersect(ctx.scissor.in));
					if (!int_rc.eq(scissored_rc))
					{
						// (the GS compares the rounded ST: the same order)
						const GSVertex& v0 = buf[idx[0]];
						const GSVertex& v1 = buf[idx[1]];
						const GSVertex& v2 = buf[idx[2]];
						const float q0 = v0.RGBAQ.Q, q2 = v2.RGBAQ.Q;
						GSVector4 new_st = st;
						const bool swap_x = ((v0.ST.S / q0) < (v1.ST.S / q0) || (v0.ST.S / q0) < (v2.ST.S / q2)) !=
											(v0.XYZ.X < v1.XYZ.X || v0.XYZ.X < v2.XYZ.X);
						if (int_rc.left < scissored_rc.left)
							(swap_x ? new_st.z : new_st.x) += (swap_x ? -1.0f : 1.0f) * floor(static_cast<float>(scissored_rc.left - int_rc.left) * grad.x);
						if (int_rc.right > scissored_rc.right)
							(swap_x ? new_st.x : new_st.z) += (swap_x ? 1.0f : -1.0f) * floor(static_cast<float>(int_rc.right - scissored_rc.right) * grad.x);
						if (wms != CLAMP_REPEAT || (static_cast<int>(new_st.x) & ~tw_mask) == (static_cast<int>(new_st.z - 1) & ~tw_mask))
						{
							st.x = new_st.x;
							st.z = new_st.z;
						}
						const bool swap_y = ((v0.ST.T / q0) < (v1.ST.T / q0) || (v0.ST.T / q0) < (v2.ST.T / q2)) !=
											(v0.XYZ.Y < v1.XYZ.Y || v0.XYZ.Y < v2.XYZ.Y);
						if (int_rc.top < scissored_rc.top)
							(swap_y ? new_st.w : new_st.y) += (swap_y ? -1.0f : 1.0f) * floor(static_cast<float>(scissored_rc.top - int_rc.top) * grad.y);
						if (int_rc.bottom > scissored_rc.bottom)
							(swap_y ? new_st.y : new_st.w) += (swap_y ? 1.0f : -1.0f) * floor(static_cast<float>(int_rc.bottom - scissored_rc.bottom) * grad.y);
						if (wmt != CLAMP_REPEAT || (static_cast<int>(new_st.y) & ~th_mask) == (static_cast<int>(new_st.w - 1) & ~th_mask))
						{
							st.y = new_st.y;
							st.w = new_st.w;
						}
					}
				}
				const GSVector4i uv = GSVector4i(st.floor());
				uses_border = GSVector4::cast((uv < vr).blend32<0xc>(uv >= vr)).mask();
				const int inclusive_x_req = ((t.m_primclass < GS_TRIANGLE_CLASS) || (grad.x < 1.0f || (grad.x == 1.0f && t.m_max.p.x != floor(t.m_max.p.x)))) ? 1 : 0;
				const int inclusive_y_req = ((t.m_primclass < GS_TRIANGLE_CLASS) || (grad.y < 1.0f || (grad.y == 1.0f && t.m_max.p.y != floor(t.m_max.p.y)))) ? 1 : 0;
				switch (wms)
				{
					case CLAMP_REPEAT:
						if ((uv.x & ~tw_mask) == (uv.z & ~tw_mask))
						{
							vr.x = std::max(vr.x, uv.x & tw_mask);
							vr.z = std::min(vr.z, (uv.z & tw_mask) + inclusive_x_req);
						}
						break;
					case CLAMP_CLAMP:
					case CLAMP_REGION_CLAMP:
						if (vr.x < uv.x)
							vr.x = std::min(uv.x, vr.z - 1);
						if (vr.z > (uv.z + 1))
							vr.z = std::max(uv.z, vr.x) + inclusive_x_req;
						break;
					default:
						break;
				}
				switch (wmt)
				{
					case CLAMP_REPEAT:
						if ((uv.y & ~th_mask) == (uv.w & ~th_mask))
						{
							vr.y = std::max(vr.y, uv.y & th_mask);
							vr.w = std::min(vr.w, (uv.w & th_mask) + inclusive_y_req);
						}
						break;
					case CLAMP_CLAMP:
					case CLAMP_REGION_CLAMP:
						if (vr.y < uv.y)
							vr.y = std::min(uv.y, vr.w - 1);
						if (vr.w > (uv.w + 1))
							vr.w = std::max(uv.w, vr.y) + inclusive_y_req;
						break;
					default:
						break;
				}
			}
			vr = vr.rintersect(tr);
			if (vr.rempty())
			{
				const bool inc_x = vr.x < tr.z;
				const bool inc_y = vr.y < tr.w;
				vr = (vr + GSVector4i(inc_x ? 0 : -1, inc_y ? 0 : -1, inc_x ? 1 : 0, inc_y ? 1 : 0)).rintersect(tr);
			}
			else if (vr.xxzz().rempty())
			{
				const bool inc_x = vr.x < tr.z;
				vr = (vr + GSVector4i(inc_x ? 0 : -1, 0, inc_x ? 1 : 0, 0)).rintersect(tr);
			}
			else if (vr.yyww().rempty())
			{
				const bool inc_y = vr.y < tr.w;
				vr = (vr + GSVector4i(0, inc_y ? 0 : -1, 0, inc_y ? 1 : 0)).rintersect(tr);
			}
			return {vr, uses_border};
		}
	};

	// Target updates as GSTextureCache::Target makes them (on the native side's own copy).
	GSVector4i UnscaledRect(const TargetView& v) { return GSVector4i::loadh(v.unscaled); }
	u32 EndBlock(const TargetView& v) { return GSLocalMemory::GetEndBlockAddress(v.TEX0.TBP0, v.TEX0.TBW, v.TEX0.PSM, v.valid); }
	void UpdateValidity(TargetView& v, const GSVector4i& rect, bool can_resize)
	{
		if (v.valid.eq(GSVector4i::zero()))
		{
			v.valid = rect;
			v.end_block = EndBlock(v);
		}
		else if (can_resize)
		{
			v.valid = v.valid.runion(rect);
			v.end_block = EndBlock(v);
		}
	}
	void ResizeValidity(TargetView& v, const GSVector4i& rect)
	{
		if (!v.valid.eq(GSVector4i::zero()))
		{
			v.valid = v.valid.rintersect(rect);
			v.drawn = v.drawn.rintersect(rect);
			v.end_block = EndBlock(v);
		}
	}
	void UpdateDrawn(TargetView& v, const GSVector4i& rect, bool can_update_size)
	{
		if (v.drawn.rempty())
			v.drawn = rect.rintersect(v.valid);
		else if (can_update_size)
			v.drawn = v.drawn.runion(rect);
	}
	void UpdateValidChannels(TargetView& v, u32 psm, u32 fbmsk)
	{
		const GSLocalMemory::psm_t& p = GSLocalMemory::m_psm[psm];
		v.valid_alpha_low |= (p.trbpp == 32 && (fbmsk & 0x0F000000) != 0x0F000000) || (p.trbpp == 16);
		v.valid_alpha_high |= (p.trbpp == 32 && (fbmsk & 0xF0000000) != 0xF0000000) || (p.trbpp == 16);
		v.valid_rgb |= (p.trbpp >= 24 && (fbmsk & 0x00FFFFFF) != 0x00FFFFFF) || (p.trbpp == 16);
	}
	// Target::ResizeTexture's fields: a new texture (the GS's in shadow; live, the one the real resize makes after the
	// derivation, the view keeping the old one meanwhile) and the unscaled size, unless the scaled size is the same.
	void ResizeTexture(TargetView& v, int w, int h, GSTexture* texture_after)
	{
		const GSVector2i new_size(static_cast<int>(std::ceil(static_cast<float>(w) * v.scale)),
			static_cast<int>(std::ceil(static_cast<float>(h) * v.scale)));
		if (v.tex_size.x == new_size.x && v.tex_size.y == new_size.y)
			return;
		v.texture = texture_after;
		v.tex_size = new_size;
		v.unscaled = GSVector2i(w, h);
	}

	// ---- the comparison ----

	enum Group : u8 { G_PATH, G_TRACE, G_EARLY, G_MAIN, G_ALPHA2, G_SIZE, G_DS, G_RT, G_TARGETS, G_CONF, G_AFTER, G_STATE, G_COUNT };
	const char* const kGroupNames[G_COUNT] = {"path", "trace", "early", "source inputs", "alpha 2", "size / scale",
		"depth lookup", "colour lookup", "target updates", "draw config", "after the draw", "renderer after Draw"};

	struct Stats
	{
		u64 pairs = 0;           // pairs whose Draw ran (a capture of this pair)
		u64 declined[X_COUNT] = {};
		u64 compared[G_COUNT] = {};
		u64 differ[G_COUNT] = {};
		std::vector<std::string> evidence;
	};
	Stats g_st;

	struct Cmp
	{
		u64 pair;
		bool any = false;
		bool group_diff[G_COUNT] = {};
		void Field(Group g, const char* name, const void* gs, const void* nat, size_t size)
		{
			if (std::memcmp(gs, nat, size) == 0)
				return;
			if (!group_diff[g] && g_st.evidence.size() < 24)
			{
				std::string e = "  1e differs: pair " + std::to_string(pair) + ", " + kGroupNames[g] + ": " + name + " gs";
				char hex[16];
				const u8* a = static_cast<const u8*>(gs);
				const u8* b = static_cast<const u8*>(nat);
				for (size_t i = 0; i < size && i < 32; i++)
				{
					std::snprintf(hex, sizeof(hex), "%s%02x", (i % 4) ? "" : " ", a[i]);
					e += hex;
				}
				e += " native";
				for (size_t i = 0; i < size && i < 32; i++)
				{
					std::snprintf(hex, sizeof(hex), "%s%02x", (i % 4) ? "" : " ", b[i]);
					e += hex;
				}
				g_st.evidence.push_back(e + "\n");
			}
			group_diff[g] = true;
			any = true;
		}
		template <class T>
		void Eq(Group g, const char* name, const T& gs, const T& nat) { Field(g, name, &gs, &nat, sizeof(T)); }
		void Note(Group g, const std::string& what)
		{
			if (!group_diff[g] && g_st.evidence.size() < 24)
				g_st.evidence.push_back("  1e differs: pair " + std::to_string(pair) + ", " + kGroupNames[g] + ": " + what + "\n");
			group_diff[g] = true;
			any = true;
		}
		void View(Group g, const char* which, const TargetView& gs, const TargetView& nat)
		{
			std::string n = which;
			const auto f = [&](const char* field, const auto& a, const auto& b) { Eq(g, (n + "." + field).c_str(), a, b); };
			f("id", gs.id, nat.id);
			f("texture", gs.texture, nat.texture);
			f("tex_size", gs.tex_size, nat.tex_size);
			f("TEX0", gs.TEX0.U64, nat.TEX0.U64);
			f("unscaled", gs.unscaled, nat.unscaled);
			f("scale", gs.scale, nat.scale);
			f("age", gs.age, nat.age);
			f("end_block", gs.end_block, nat.end_block);
			f("32bits", gs.b32, nat.b32);
			f("alpha_max", gs.alpha_max, nat.alpha_max);
			f("alpha_min", gs.alpha_min, nat.alpha_min);
			f("alpha_range", gs.alpha_range, nat.alpha_range);
			f("valid_alpha_low", gs.valid_alpha_low, nat.valid_alpha_low);
			f("valid_alpha_high", gs.valid_alpha_high, nat.valid_alpha_high);
			f("valid_rgb", gs.valid_rgb, nat.valid_rgb);
			f("rt_alpha_scale", gs.rt_alpha_scale, nat.rt_alpha_scale);
			f("downscaled", gs.downscaled, nat.downscaled);
			f("last_draw", gs.last_draw, nat.last_draw);
			f("modxy", gs.modxy, nat.modxy);
			f("valid", gs.valid, nat.valid);
			f("drawn", gs.drawn, nat.drawn);
			const size_t gd = gs.dirty.size(), nd = nat.dirty.size();
			f("dirty", gd, nd);
		}
	};
}

namespace
{
	// Where Derive's cache answers come from (rung5-map.md "L2's design"): in shadow the GS's own, captured in its Draw;
	// live (HW::Live) the real calls, made with the inputs Derive put in `n`. false: the GS's Draw stopped before that
	// point (shadow only: X_GS_ELSEWHERE).
	struct Oracle
	{
		virtual void Clut(const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA) = 0; // GSClut::Read32 (Draw's, before TryAlphaTest)
		virtual bool Source(Capture& n, SourceView& src) = 0;                 // LookupSource
		virtual bool Size(Capture& n, GSVector2i& t_size) = 0;                // GSTextureCache::GetTargetSize
		virtual bool Depth(Capture& n, TargetView& ds) = 0;                   // LookupDrawTarget (ZBUF)
		virtual bool Colour(Capture& n, TargetView& rt, TargetView& ds) = 0;  // LookupDrawTarget (FRAME); ds as it left it
		virtual bool Combine(Capture& n, TargetView& rt, TargetView& ds) = 0; // CombineAlignedInsideTargets x2 (n.*_mid_pre)
		virtual GSTexture* Resized(bool depth, const TargetView& v) = 0;     // the texture after ResizeTexture
		virtual void SourceDraw(SourceView& srd) = 0;                        // the source as the target lookups left it
		virtual bool Live() const { return false; }                          // live: the native draw replaces the GS's

	protected:
		~Oracle() = default;
	};

	// Shadow: the GS's answers, as its Draw captured them.
	struct CaptureOracle final : Oracle
	{
		const Capture& c;
		explicit CaptureOracle(const Capture& capture)
			: c(capture)
		{
		}
		void Clut(const GIFRegTEX0&, const GIFRegTEXA&) override {} // the GS's Draw read it
		bool Source(Capture&, SourceView& src) override
		{
			src = c.src;
			return c.site >= S_SRC_OUT;
		}
		bool Size(Capture&, GSVector2i& t_size) override
		{
			t_size = c.t_size;
			return c.site >= S_SCALE;
		}
		bool Depth(Capture&, TargetView& ds) override
		{
			ds = c.ds_pre;
			return c.site >= S_DS_OUT;
		}
		bool Colour(Capture&, TargetView& rt, TargetView& ds) override
		{
			rt = c.rt_pre;
			ds = c.ds_rt;
			return c.site >= S_RT_OUT;
		}
		bool Combine(Capture&, TargetView& rt, TargetView& ds) override
		{
			rt = c.rt_mid;
			ds = c.ds_mid;
			return c.site >= S_MID;
		}
		GSTexture* Resized(bool depth, const TargetView&) override { return depth ? c.ds_draw.texture : c.rt_draw.texture; }
		void SourceDraw(SourceView& srd) override { srd = c.src_draw; }
	};

	// GSRendererHW::Draw's main path for the pair's draw, from Draw's entry, with the native draw's own vertices and
	// trace; `n` gets every value the GS's capture has, at the same sites. The cache's answers come from `o`.
	Decline Derive(Der& d, Capture& n, Oracle& o)
	{
		const Capture& c = d.c;
		const RendererState& r = d.r;
		const GIFRegPRIM& prim = d.prim;
		const GSDrawingContext& ctx = d.ctx;
		GSVertexTrace& t = d.t;
		Cached& cc = d.cc;
		n.site = S_ENTRY;

		// ---- Draw's entry, up to its early skips ----
		if (c.channel_shuffle || c.colclip)
			return X_STATE;
		if (c.gsc || GSConfig.SkipDrawEnd > 0 || c.skip > 0) // IsBadFrame
			return X_STATE;
		if (!StripOrFan(prim.PRIM) || (prim.TME ? prim.FST : cc.FRAME.FBP == cc.ZBUF.ZBP) || prim.AA1)
			return X_PRIM;
		// (the depth-of-field skip and the lone black point: sprites and points only)
		if (GSLocalMemory::m_psm[ctx.FRAME.PSM].bpp == 16) // DetectTextureShuffle's frame
			return X_FRAME;
		if (GSConfig.UserHacks_RewriteLargeSTCoords)
			return X_CONFIG;
		if ((cc.FRAME.PSM & 0xF) == PSMCT24 && ctx.TEST.DATE)
			return X_FRAME;
		u32 fm = cc.FRAME.FBMSK;
		u32 zm = (cc.ZBUF.ZMSK || cc.TEST.ZTE == 0 || (cc.TEST.ATE && cc.TEST.ATST == ZTST_NEVER && cc.TEST.AFAIL != AFAIL_ZB_ONLY)) ? 0xffffffffu : 0;
		const u32 fm_mask = GSLocalMemory::m_psm[cc.FRAME.PSM].fmsk;
		const GSLocalMemory::psm_t& tex_psm = GSLocalMemory::m_psm[cc.TEX0.PSM];
		if (prim.TME && tex_psm.pal > 0)
		{
			// GSClut::Read32(TEX0, TEXA): the palette Draw loads here (live: the oracle's call; a repeat does nothing)
			o.Clut(cc.TEX0, cc.TEXA);
			if (r.clut->GetGPUTexture())
				d.CalcAlpha(0, 255);
		}
		cc.TEST.ATE = cc.TEST.ATE && !d.TryAlpha(fm, zm);
		n.ate_amin = d.Alpha().min;
		n.ate_amax = d.Alpha().max;
		cc.FRAME.FBMSK = fm;
		cc.ZBUF.ZMSK = zm != 0;
		bool no_rt = (!cc.TEST.DATE && !d.IsRTWritten());
		const bool all_depth_tests_pass = d.DepthAlwaysPassing();
		bool no_ds = (zm != 0 && all_depth_tests_pass) || (no_rt && zm != 0);
		if (no_ds || all_depth_tests_pass)
			cc.TEST.ZTST = ZTST_ALWAYS;
		if (no_rt && no_ds)
			return X_NO_OUTPUT;
		GSVector4i m_r = GSVector4i((t.m_min.p.upld(t.m_max.p) + GSVector4::cxpr(0.4f)).round<Round_NearestInt>());
		m_r = m_r.blend8(m_r + GSVector4i::cxpr(0, 0, 1, 1), (m_r.xyxy() == m_r.zwzw()));
		n.r_ns = m_r;
		m_r = m_r.rintersect(ctx.scissor.in);
		if (m_r.rempty())
			return X_EMPTY_RECT;
		n.site = S_EARLY;
		n.fm = fm;
		n.zm = zm;
		n.ate = cc.TEST.ATE;
		n.ztst = static_cast<u8>(cc.TEST.ZTST);
		n.no_rt = no_rt;
		n.no_ds = no_ds;
		n.texture_shuffle = false;
		n.r = m_r;

		// ---- the main path ----
		const bool process_texture = prim.TME && !(d.NeedsBlending() && ctx.ALPHA.IsBlack() && !cc.TEX0.TCC) &&
									 !(no_rt && (!cc.TEST.ATE || cc.TEST.ATST <= ATST_ALWAYS));
		if (GSConfig.UserHacks_CPUSpriteRenderBW != 0 && !(no_rt || !no_ds)) // CanUseSwPrimRender past its first checks
			return X_CONFIG;
		// IsConstantDirectWriteMemClear: a textured draw is no clear (NotClear), plain quads can be
		if (!prim.TME && !(d.denv.SCANMSK.MSK & 2) && !cc.TEST.ATE && !cc.TEST.DATE && (!cc.TEST.ZTE || cc.TEST.ZTST == ZTST_ALWAYS) &&
			t.m_eq.rgba == 0xFFFF && (!prim.FGE || t.m_min.p.w == 255.0f) && pcsx2gs::TrianglesAreQuads(d.buf.data(), d.idx.data(), d.idx.size()))
			return X_CLEAR;
		// CalculatePrimitiveCoversWithoutGaps for triangles: gaps unless at the origin and in sixes that are quads (full-screen
		// 2D, effects and scenery over the screen's top left corner)
		if (m_r.x == 0 && m_r.y == 0 && (d.idx.size() % 6) == 0 && !pcsx2gs::g_nativeQuads.load(std::memory_order_relaxed))
			return X_QUADS;
		const bool full_cover = m_r.x == 0 && m_r.y == 0 && pcsx2gs::TrianglesAreQuads(d.buf.data(), d.idx.data(), d.idx.size());
		g_covered += full_cover;
		const u8 covers = static_cast<u8>(full_cover ? GSState::FullCover : GSState::GapsFound);
		const bool not_writing_to_all = !full_cover || d.AnyPixelsDiscarded() || !all_depth_tests_pass;
		const bool preserve_depth = not_writing_to_all || (!no_ds && (!all_depth_tests_pass || !cc.DepthWrite() || cc.TEST.ATE));
		const u32 frame_end_bp = GSLocalMemory::GetUnwrappedEndBlockAddress(cc.FRAME.Block(), cc.FRAME.FBW, cc.FRAME.PSM, m_r);
		const bool tex_is_rt = (process_texture && cc.TEX0.TBP0 >= cc.FRAME.Block() && cc.TEX0.TBP0 < frame_end_bp);
		bool preserve_rt_rgb = (!no_rt && (!d.DiscardingDstRGB() || not_writing_to_all || tex_is_rt));
		bool preserve_rt_alpha = (!no_rt && (!d.DiscardingDstAlpha() || not_writing_to_all ||
												(tex_is_rt && GSLocalMemory::m_psm[cc.TEX0.PSM].trbpp != 24)));
		const bool force_preload = GSConfig.PreloadFrameWithGSData;
		if (GSConfig.UserHacks_CPUCLUTRender > 0 || GSConfig.UserHacks_GPUTargetCLUTMode != GSGPUTargetCLUTMode::Disabled)
			return X_CONFIG;
		n.site = S_MAIN;
		n.process_texture = process_texture;
		n.covers = covers;
		n.preserve_depth = preserve_depth;
		n.preserve_rgb = preserve_rt_rgb;
		n.preserve_alpha = preserve_rt_alpha;
		n.force_preload = force_preload;
		// (a channel shuffle needs sprites)
		if (c.split_clear || c.split_texture_shuffle)
			return X_STATE;
		// No texture (rung 5 "no texture used", K Dec 5): Draw goes on without a source (its m_process_texture false: the
		// texture is off, or (below) the draw needs nothing from it), the shader's TFX 4 (the vertex colour)
		bool have_src = process_texture;
		n.no_texture = process_texture ? 0 : 1;
		n.src_FRAME = cc.FRAME; // GetTargetSize's frame (m_cached_ctx.FRAME), with or without a source
		// no colour target (a frame fully masked, or a draw that leaves the colour as it is: IsRTWritten): the GS's Draw
		// goes on with the depth target alone; mirrored live (the characters' depth-only pass, rung5-map.md "Characters
		// C2"; KAMITE_NATIVE_NO_RT=0: to the GS); the shadow's capture has no colour sites for it
		const bool no_rt_native = o.Live() && pcsx2gs::g_nativeNoRt.load(std::memory_order_relaxed);
		if (no_ds || (no_rt && !no_rt_native))
			return X_NO_TARGETS;

		// the texture: the source lookup's inputs (Draw's `if (m_process_texture)` block)
		const GIFRegTEX0 TEX0 = cc.TEX0;
		const GIFRegCLAMP MIP_CLAMP = cc.CLAMP;
		TexMinMaxResult tmm = {};
		bool possible_shuffle = false; // the shuffle target needs a 16-bit frame, the channel shuffle sprites
		SourceView src;
		if (have_src)
		{
		if (r.mipmap && d.IsMipMapDraw())
			return X_MIPMAP;
		if (MIP_CLAMP.WMS == CLAMP_REGION_REPEAT || MIP_CLAMP.WMT == CLAMP_REGION_REPEAT)
			return X_REGION;
		tmm = d.TexMinMax(TEX0, MIP_CLAMP, t.IsLinear(), full_cover);
		if (GSConfig.UserHacks_EstimateTextureRegion && (prim.FST || (MIP_CLAMP.WMS == CLAMP_CLAMP && MIP_CLAMP.WMT == CLAMP_CLAMP)) &&
			TEX0.TW >= 9 && TEX0.TH >= 9 && MIP_CLAMP.WMS < CLAMP_REGION_CLAMP && MIP_CLAMP.WMT < CLAMP_REGION_CLAMP &&
			((t.m_max.t >= GSVector4(512.0f)).mask() & 0x3) == 0)
			return X_CONFIG;
		const bool need_aem_color = tex_psm.trbpp <= 24 && tex_psm.pal == 0 &&
									((d.NeedsBlending() && ctx.ALPHA.C == 0) || d.DiscardingDstAlpha()) && cc.TEXA.AEM;
		const u32 color_mask = (t.m_max.c > GSVector4i::zero()).mask();
		const bool texture_function_color = cc.TEX0.TFX == TFX_DECAL || (color_mask & 0xFFF) || (cc.TEX0.TFX > TFX_DECAL && (color_mask & 0xF000));
		const bool texture_function_alpha = cc.TEX0.TFX != TFX_MODULATE || (color_mask & 0xF000);
		const bool color_used = ((texture_function_color && (!prim.ABE || (d.NeedsBlending() && d.UsingCs())) &&
									 ((cc.FRAME.FBMSK & (fm_mask & 0x00FFFFFF)) != (fm_mask & 0x00FFFFFF))) ||
								 need_aem_color);
		const bool alpha_used = (ctx.TEX0.TCC && texture_function_alpha) &&
								((d.NeedsBlending() && d.UsingAs()) || (cc.TEST.ATE && cc.TEST.ATST > ATST_ALWAYS) ||
									(cc.FRAME.FBMSK & (fm_mask & 0xFF000000)) != (fm_mask & 0xFF000000));
		const u32 chmask = GSUtil::GetChannelMask(ctx.TEX0.PSM);
		const bool req_color = (chmask & 0x7) && color_used;
		const bool req_alpha = (chmask == 0x8 && (color_used || alpha_used)) || ((chmask & 0x8) && alpha_used);
		n.req_color = req_color;
		n.req_alpha = req_alpha;
		if (!req_color && !req_alpha)
		{
			// Draw: m_process_texture = false, possible_shuffle = false (the source block ends here)
			have_src = false;
			possible_shuffle = false;
			n.no_texture = 2;
		}
		else
		{
		if (tex_psm.depth)
			return X_DEPTH_SOURCE;
		n.site = S_SRC_IN;
		n.src_called = true;
		n.src_TEX0 = TEX0;
		n.src_TEXA = cc.TEXA;
		n.src_CLAMP = MIP_CLAMP;
		n.coverage = tmm.coverage;
		n.uses_boundary = tmm.uses_boundary;
		n.hash_lod = GSConfig.HWMipmap || GSConfig.TriFilter == TriFiltering::Forced;
		n.hash_lod_range = GSVector2i(0, 0);
		n.possible_shuffle = possible_shuffle;
		n.linear = t.IsLinear();

		// ---- the source: the cache's answer ----
		if (!o.Source(n, src))
			return X_GS_ELSEWHERE;
		if (!src.id)
			return X_SRC_FAILED;
		n.site = S_SRC_OUT;
		n.src = src;
		if (src.target || src.from_target || src.shared_texture)
		{
			// the swap's step 3 (dev): what the cache made of a texture on a target, for the new renderer to mirror (the first 8)
			static u32 s_logged = 0;
			if (s_logged < 8u)
			{
				++s_logged;
				const GSTextureCache::Target* ft = static_cast<const GSTextureCache::Target*>(src.from_target);
				std::fprintf(stderr,
					"[native] source from target: TEX0 %016llx CLAMP %016llx; source %dx%d (texture %dx%d) scale %.2f target %d direct %d shared %d "
					"b32 %d region %016llx valid %d,%d-%d,%d alpha %d %u-%u; from TBP0 %x TBW %u PSM %x rt alpha scale %d valid %d,%d-%d,%d\n",
					static_cast<unsigned long long>(TEX0.U64), static_cast<unsigned long long>(MIP_CLAMP.U64), src.unscaled.x, src.unscaled.y,
					src.tex_size.x, src.tex_size.y, src.scale, src.target ? 1 : 0, src.target_direct ? 1 : 0, src.shared_texture ? 1 : 0,
					src.b32 ? 1 : 0, static_cast<unsigned long long>(src.region), src.valid_rect.x, src.valid_rect.y, src.valid_rect.z,
					src.valid_rect.w, src.valid_alpha_minmax ? 1 : 0, src.alpha_min, src.alpha_max, ft ? ft->m_TEX0.TBP0 : 0xFFFFu,
					ft ? ft->m_TEX0.TBW : 0u, ft ? ft->m_TEX0.PSM : 0u, ft ? (ft->m_rt_alpha_scale ? 1 : 0) : -1, ft ? ft->m_valid.x : 0,
					ft ? ft->m_valid.y : 0, ft ? ft->m_valid.z : 0, ft ? ft->m_valid.w : 0);
			}
			return X_SRC_TARGET;
		}
		if (src.valid_alpha_minmax)
		{
			d.CalcAlpha(src.alpha_min, src.alpha_max);
			n.ate2_valid = cc.TEST.ATE;
			n.ate2_amin = d.Alpha().min;
			n.ate2_amax = d.Alpha().max;
			u32 new_fm = ctx.FRAME.FBMSK;
			u32 new_zm = (cc.ZBUF.ZMSK || cc.TEST.ZTE == 0 || (cc.TEST.ATE && cc.TEST.ATST == ZTST_NEVER && cc.TEST.AFAIL != AFAIL_ZB_ONLY)) ? 0xffffffffu : 0;
			if (cc.TEST.ATE && d.TryAlpha(new_fm, new_zm))
			{
				cc.TEST.ATE = false;
				cc.FRAME.FBMSK = new_fm;
				cc.ZBUF.ZMSK = (new_zm != 0);
				fm = new_fm;
				zm = new_zm;
				no_rt = no_rt || (!cc.TEST.DATE && !d.IsRTWritten());
				no_ds = no_ds || (zm != 0 && all_depth_tests_pass) ||
						(!no_rt && cc.FRAME.FBP == cc.ZBUF.ZBP && !prim.TME && zm == 0 && (fm & fm_mask) == 0 && cc.TEST.ZTE) ||
						(no_rt && zm != 0);
			}
			else
			{
				no_rt = no_rt || (!cc.TEST.DATE && !d.IsRTWritten());
				no_ds = no_ds || (!no_rt && cc.FRAME.FBP == cc.ZBUF.ZBP && !prim.TME && zm == 0 && (fm & fm_mask) == 0 && cc.TEST.ZTE) ||
						(no_rt && zm != 0);
			}
			if (no_rt && no_ds)
				return X_LATE_CANCEL;
		}
		} // the source (req_color || req_alpha)
		} // have_src
		n.site = S_ALPHA2;
		n.ate_after = cc.TEST.ATE;
		n.fm2 = fm;
		n.zm2 = zm;
		n.no_rt2 = no_rt;
		n.no_ds2 = no_ds;
		if (no_ds || (no_rt && !no_rt_native))
			return X_NO_TARGETS;

		// ---- the target size and scale ----
		const bool output_black = d.NeedsBlending() && ((ctx.ALPHA.A == 1 && ctx.ALPHA.D > 1) || (ctx.ALPHA.IsBlack() && ctx.ALPHA.D != 1)) &&
								  d.denv.COLCLAMP.CLAMP == 1;
		const bool can_expand = !(cc.ZBUF.ZMSK && output_black);
		{
			// GetValidSize(src, possible_shuffle)
			const GSDrawingContext* next = d.NextCtx();
			if (!next)
				return X_STATE;
			int height = std::min<int>(ctx.scissor.in.w, m_r.w);
			const GSLocalMemory::psm_t& frame_psm = GSLocalMemory::m_psm[cc.FRAME.PSM];
			const int pages = ((GSLocalMemory::GetEndBlockAddress(cc.FRAME.Block(), cc.FRAME.FBW, cc.FRAME.PSM, m_r) + 1) - cc.FRAME.Block()) >> 5;
			if (c.backed_up_ctx < 0 || c.backed_up_ctx > 1)
				return X_STATE;
			if (cc.FRAME.FBW > 1 && m_r.height() == frame_psm.pgs.y && (pages % cc.FRAME.FBW) == 0 &&
				d.nenv.CTXT[c.backed_up_ctx].FRAME.FBP == (cc.FRAME.FBP + pages) && d.NextDrawMatchesShuffle(*next))
				height = std::max<int>(ctx.scissor.in.w, height);
			int width = std::min(std::max<int>(cc.FRAME.FBW, 1) * 64, ctx.scissor.in.z);
			// IsPageCopy (with a source): a page copy's size follows its source
			if (have_src && prim.TME && next->TEX0.TBP0 == (cc.TEX0.TBP0 + 0x20) && next->FRAME.FBP == (cc.FRAME.FBP + 0x1) && d.NextDrawMatchesShuffle(*next))
				return X_PAGE_COPY;
			width = Common::AlignUpPow2(width, frame_psm.pgs.x);
			height = Common::AlignUpPow2(height, frame_psm.pgs.y);
			// (the texture shuffle's halving needs sprites)
			constexpr int valid_max_size = 2047;
			if ((width > valid_max_size) || (height > valid_max_size))
			{
				width = std::min(width, valid_max_size);
				height = std::min(height, valid_max_size);
			}
			n.valid_size = GSVector2i(width, height);
			n.can_expand = can_expand;
		}
		GSVector2i t_size; // the height cache's answer (GSTextureCache::GetTargetSize)
		if (!o.Size(n, t_size))
			return X_GS_ELSEWHERE;
		const GSVector4i t_size_rect = GSVector4i::loadh(t_size);
		const GSVector4i unclamped_draw_rect = m_r;
		float target_scale = r.upscale;
		int scale_draw = 0;
		const bool scaled_copy = false;
		if (GSConfig.UserHacks_NativeScaling != GSNativeScaling::Off)
		{
			// IsScalingDraw(src, no gaps: false)
			const GSVector2i draw_size = GSVector2i(t.m_max.p.x - t.m_min.p.x, t.m_max.p.y - t.m_min.p.y);
			GSVector2i tex_size = GSVector2i(t.m_max.t.x - t.m_min.t.x, t.m_max.t.y - t.m_min.t.y);
			tex_size.x = std::min(tex_size.x, 1 << cc.TEX0.TW);
			tex_size.y = std::min(tex_size.y, 1 << cc.TEX0.TH);
			const bool is_recursive = cc.FRAME.Block() == cc.TEX0.TBP0;
			if (tex_size.x == 0 || tex_size.y == 0 || draw_size.x == 0 || draw_size.y == 0)
				scale_draw = 0;
			else if (!have_src)
				scale_draw = -1;
			else
			{
				const bool no_resize = (std::abs(draw_size.x - tex_size.x) <= 1 && std::abs(draw_size.y - tex_size.y) <= 1);
				const bool can_maintain = no_resize || d.idx.size() == 2;
				if (can_maintain) // a source that is not a target
					scale_draw = -1;
				else
				{
					const bool next_tex0_is_draw = d.nenv.PRIM.TME && d.nenv.CTXT[d.nenv.PRIM.CTXT].TEX0.TBP0 == cc.FRAME.Block() &&
												   d.nenv.CTXT[d.nenv.PRIM.CTXT].TEX1.MMAG == 1;
					if (!prim.TME || (ctx.TEX1.MMAG != 1 && !next_tex0_is_draw) || t.m_primclass < GS_TRIANGLE_CLASS ||
						(is_recursive && !m_r.rintersect(GSVector4i(t.m_min.t.x, t.m_min.t.y, t.m_max.t.x, t.m_max.t.y)).rempty()) ||
						d.IsMipMapDraw() || GSLocalMemory::m_psm[cc.TEX0.PSM].trbpp <= 8)
						scale_draw = 0;
					else
						return X_SCALING; // its downscale / upscale tests: not mirrored (the strip's textures are 4 / 8-bit)
				}
			}
			if (target_scale > 1.0f && scale_draw > 0)
				return X_SCALING;
			const GSVector2i res = r.resolution;
			if (scale_draw == -1 && have_src &&
				((static_cast<int>(cc.FRAME.FBW * 64) <= (res.x >> 1) &&
					 (GSVector4i(t.m_min.p).xyxy() == GSVector4i(t.m_min.t).xyxy()).alltrue() &&
					 (GSVector4i(t.m_max.p).xyxy() == GSVector4i(t.m_max.t).xyxy()).alltrue()) ||
					possible_shuffle))
				return X_SCALING; // the scaled copy
		}
		// (the channel shuffle's scale; the native palette draw needs no depth)
		n.site = S_SCALE;
		n.t_size = t_size;
		n.target_scale = target_scale;
		n.scale_draw = scale_draw;
		n.scaled_copy = scaled_copy;
		n.downscale_source = false;

		if (!have_src && tex_is_rt)
		{
			preserve_rt_rgb = (!no_rt && (!d.DiscardingDstRGB() || not_writing_to_all));
			preserve_rt_alpha = (!no_rt && (!d.DiscardingDstAlpha() || not_writing_to_all));
		}

		// ---- the depth target ----
		GIFRegTEX0 ZBUF_TEX0;
		ZBUF_TEX0.U64 = 0;
		ZBUF_TEX0.TBP0 = cc.ZBUF.Block();
		ZBUF_TEX0.TBW = cc.FRAME.FBW;
		ZBUF_TEX0.PSM = cc.ZBUF.PSM;
		n.site = S_DS_IN;
		n.ds_TEX0 = ZBUF_TEX0;
		n.ds_size = t_size;
		n.ds_scale = target_scale;
		n.ds_used = cc.DepthWrite();
		n.ds_force_preload = force_preload;
		n.ds_preserve = preserve_depth;
		n.ds_rect = unclamped_draw_rect;
		n.ds_shuffle = false;
		n.ds_clear = false;
		n.ds_preserve_scale = !no_rt;
		n.ds_src = src.id;
		TargetView ds;
		if (!o.Depth(n, ds))
			return X_GS_ELSEWHERE;
		if (!ds.id)
			return X_DS_CREATE;
		n.site = S_DS_OUT;
		ZBUF_TEX0.TBW = cc.FRAME.FBW;
		if (((zm && cc.TEST.ZTST > ZTST_ALWAYS) || (t.m_eq.z && cc.TEST.ZTST == ZTST_GEQUAL)) && GSLocalMemory::m_psm[cc.ZBUF.PSM].trbpp == 32)
			return X_DS_ALPHA;

		// ---- the colour target (none: the GS's Draw skips this whole block, `if (!no_rt)`) ----
		GIFRegTEX0 FRAME_TEX0;
		FRAME_TEX0.U64 = 0;
		FRAME_TEX0.TBP0 = cc.FRAME.Block();
		FRAME_TEX0.TBW = cc.FRAME.FBW;
		FRAME_TEX0.PSM = cc.FRAME.PSM;
		TargetView rt;
		bool preserve_rt_color = false;
		if (no_rt)
		{
			// the depth target at an offset (Draw's `no_rt && ds->m_TEX0.TBP0 != ZBUF.Block()`): not mirrored
			if (ds.TEX0.TBP0 != cc.ZBUF.Block())
				return X_OFFSET;
			if (ds.scale != target_scale) // Draw asserts they are equal
				return X_DS_SCALE;
			n.site = S_POST;
			n.r_clamped = m_r; // not clamped to the target size (that is in the colour block)
			n.scale_after = target_scale;
			n.preserve_alpha_final = false;
		}
		else
		{
			if (!possible_shuffle && !c.split_texture_shuffle)
				m_r = m_r.rintersect(t_size_rect);
			const GSVector4i lookup_rect = unclamped_draw_rect;
			const bool preserve_downscale_draw = GSConfig.UserHacks_NativeScaling != GSNativeScaling::Off && std::abs(scale_draw) == 1 && !scaled_copy;
			n.site = S_RT_IN;
			n.rt_TEX0 = FRAME_TEX0;
			n.rt_size = t_size;
			n.rt_scale = ((have_src && src.scale != 1) && (GSConfig.UserHacks_NativeScaling == GSNativeScaling::Normal || GSConfig.UserHacks_NativeScaling == GSNativeScaling::NormalUpscaled) && !possible_shuffle) ?
							 r.upscale :
							 target_scale;
			n.rt_fm = fm;
			n.rt_force_preload = force_preload;
			n.rt_preserve_rgb = preserve_rt_rgb;
			n.rt_preserve_alpha = preserve_rt_alpha;
			n.rt_rect = lookup_rect;
			n.rt_possible_shuffle = possible_shuffle;
			n.rt_clear = false;
			n.rt_preserve_scale = GSConfig.UserHacks_NativeScaling != GSNativeScaling::Off && preserve_downscale_draw;
			n.rt_src = src.id;
			n.rt_ds = ds.id;
			n.rt_offset = static_cast<int>(cc.ZBUF.Block() - ds.TEX0.TBP0);
			if (!o.Colour(n, rt, ds)) // ds: the depth target as the colour lookup left it (it is given the depth target)
				return X_GS_ELSEWHERE;
			if (!rt.id)
				return X_RT_CREATE;
			n.site = S_RT_OUT;
			if (rt.TEX0.TBP0 != cc.FRAME.Block())
				return X_OFFSET;
			if ((cc.ZBUF.Block() - ds.TEX0.TBP0) != (cc.FRAME.Block() - rt.TEX0.TBP0) || (c.tempz && c.tempz_zbp == ds.TEX0.TBP0))
				return X_TEMPZ;
			target_scale = rt.scale;
			if (ds.scale != target_scale)
				return X_DS_SCALE;
			preserve_rt_alpha |= (GSLocalMemory::m_psm[cc.FRAME.PSM].trbpp == 24 && (rt.valid_alpha_low || rt.valid_alpha_high));
			preserve_rt_color = preserve_rt_rgb || preserve_rt_alpha;
			n.site = S_POST;
			n.r_clamped = m_r;
			n.scale_after = target_scale;
			n.preserve_alpha_final = preserve_rt_alpha;
		}

		// ---- after the lookups (DetectTextureShuffleSecondPass: a 32-bit frame is none) ----
		if (have_src)
		{
			const int tw = 1 << TEX0.TW, th = 1 << TEX0.TH;
			const GSVector2i unscaled_size = src.unscaled;
			if (cc.CLAMP.WMS == CLAMP_REPEAT && (tmm.uses_boundary & TexMinMaxResult::USES_BOUNDARY_U) && unscaled_size.x != tw)
				return X_CLAMP_FIX;
			if (cc.CLAMP.WMT == CLAMP_REPEAT && (tmm.uses_boundary & TexMinMaxResult::USES_BOUNDARY_V) && unscaled_size.y != th)
				return X_CLAMP_FIX;
		}
		if (!no_rt)
			rt.b32 = GSLocalMemory::m_psm[cc.FRAME.PSM].bpp != 16;
		ds.b32 = GSLocalMemory::m_psm[cc.ZBUF.PSM].bpp != 16;
		const GSLocalMemory::psm_t& frame_psm = GSLocalMemory::m_psm[cc.FRAME.PSM];
		{
			const u32 frame_mask = (cc.FRAME.FBMSK & frame_psm.fmsk);
			const bool valid_width_change = !no_rt && rt.TEX0.TBW != FRAME_TEX0.TBW && (frame_mask != (frame_psm.fmsk & 0x00FFFFFF) || rt.valid_rgb == false);
			if (valid_width_change)
				return X_WIDTH;
			if (!no_rt && (FRAME_TEX0.TBW != 1 || (m_r.width() > frame_psm.pgs.x || m_r.height() > frame_psm.pgs.y) || (scale_draw == 1 && !scaled_copy)))
			{
				FRAME_TEX0.TBP0 = rt.TEX0.TBP0;
				if (GSConfig.UserHacks_TargetPageRearranging && FRAME_TEX0.TBW != rt.TEX0.TBW)
					return X_WIDTH;
				rt.TEX0 = FRAME_TEX0;
			}
			if (ZBUF_TEX0.TBW != 1 || (m_r.width() > frame_psm.pgs.x || m_r.height() > frame_psm.pgs.y) || (scale_draw == 1 && !scaled_copy))
			{
				ZBUF_TEX0.TBP0 = ds.TEX0.TBP0;
				if (GSConfig.UserHacks_TargetPageRearranging && ZBUF_TEX0.TBW != ds.TEX0.TBW)
					return X_WIDTH;
				ds.TEX0 = ZBUF_TEX0;
			}
		}
		n.site = S_MID_PRE;
		n.rt_mid_pre = rt;
		n.ds_mid_pre = ds;
		// CombineAlignedInsideTargets(rt, src), (ds, src): the cache's; the targets as it left them
		if (!o.Combine(n, rt, ds))
			return X_GS_ELSEWHERE;
		n.site = S_MID;
		if (!no_rt)
			UpdateValidChannels(rt, rt.TEX0.PSM, fm);
		UpdateValidChannels(ds, ZBUF_TEX0.PSM, zm);
		if (cc.TEST.DATE && cc.TEST.DATM)
			return X_FRAME;
		const GSVector4i update_rect = m_r;
		const int size_max = GSConfig.UserHacks_TargetPageRearranging ? 999999 : 2048;
		const int new_w = std::min(size_max, std::max(t_size.x, std::max(no_rt ? 0 : rt.unscaled.x, ds.unscaled.x)));
		const int new_h = std::min(size_max, std::max(t_size.y, std::max(no_rt ? 0 : rt.unscaled.y, ds.unscaled.y)));
		n.new_w = new_w;
		n.new_h = new_h;
		n.merge_targets = false;
		if (!no_rt)
		{
			const u32 old_end_block = rt.end_block;
			const bool new_rect = rt.valid.rempty();
			const bool new_height = new_h > rt.unscaled.y;
			const bool merge_targets = (new_w > rt.unscaled.x || new_h > rt.unscaled.y || !m_r.rintersect(rt.valid).eq(m_r)) &&
									   GSConfig.UserHacks_TextureInsideRt >= GSTextureInRtMode::InsideTargets;
			n.site = S_RESIZE;
			n.new_w = new_w;
			n.new_h = new_h;
			n.merge_targets = merge_targets;
			ResizeTexture(rt, new_w, new_h, o.Resized(false, rt));
			if (rt.drawn.rempty() && rt.dirty.size() > 0 && new_height && (preserve_rt_color || preserve_rt_alpha))
				return X_PRELOAD;
			ResizeValidity(rt, rt.valid.rintersect(UnscaledRect(rt)));
			rt.drawn = rt.drawn.rintersect(UnscaledRect(rt)); // ResizeDrawn
			const bool frame_masked = ((cc.FRAME.FBMSK & frame_psm.fmsk) == frame_psm.fmsk) ||
									  (cc.TEST.ATE && cc.TEST.ATST == ATST_NEVER && !(cc.TEST.AFAIL & AFAIL_FB_ONLY));
			UpdateValidity(rt, update_rect, !frame_masked);
			UpdateDrawn(rt, update_rect, !frame_masked);
			if (merge_targets)
				return X_MERGE;
			if (!new_rect && new_height && old_end_block != rt.end_block)
				return X_DOUBLE_BUFFER;
		}
		{
			const u32 old_end_block = ds.end_block;
			const bool new_rect = ds.valid.rempty();
			const bool new_height = new_h > ds.unscaled.y;
			ResizeTexture(ds, new_w, new_h, o.Resized(true, ds));
			ResizeValidity(ds, UnscaledRect(ds));
			ds.drawn = ds.drawn.rintersect(UnscaledRect(ds));
			const bool z_update = !cc.ZBUF.ZMSK;
			UpdateValidity(ds, m_r, z_update);
			UpdateDrawn(ds, m_r, z_update);
			if (!new_rect && new_height && old_end_block != ds.end_block)
				return X_DOUBLE_BUFFER;
		}
		if (!no_rt)
		{
			if (rt.last_draw >= c.s_n || (!rt.dirty.empty() && !rt.dirty.GetTotalRect(rt.TEX0, rt.unscaled).rintersect(m_r).rempty()))
				return X_UPDATE;
			rt.age = 0;
		}
		if (ds.last_draw >= c.s_n || (!ds.dirty.empty() && !ds.dirty.GetTotalRect(ds.TEX0, ds.unscaled).rintersect(m_r).rempty()))
			return X_UPDATE;
		ds.age = 0;
		n.site = S_PRE_DRAW;
		n.rt_draw = rt;
		n.ds_draw = ds;
		if (c.oi)
			return X_OI;
		// (OI_BlitFMV and the sprite hacks: sprites only)
		const GSVector4i real_rect = m_r;

		// ---- DrawPrims: what 1c borrows (the source as the target lookups left it: they are given it) ----
		SourceView srd;
		o.SourceDraw(srd);
		if (cc.TEST.DATE)
			return X_FRAME;
		// EmulateTextureShuffleAndFbmask (a colour target only): no fbmask emulation when every channel is all on or all off;
		// here unmasked, or the alpha kept (the effects rung's particles: FBMSK FF000000 in the draw's own FRAME)
		const bool alpha_masked = !no_rt && cc.FRAME.FBMSK == 0xFF000000u && ctx.FRAME.FBMSK == 0xFF000000u && cc.FRAME.PSM == PSMCT32;
		if (!no_rt && cc.FRAME.FBMSK != 0 && !alpha_masked)
			return X_FRAME;
		if (have_src && (srd.texture == rt.texture || srd.texture == ds.texture))
			return X_HAZARD;
		const int afail_type = cc.TEST.GetAFAIL(cc.FRAME.PSM);
		if (cc.TEST.ATE && ((afail_type != AFAIL_FB_ONLY && afail_type != AFAIL_RGB_ONLY) || !d.NeedsBlending() || !d.UsingAs()))
			d.CorrectATEAlpha(cc.TEST.ATST, static_cast<int>(cc.TEST.AREF));
		// CalculateAlphaRange (colour mask on, no fbmask: fb_mask 0, or 0xFF with the alpha masked; no colour target: the depth
		// target's part only)
		int rt_new_alpha_min = rt.alpha_min, rt_new_alpha_max = rt.alpha_max;
		const bool overwritten = !no_rt && full_cover && rt.valid.rintersect(m_r).eq(rt.valid) && !d.AnyPixelsDiscarded(); // the GS's full_cover
		{
			const int fba_value = d.denv.CTXT[d.denv.PRIM.CTXT].FBA.FBA * 128;
			if (!no_rt && (GSUtil::GetChannelMask(cc.FRAME.PSM) & 0x8))
			{
				const int s_alpha_max = d.Alpha().max | fba_value;
				const int s_alpha_min = d.Alpha().min | fba_value;
				const u32 alpha_mask = (GSLocalMemory::m_psm[rt.TEX0.PSM].fmsk & 0xFF000000) >> 24;
				const u32 fb_mask = alpha_masked ? 0xFFu : 0u;
				if ((fb_mask & alpha_mask) == 0)
				{
					rt_new_alpha_max = overwritten ? s_alpha_max : std::max(s_alpha_max, rt_new_alpha_max);
					rt_new_alpha_min = overwritten ? s_alpha_min : std::min(s_alpha_min, rt_new_alpha_min);
				}
				if ((fb_mask & alpha_mask) != alpha_mask)
				{
					if (overwritten && (fb_mask & alpha_mask) == 0)
						rt.alpha_range = s_alpha_max != s_alpha_min;
					else
						rt.alpha_range |= (s_alpha_max & ~fb_mask) != (s_alpha_min & ~fb_mask);
				}
			}
			if (!no_rt && !rt.b32)
			{
				rt_new_alpha_max &= 128;
				rt_new_alpha_min &= 128;
				if (rt_new_alpha_max == rt_new_alpha_min)
					rt.alpha_range = false;
			}
			ds.alpha_max = std::max(static_cast<u32>(ds.alpha_max), static_cast<u32>(t.m_max.p.z) >> 24);
			ds.alpha_min = std::min(static_cast<u32>(ds.alpha_min), static_cast<u32>(t.m_min.p.z) >> 24);
			if (GSLocalMemory::m_psm[ds.TEX0.PSM].bpp == 16)
			{
				ds.alpha_max &= 128;
				ds.alpha_min &= 128;
			}
		}
		// DetermineAlphaScaling (no fbmask; colour mask wa off: no decorrection; no colour target: nothing)
		bool can_scale_rt_alpha = false, new_scale_rt_alpha = false;
		if (!no_rt)
		{
			const bool needs_ad = ctx.ALPHA.C == 1 && rt.alpha_min != rt.alpha_max && rt.alpha_max > 128;
			can_scale_rt_alpha = !needs_ad && (GSUtil::GetChannelMask(cc.FRAME.PSM) & 0x8) && rt_new_alpha_max <= 128;
			if (!alpha_masked && rt_new_alpha_max > 128)
			{
				if (rt.last_draw == c.s_n)
				{
					can_scale_rt_alpha = false;
					rt.rt_alpha_scale = false;
				}
				else
				{
					can_scale_rt_alpha = false;
					// Target::UnscaleRTAlpha: a decorrection pass and a new texture only when the alpha is stored scaled;
					// otherwise nothing (a2e50cc's 2x run declined 26,065 draws here without asking)
					if (rt.rt_alpha_scale && !d.live)
						return X_UNSCALE;
					d.unscale = rt.rt_alpha_scale;
					rt.rt_alpha_scale = false;
				}
			}
			new_scale_rt_alpha = rt.rt_alpha_scale;
		}
		// EmulateTextureSampler (a source that is no target, no hazard)
		GSHWDrawConfig::SamplerSelector sampler;
		sampler.key = 0;
		u8 wms_out = 0, wmt_out = 0, tfx = 0;
		u32 sw_aniso = 0;
		bool ltf = false, adjs = false, adjt = false, point_sampler = false, manual_lod = false, automatic_lod = false, gen_mips = false;
		GSVector2 st_scale(0.0f, 0.0f);
		if (!have_src)
			tfx = 4; // DrawPrims without a texture: m_conf.ps.tfx = 4 (the vertex colour)
		else
		{
			const GSTextureCache::SourceRegion source_region{srd.region};
			const GSVector2i unscaled_size = srd.unscaled;
			const GSLocalMemory::psm_t& psm = GSLocalMemory::m_psm[srd.TEX0.PSM];
			const GSLocalMemory::psm_t& cpsm = psm.pal > 0 ? GSLocalMemory::m_psm[cc.TEX0.CPSM] : psm;
			(void)cpsm;
			const auto redundant = [](u8 clamp, u32 cmin, u32 cmax, u32 tsize) {
				const u32 textent = (1u << tsize) - 1u;
				if (clamp == CLAMP_REGION_CLAMP)
					return (cmin == 0 && cmax >= textent);
				if (clamp == CLAMP_REGION_REPEAT)
					return (cmax == 0 && cmin == textent);
				return false;
			};
			const auto effective = [](u8 clamp, bool has_region) -> u8 { return (clamp >= CLAMP_REGION_CLAMP && has_region) ? (clamp ^ 3) : clamp; };
			const bool redundant_wms = redundant(cc.CLAMP.WMS, cc.CLAMP.MINU, cc.CLAMP.MAXU, cc.TEX0.TW);
			const bool redundant_wmt = redundant(cc.CLAMP.WMT, cc.CLAMP.MINV, cc.CLAMP.MAXV, cc.TEX0.TH);
			const u8 wms = effective(cc.CLAMP.WMS, source_region.HasX() || redundant_wms);
			const u8 wmt = effective(cc.CLAMP.WMT, source_region.HasY() || redundant_wmt);
			const bool complex_wms_wmt = !!((wms | wmt) & 2);
			const bool need_mipmap = d.IsMipMapDraw();
			const bool shader_emulated_sampler = srd.palette || complex_wms_wmt || psm.depth;
			const bool can_trilinear = !srd.palette;
			const bool hd_mips = can_trilinear && srd.from_hash_cache && srd.hash_replacement && srd.tex_mips > 1;
			const bool trilinear_manual = need_mipmap && GSConfig.HWMipmap && !hd_mips;
			bool bilinear = t.IsLinear();
			const int crunchy = pcsx2gs::g_crunchy.load(std::memory_order_relaxed);
			const bool crunch = crunchy != 0 && (crunchy >= 2 || BatchClass() != K_HUD); // (the 2D's records are strips too)
			if (crunch)
				bilinear = false;
			int trilinear = 0;
			bool trilinear_auto = false;
			switch (GSConfig.TriFilter)
			{
				case TriFiltering::Forced:
					bilinear = !crunch;
					if (can_trilinear)
					{
						trilinear = static_cast<u8>(GS_MIN_FILTER::Linear_Mipmap_Linear);
						trilinear_auto = !need_mipmap || !GSConfig.HWMipmap;
					}
					break;
				case TriFiltering::PS2:
				case TriFiltering::Automatic:
					if (need_mipmap && GSConfig.HWMipmap && can_trilinear)
					{
						trilinear = ctx.TEX1.MMIN;
						trilinear_auto = !GSConfig.HWMipmap;
					}
					break;
				case TriFiltering::Off:
				default:
					break;
			}
			if (hd_mips)
			{
				const GS_MIN_FILTER filter = GSConfig.TriFilter == TriFiltering::Off ?
												 (bilinear ? GS_MIN_FILTER::Linear_Mipmap_Nearest : GS_MIN_FILTER::Nearest_Mipmap_Nearest) :
												 (bilinear ? GS_MIN_FILTER::Linear_Mipmap_Linear : GS_MIN_FILTER::Nearest_Mipmap_Linear);
				trilinear = static_cast<u8>(filter);
				trilinear_auto = true;
			}
			if (crunch && trilinear >= static_cast<int>(GS_MIN_FILTER::Linear_Mipmap_Nearest))
				trilinear -= static_cast<int>(GS_MIN_FILTER::Linear_Mipmap_Nearest) - static_cast<int>(GS_MIN_FILTER::Nearest_Mipmap_Nearest);
			wms_out = (wms & 2) ? wms : 0;
			wmt_out = (wmt & 2) ? wmt : 0;
			tfx = (cc.TEX0.TFX == TFX_MODULATE && t.m_eq.rgba == 0xFFFF && t.m_min.c.eq(GSVector4i(128))) ? static_cast<u8>(TFX_DECAL) : static_cast<u8>(cc.TEX0.TFX);
			ltf = bilinear && shader_emulated_sampler;
			point_sampler = g_gs_device->Features().broken_point_sampler && GSConfig.GPUPaletteConversion && (!bilinear || shader_emulated_sampler);
			const int miptw = 1 << srd.TEX0.TW, mipth = 1 << srd.TEX0.TH;
			st_scale = GSVector2(static_cast<float>(miptw) / static_cast<float>(unscaled_size.x), static_cast<float>(mipth) / static_cast<float>(unscaled_size.y));
			adjs = source_region.HasX();
			adjt = source_region.HasY();
			if (trilinear_manual)
				manual_lod = true;
			else if (trilinear_auto)
			{
				automatic_lod = true;
				gen_mips = true; // tex->m_texture->GenerateMipmapsIfNeeded(): the cache's texture (live: HW::Live calls it)
			}
			// 2D that doesn't tile doesn't wrap: upscaled, the first half pixel of a picture at its sheet's edge took in the art at
			// the opposite one (slivers beside the minimap)
			const bool flat = BatchClass() == K_HUD;
			sampler.tau = (wms == CLAMP_REPEAT) && !(flat && t.m_min.t.x >= 0.0f && t.m_max.t.x <= static_cast<float>(1 << cc.TEX0.TW));
			sampler.tav = (wmt == CLAMP_REPEAT) && !(flat && t.m_min.t.y >= 0.0f && t.m_max.t.y <= static_cast<float>(1 << cc.TEX0.TH));
			if (shader_emulated_sampler)
			{
				sampler.biln = 0;
				sw_aniso = 0;
				sampler.triln = (trilinear >= static_cast<u8>(GS_MIN_FILTER::Linear_Mipmap_Nearest)) ?
									(trilinear - static_cast<u8>(GS_MIN_FILTER::Nearest_Mipmap_Nearest)) : 0;
			}
			else
			{
				sampler.biln = bilinear;
				const bool anisotropic = t.m_primclass == GS_TRIANGLE_CLASS && !trilinear_manual;
				sw_aniso = anisotropic ? GSConfig.MaxAnisotropy : 0;
				sampler.triln = trilinear;
				if (anisotropic && !trilinear_manual)
					automatic_lod = true;
			}
			sampler.lodclamp = !(trilinear_manual || trilinear_auto);
		}
		// EmulateBlending leaves the rt alpha scale alone unless it blends by Ad (or outputs Cd on a full cover); no colour
		// target: no blending at all
		if (!no_rt)
		{
			if ((!d.IsOpaque() || ctx.ALPHA.IsBlack()))
			{
				if (ctx.ALPHA.C == 1)
					return X_BLEND_AD;
			}
			else if (can_scale_rt_alpha && !new_scale_rt_alpha && !alpha_masked)
			{
				new_scale_rt_alpha = overwritten || rt.last_draw >= c.s_n;
			}
			rt.alpha_max = rt_new_alpha_max;
			rt.alpha_min = rt_new_alpha_min;
			rt.rt_alpha_scale = new_scale_rt_alpha;
		}
		// DetermineVSConfig (the depth target's scale and size when there is no colour target)
		const TargetView& rt_or_ds = no_rt ? ds : rt;
		const float rtscale = rt_or_ds.scale;
		const GSVector2i rtsize = rt_or_ds.tex_size;
		GSVector2 vertex_scale, vertex_offset;
		{
			float sx, sy, ox2, oy2;
			const float ox = static_cast<float>(static_cast<int>(ctx.XYOFFSET.OFX));
			const float oy = static_cast<float>(static_cast<int>(ctx.XYOFFSET.OFY));
			if (GSConfig.UserHacks_HalfPixelOffset < GSHalfPixelOffset::Native && rtscale > 1.0f)
			{
				sx = 2.0f * rtscale / (rtsize.x << 4);
				sy = 2.0f * rtscale / (rtsize.y << 4);
				ox2 = -1.0f / rtsize.x;
				oy2 = -1.0f / rtsize.y;
				// GSRenderer::GetModXYOffset without a colour target
				float mod_xy = rt.modxy;
				if (no_rt)
				{
					mod_xy = 0.0f;
					if (GSConfig.UserHacks_HalfPixelOffset == GSHalfPixelOffset::Normal)
					{
						const float up = r.upscale;
						const int rounded = static_cast<int>(std::round(up));
						if (rounded > 1)
							mod_xy = up + (!(rounded & 1) ? 0.2f : !(rounded & 2) ? 0.3f : 0.1f);
					}
				}
				if (mod_xy > 1.0f)
				{
					ox2 *= mod_xy;
					oy2 *= mod_xy;
				}
			}
			else
			{
				const int unscaled_x = rt_or_ds.unscaled.x, unscaled_y = rt_or_ds.unscaled.y;
				sx = 2.0f / (unscaled_x << 4);
				sy = 2.0f / (unscaled_y << 4);
				if (GSConfig.UserHacks_HalfPixelOffset == GSHalfPixelOffset::NativeWTexOffset)
				{
					ox2 = (-1.0f / (unscaled_x * rtscale));
					oy2 = (-1.0f / (unscaled_y * rtscale));
				}
				else
				{
					ox2 = -1.0f / unscaled_x;
					oy2 = -1.0f / unscaled_y;
				}
			}
			vertex_scale = GSVector2(sx, sy);
			vertex_offset = GSVector2(ox * sx + ox2 + 1, oy * sy + oy2 + 1);
		}
		// the scissor and draw area
		const GSVector4i scissor(GSVector4i(GSVector4(rtscale) * GSVector4(ctx.scissor.in)).rintersect(GSVector4i::loadh(rtsize)));
		GSVector4i drawarea;
		{
			const GSVector4 offset = r.coverage_alpha_supported ? GSVector4(-2.0f, 2.0f) : GSVector4(-1.0f, 1.0f);
			const GSVector4 box = t.m_min.p.upld(t.m_max.p) + offset.xxyy();
			drawarea = scissor.rintersect(GSVector4i(box * GSVector4(rtscale)).rintersect(GSVector4i(0, 0, rtsize.x, rtsize.y)));
		}
		n.site = S_CONF;
		n.vertex_scale = vertex_scale;
		n.vertex_offset = vertex_offset;
		n.st_scale = st_scale;
		n.scissor = scissor;
		n.drawarea = drawarea;
		n.sampler = sampler.key;
		n.sw_aniso = sw_aniso;
		n.automatic_lod = automatic_lod;
		n.gen_mips = gen_mips;
		n.rta_correction = !no_rt && new_scale_rt_alpha;
		n.tfx = tfx;
		n.ltf = ltf;
		n.wms = wms_out;
		n.wmt = wmt_out;
		n.aem_fmt = 0;
		n.pal_fmt = srd.palette ? 3 : 0;
		n.depth_fmt = 0;
		n.adjs = adjs;
		n.adjt = adjt;
		n.tex_is_fb = false;
		n.region_rect = false;
		n.point_sampler = point_sampler;
		n.manual_lod = manual_lod;
		n.tcoffsethack = r.tcoffset;
		n.pal = srd.palette != nullptr;
		n.alpha_min = d.Alpha().min;
		n.alpha_max = d.Alpha().max;
		n.conf_tex = srd.texture;
		n.conf_rt = rt.texture;
		n.conf_ds = ds.texture;
		n.rt_conf = rt;
		n.ds_conf = ds;

		// ---- after the draw ----
		const bool frame_masked = ((cc.FRAME.FBMSK & frame_psm.fmsk) == frame_psm.fmsk) ||
								  (cc.TEST.ATE && cc.TEST.ATST == ATST_NEVER && !(cc.TEST.AFAIL & AFAIL_FB_ONLY));
		if ((fm & fm_mask) != fm_mask && !no_rt)
			UpdateValidity(rt, real_rect, !frame_masked);
		const bool was_written = zm != 0xffffffff && cc.DepthWrite();
		if (was_written && c.tempz)
			return X_TEMPZ;
		if (!no_rt)
			rt.last_draw = c.s_n;
		ds.last_draw = c.s_n;
		n.site = S_POST_DRAW;
		n.rt_post = rt;
		n.ds_post = ds;
		n.real_rect = real_rect;
		n.no_rt_draw = no_rt;
		if ((fm & fm_mask) != fm_mask && !no_rt)
		{
			if (c.tempz)
				return X_TEMPZ;
			n.site = S_INVAL_FB;
			n.inval_fb = true;
			n.clut_dirty = r.clut->GetGPUTexture() && r.clut->GetGPUTexture() == rt.texture;
			n.inval_fb_mask = fm; // InvalidateVideoMem(fb, real_rect), InvalidateVideoMemType(depth, FRAME, fm)
		}
		if (zm != 0xffffffff)
		{
			n.site = S_INVAL_ZB;
			n.inval_zb = true;
			n.inval_zb_mask = zm; // InvalidateVideoMem(zb, real_rect), InvalidateVideoMemType(colour, ZBUF, zm)
		}
		return X_NONE;
	}

	void Compare(const Capture& c, const Capture& n, Decline why, const RendererState& r)
	{
		Cmp k{c.pair};
		// the trace (every pair whose Draw ran with native vertices)
		{
			const GSVertexTrace& t = *g_nt.vt;
			const u8 primclass = static_cast<u8>(t.m_primclass);
			const u32 filter = t.m_filter.mmag | (t.m_filter.mmin << 1) | (t.m_filter.linear << 2) | (t.m_filter.opt_linear << 3);
			k.Eq(G_TRACE, "primclass", c.primclass, primclass);
			k.Eq(G_TRACE, "c_min", c.c_min, t.m_min.c);
			k.Eq(G_TRACE, "c_max", c.c_max, t.m_max.c);
			k.Eq(G_TRACE, "p_min", c.p_min, t.m_min.p);
			k.Eq(G_TRACE, "p_max", c.p_max, t.m_max.p);
			k.Eq(G_TRACE, "t_min", c.t_min, t.m_min.t);
			k.Eq(G_TRACE, "t_max", c.t_max, t.m_max.t);
			k.Eq(G_TRACE, "eq", c.eq, t.m_eq.value);
			k.Eq(G_TRACE, "filter", c.filter, filter);
			k.Eq(G_TRACE, "lod", c.lod, t.m_lod);
			++g_st.compared[G_TRACE];
		}
		// where Draw stopped: the GS's own skips the native side claims, and the whole draw
		{
			bool path_ok = true;
			switch (why)
			{
				case X_NO_OUTPUT: path_ok = r.skip_no_output; break;
				case X_EMPTY_RECT: path_ok = r.skip_empty_rect; break;
				case X_LATE_CANCEL: path_ok = c.site == S_SRC_OUT; break;
				case X_NONE: path_ok = c.site >= S_POST_DRAW; break;
				case X_GS_ELSEWHERE: path_ok = false; break;
				default: break;
			}
			if (!path_ok)
				k.Note(G_PATH, std::string("native ") + kDeclineNames[why] + " at site " + std::to_string(n.site) + ", GS at site " +
								   std::to_string(c.site));
			++g_st.compared[G_PATH];
		}
		const auto reached = [&](u8 s) { return c.site >= s && n.site >= s; };
		if (reached(S_EARLY))
		{
			k.Eq(G_EARLY, "fm", c.fm, n.fm);
			k.Eq(G_EARLY, "zm", c.zm, n.zm);
			k.Eq(G_EARLY, "ate", c.ate, n.ate);
			k.Eq(G_EARLY, "ztst", c.ztst, n.ztst);
			k.Eq(G_EARLY, "no_rt", c.no_rt, n.no_rt);
			k.Eq(G_EARLY, "no_ds", c.no_ds, n.no_ds);
			k.Eq(G_EARLY, "texture_shuffle", c.texture_shuffle, n.texture_shuffle);
			k.Eq(G_EARLY, "r", c.r, n.r);
			k.Eq(G_EARLY, "r_no_scissor", c.r_ns, n.r_ns);
			k.Eq(G_EARLY, "ate_amin", c.ate_amin, n.ate_amin);
			k.Eq(G_EARLY, "ate_amax", c.ate_amax, n.ate_amax);
			++g_st.compared[G_EARLY];
		}
		if (reached(S_MAIN))
		{
			k.Eq(G_MAIN, "process_texture", c.process_texture, n.process_texture);
			k.Eq(G_MAIN, "covers", c.covers, n.covers);
			k.Eq(G_MAIN, "preserve_depth", c.preserve_depth, n.preserve_depth);
			k.Eq(G_MAIN, "preserve_rgb", c.preserve_rgb, n.preserve_rgb);
			k.Eq(G_MAIN, "preserve_alpha", c.preserve_alpha, n.preserve_alpha);
			k.Eq(G_MAIN, "force_preload", c.force_preload, n.force_preload);
			// the source lookup made or not (the 456 / 485 make none), then its inputs
			if (c.site >= S_ALPHA2 || n.site >= S_SRC_IN || why == X_NO_TEXTURE_USED)
				k.Eq(G_MAIN, "src_called", c.src_called, n.src_called);
			if (c.src_called && n.src_called)
			{
				k.Eq(G_MAIN, "TEX0", c.src_TEX0.U64, n.src_TEX0.U64);
				k.Eq(G_MAIN, "TEXA", c.src_TEXA.U64, n.src_TEXA.U64);
				k.Eq(G_MAIN, "CLAMP", c.src_CLAMP.U64, n.src_CLAMP.U64);
				k.Eq(G_MAIN, "coverage", c.coverage, n.coverage);
				k.Eq(G_MAIN, "uses_boundary", c.uses_boundary, n.uses_boundary);
				k.Eq(G_MAIN, "hash_lod", c.hash_lod, n.hash_lod);
				k.Eq(G_MAIN, "hash_lod_range", c.hash_lod_range, n.hash_lod_range);
				k.Eq(G_MAIN, "possible_shuffle", c.possible_shuffle, n.possible_shuffle);
				k.Eq(G_MAIN, "linear", c.linear, n.linear);
				k.Eq(G_MAIN, "FRAME", c.src_FRAME.U64, n.src_FRAME.U64);
				k.Eq(G_MAIN, "req_color", c.req_color, n.req_color);
				k.Eq(G_MAIN, "req_alpha", c.req_alpha, n.req_alpha);
			}
			++g_st.compared[G_MAIN];
		}
		if (reached(S_ALPHA2))
		{
			k.Eq(G_ALPHA2, "ate2_valid", c.ate2_valid, n.ate2_valid);
			if (c.ate2_valid && n.ate2_valid)
			{
				k.Eq(G_ALPHA2, "ate2_amin", c.ate2_amin, n.ate2_amin);
				k.Eq(G_ALPHA2, "ate2_amax", c.ate2_amax, n.ate2_amax);
			}
			k.Eq(G_ALPHA2, "ate", c.ate_after, n.ate_after);
			k.Eq(G_ALPHA2, "fm", c.fm2, n.fm2);
			k.Eq(G_ALPHA2, "zm", c.zm2, n.zm2);
			k.Eq(G_ALPHA2, "no_rt", c.no_rt2, n.no_rt2);
			k.Eq(G_ALPHA2, "no_ds", c.no_ds2, n.no_ds2);
			++g_st.compared[G_ALPHA2];
		}
		if (reached(S_SCALE))
		{
			k.Eq(G_SIZE, "valid_size", c.valid_size, n.valid_size);
			k.Eq(G_SIZE, "can_expand", c.can_expand, n.can_expand);
			k.Eq(G_SIZE, "target_scale", c.target_scale, n.target_scale);
			k.Eq(G_SIZE, "scale_draw", c.scale_draw, n.scale_draw);
			k.Eq(G_SIZE, "scaled_copy", c.scaled_copy, n.scaled_copy);
			k.Eq(G_SIZE, "downscale_source", c.downscale_source, n.downscale_source);
			++g_st.compared[G_SIZE];
		}
		if (reached(S_DS_IN))
		{
			k.Eq(G_DS, "TEX0", c.ds_TEX0.U64, n.ds_TEX0.U64);
			k.Eq(G_DS, "size", c.ds_size, n.ds_size);
			k.Eq(G_DS, "scale", c.ds_scale, n.ds_scale);
			k.Eq(G_DS, "used", c.ds_used, n.ds_used);
			k.Eq(G_DS, "preload", c.ds_force_preload, n.ds_force_preload);
			k.Eq(G_DS, "preserve", c.ds_preserve, n.ds_preserve);
			k.Eq(G_DS, "rect", c.ds_rect, n.ds_rect);
			k.Eq(G_DS, "is_shuffle", c.ds_shuffle, n.ds_shuffle);
			k.Eq(G_DS, "possible_clear", c.ds_clear, n.ds_clear);
			k.Eq(G_DS, "preserve_scale", c.ds_preserve_scale, n.ds_preserve_scale);
			k.Eq(G_DS, "src", c.ds_src, n.ds_src);
			++g_st.compared[G_DS];
		}
		if (reached(S_RT_IN))
		{
			k.Eq(G_RT, "TEX0", c.rt_TEX0.U64, n.rt_TEX0.U64);
			k.Eq(G_RT, "size", c.rt_size, n.rt_size);
			k.Eq(G_RT, "scale", c.rt_scale, n.rt_scale);
			k.Eq(G_RT, "fbmask", c.rt_fm, n.rt_fm);
			k.Eq(G_RT, "preload", c.rt_force_preload, n.rt_force_preload);
			k.Eq(G_RT, "preserve_rgb", c.rt_preserve_rgb, n.rt_preserve_rgb);
			k.Eq(G_RT, "preserve_alpha", c.rt_preserve_alpha, n.rt_preserve_alpha);
			k.Eq(G_RT, "rect", c.rt_rect, n.rt_rect);
			k.Eq(G_RT, "is_shuffle", c.rt_possible_shuffle, n.rt_possible_shuffle);
			k.Eq(G_RT, "possible_clear", c.rt_clear, n.rt_clear);
			k.Eq(G_RT, "preserve_scale", c.rt_preserve_scale, n.rt_preserve_scale);
			k.Eq(G_RT, "src", c.rt_src, n.rt_src);
			k.Eq(G_RT, "ds", c.rt_ds, n.rt_ds);
			k.Eq(G_RT, "offset", c.rt_offset, n.rt_offset);
			if (reached(S_POST))
			{
				k.Eq(G_RT, "r clamped", c.r_clamped, n.r_clamped);
				k.Eq(G_RT, "scale after", c.scale_after, n.scale_after);
				k.Eq(G_RT, "preserve_alpha final", c.preserve_alpha_final, n.preserve_alpha_final);
			}
			++g_st.compared[G_RT];
		}
		if (reached(S_MID_PRE))
		{
			k.View(G_TARGETS, "rt (before combine)", c.rt_mid_pre, n.rt_mid_pre);
			k.View(G_TARGETS, "ds (before combine)", c.ds_mid_pre, n.ds_mid_pre);
			if (reached(S_RESIZE))
			{
				k.Eq(G_TARGETS, "new_w", c.new_w, n.new_w);
				k.Eq(G_TARGETS, "new_h", c.new_h, n.new_h);
				k.Eq(G_TARGETS, "merge_targets", c.merge_targets, n.merge_targets);
			}
			if (reached(S_PRE_DRAW))
			{
				k.View(G_TARGETS, "rt (before the draw)", c.rt_draw, n.rt_draw);
				k.View(G_TARGETS, "ds (before the draw)", c.ds_draw, n.ds_draw);
			}
			++g_st.compared[G_TARGETS];
		}
		if (reached(S_CONF))
		{
			k.Eq(G_CONF, "vertex_scale", c.vertex_scale, n.vertex_scale);
			k.Eq(G_CONF, "vertex_offset", c.vertex_offset, n.vertex_offset);
			k.Eq(G_CONF, "st_scale", c.st_scale, n.st_scale);
			k.Eq(G_CONF, "scissor", c.scissor, n.scissor);
			k.Eq(G_CONF, "drawarea", c.drawarea, n.drawarea);
			k.Eq(G_CONF, "sampler", c.sampler, n.sampler);
			k.Eq(G_CONF, "sw_aniso", c.sw_aniso, n.sw_aniso);
			k.Eq(G_CONF, "automatic_lod", c.automatic_lod, n.automatic_lod);
			k.Eq(G_CONF, "rta_correction", c.rta_correction, n.rta_correction);
			k.Eq(G_CONF, "tfx", c.tfx, n.tfx);
			k.Eq(G_CONF, "ltf", c.ltf, n.ltf);
			k.Eq(G_CONF, "wms", c.wms, n.wms);
			k.Eq(G_CONF, "wmt", c.wmt, n.wmt);
			k.Eq(G_CONF, "aem_fmt", c.aem_fmt, n.aem_fmt);
			k.Eq(G_CONF, "pal_fmt", c.pal_fmt, n.pal_fmt);
			k.Eq(G_CONF, "depth_fmt", c.depth_fmt, n.depth_fmt);
			k.Eq(G_CONF, "adjs", c.adjs, n.adjs);
			k.Eq(G_CONF, "adjt", c.adjt, n.adjt);
			k.Eq(G_CONF, "tex_is_fb", c.tex_is_fb, n.tex_is_fb);
			k.Eq(G_CONF, "region_rect", c.region_rect, n.region_rect);
			k.Eq(G_CONF, "point_sampler", c.point_sampler, n.point_sampler);
			k.Eq(G_CONF, "manual_lod", c.manual_lod, n.manual_lod);
			k.Eq(G_CONF, "tcoffsethack", c.tcoffsethack, n.tcoffsethack);
			k.Eq(G_CONF, "pal", c.pal, n.pal);
			k.Eq(G_CONF, "alpha_min", c.alpha_min, n.alpha_min);
			k.Eq(G_CONF, "alpha_max", c.alpha_max, n.alpha_max);
			k.Eq(G_CONF, "tex", c.conf_tex, n.conf_tex);
			k.Eq(G_CONF, "rt", c.conf_rt, n.conf_rt);
			k.Eq(G_CONF, "ds", c.conf_ds, n.conf_ds);
			k.View(G_CONF, "rt (after DrawPrims)", c.rt_conf, n.rt_conf);
			k.View(G_CONF, "ds (after DrawPrims)", c.ds_conf, n.ds_conf);
			++g_st.compared[G_CONF];
		}
		if (reached(S_POST_DRAW))
		{
			k.View(G_AFTER, "rt", c.rt_post, n.rt_post);
			k.View(G_AFTER, "ds", c.ds_post, n.ds_post);
			k.Eq(G_AFTER, "real_rect", c.real_rect, n.real_rect);
			k.Eq(G_AFTER, "invalidate fb", c.inval_fb, n.inval_fb);
			k.Eq(G_AFTER, "clut dirty", c.clut_dirty, n.clut_dirty);
			k.Eq(G_AFTER, "fb mask", c.inval_fb_mask, n.inval_fb_mask);
			k.Eq(G_AFTER, "invalidate zb", c.inval_zb, n.inval_zb);
			k.Eq(G_AFTER, "zb mask", c.inval_zb_mask, n.inval_zb_mask);
			++g_st.compared[G_AFTER];
		}
		for (u32 g = 0; g < G_COUNT; g++)
			if (k.group_diff[g])
				++g_st.differ[g];
	}
}

// ---- the live grill's census and the renderer after Draw (Q5 (a), Q9; shadow) ----
// GSRendererHW's bytes at Draw's entry and at every way out of it; for a pair the native side derives whole, every byte
// Draw changed is counted (render.txt: by member, "the census"), and what a live native draw has to leave behind is
// compared with what the GS's Draw left ("renderer after Draw").
namespace
{
	struct Member
	{
		const char* name;
		size_t off, size;
	};
	std::vector<Member> g_members; // GSRendererHW's data members, by offset (CensusNames)
	std::vector<u8> g_census_before, g_census_after;
	u64 g_census_pair = 0;              // the pair the two images belong to (0: none)
	std::vector<u64> g_census_changed;  // per byte: derived-whole pairs whose Draw changed it
	u64 g_census_pairs = 0;
	std::vector<u8> g_pd_before;        // Precise Depth's state at the GS Draw's entry (the learning check)

	std::string CensusLabel(size_t off)
	{
		const Member* in = nullptr;
		const Member* prev = nullptr;
		for (const Member& m : g_members)
		{
			if (m.off <= off && off < m.off + m.size && (!in || m.size < in->size))
				in = &m;
			if (m.off <= off && (!prev || m.off >= prev->off))
				prev = &m;
		}
		if (in)
			return in->name;
		return prev ? std::string("after ") + prev->name : std::string("(the object's head)");
	}
}

const std::vector<u8>& pcsx2gs::native::PreciseDepthBefore()
{
	return g_pd_before;
}

pcsx2gs::native::CensusGuard::CensusGuard(GSRendererHW& renderer)
	: r(renderer)
	, on(pcsx2gs::g_nativeShadowPair)
{
	if (on)
		HW::CensusBegin(r);
}

pcsx2gs::native::CensusGuard::~CensusGuard()
{
	if (on)
		HW::CensusEnd(r);
}

void pcsx2gs::native::HW::CensusBegin(GSRendererHW& r)
{
	if (g_members.empty())
	{
		const char* const base = reinterpret_cast<const char*>(&r);
#define KM_MEMBER(m) g_members.push_back({#m, static_cast<size_t>(reinterpret_cast<const char*>(&r.m) - base), sizeof(r.m)})
		// GSState
		KM_MEMBER(m_fpGIFPackedRegHandlers); KM_MEMBER(m_fpGIFPackedRegHandlerXYZ); KM_MEMBER(m_fpGIFRegHandlers);
		KM_MEMBER(m_fpGIFRegHandlerXYZ); KM_MEMBER(m_fpGIFPackedRegHandlersC); KM_MEMBER(m_fpGIFPackedRegHandlerSTQRGBAXYZF2);
		KM_MEMBER(m_fpGIFPackedRegHandlerSTQRGBAXYZ2); KM_MEMBER(m_tr); KM_MEMBER(m_v); KM_MEMBER(m_q); KM_MEMBER(m_xyof);
		KM_MEMBER(m_used_buffers_idx); KM_MEMBER(m_current_buffer_idx); KM_MEMBER(m_recent_buffer_switch);
		KM_MEMBER(m_max_vertex_count); KM_MEMBER(m_vertex_buffers); KM_MEMBER(m_vertex); KM_MEMBER(m_index_buffers);
		KM_MEMBER(m_index); KM_MEMBER(m_draw_vertex); KM_MEMBER(m_draw_index); KM_MEMBER(m_env_buffers); KM_MEMBER(m_vt);
		KM_MEMBER(m_path); KM_MEMBER(PRIM); KM_MEMBER(m_regs); KM_MEMBER(m_mem); KM_MEMBER(m_env); KM_MEMBER(m_prev_env);
		KM_MEMBER(m_temp_env); KM_MEMBER(m_draw_env); KM_MEMBER(m_context); KM_MEMBER(temp_draw_rect); KM_MEMBER(m_dump);
		KM_MEMBER(m_scissor_invalid); KM_MEMBER(m_quad_check_valid); KM_MEMBER(m_quad_check_valid_shuffle);
		KM_MEMBER(m_are_quads); KM_MEMBER(m_are_quads_shuffle); KM_MEMBER(m_nativeres); KM_MEMBER(m_mipmap);
		KM_MEMBER(m_texflush_flag); KM_MEMBER(m_isPackedUV_HackFlag); KM_MEMBER(m_channel_shuffle); KM_MEMBER(m_km_draw_class);
		KM_MEMBER(m_km_flush_indices); KM_MEMBER(m_using_temp_z); KM_MEMBER(m_temp_z_full_copy); KM_MEMBER(m_in_target_draw);
		KM_MEMBER(m_channel_shuffle_finish); KM_MEMBER(m_target_offset); KM_MEMBER(m_scanmask_used); KM_MEMBER(m_dirty_gs_regs);
		KM_MEMBER(m_backed_up_ctx); KM_MEMBER(m_draw_transfers); KM_MEMBER(m_primitive_covers_without_gaps); KM_MEMBER(m_r);
		KM_MEMBER(m_r_no_scissor); KM_MEMBER(m_perfmon_frame); KM_MEMBER(m_perfmon_draw); KM_MEMBER(m_state_flush_reason);
		KM_MEMBER(m_prim_overlap); KM_MEMBER(m_drawlist); KM_MEMBER(m_drawlist_bbox); KM_MEMBER(PCRTCDisplays);
		// GSRenderer
		KM_MEMBER(m_shader_time_start); KM_MEMBER(m_snapshot); KM_MEMBER(m_dump_frames); KM_MEMBER(m_skipped_duplicate_frames);
		KM_MEMBER(m_saving_metrics); KM_MEMBER(m_last_draw_n); KM_MEMBER(m_last_transfer_n); KM_MEMBER(m_real_size);
		// GSRendererHW
		KM_MEMBER(m_km_depth_outcome); KM_MEMBER(m_km_order_first); KM_MEMBER(m_km_ate_alpha_min); KM_MEMBER(m_km_ate_alpha_max);
		KM_MEMBER(m_km_ate2_valid); KM_MEMBER(m_km_ate2_alpha_min); KM_MEMBER(m_km_ate2_alpha_max); KM_MEMBER(m_km_ate_seen);
		KM_MEMBER(m_km_skip_no_output); KM_MEMBER(m_km_skip_empty_rect); KM_MEMBER(m_km_draw_line); KM_MEMBER(m_km_cap);
		KM_MEMBER(m_km_path); KM_MEMBER(m_km_path_n); KM_MEMBER(m_gsc); KM_MEMBER(m_oi); KM_MEMBER(m_mv); KM_MEMBER(m_skip);
		KM_MEMBER(m_skip_offset); KM_MEMBER(m_process_texture); KM_MEMBER(m_downscale_source); KM_MEMBER(m_texture_shuffle);
		KM_MEMBER(m_split_texture_shuffle_pages); KM_MEMBER(m_split_texture_shuffle_pages_high);
		KM_MEMBER(m_split_texture_shuffle_start_FBP); KM_MEMBER(m_split_texture_shuffle_start_TBP);
		KM_MEMBER(m_split_texture_shuffle_fbw); KM_MEMBER(m_last_channel_shuffle_fbmsk); KM_MEMBER(m_last_channel_shuffle_fbp);
		KM_MEMBER(m_last_channel_shuffle_tbp); KM_MEMBER(m_last_channel_shuffle_end_block); KM_MEMBER(m_channel_shuffle_width);
		KM_MEMBER(m_channel_shuffle_src_valid); KM_MEMBER(m_full_screen_shuffle); KM_MEMBER(m_last_rt);
		KM_MEMBER(m_split_clear_start); KM_MEMBER(m_split_clear_start_Z); KM_MEMBER(m_split_clear_pages);
		KM_MEMBER(m_split_clear_color); KM_MEMBER(m_userhacks_tcoffset); KM_MEMBER(m_userhacks_tcoffset_x);
		KM_MEMBER(m_userhacks_tcoffset_y); KM_MEMBER(m_lod); KM_MEMBER(m_optimized_blend); KM_MEMBER(m_conf);
		KM_MEMBER(m_cached_ctx); KM_MEMBER(m_sw_vertex_buffer); KM_MEMBER(m_sw_texture); KM_MEMBER(m_sw_rasterizer);
#undef KM_MEMBER
		std::sort(g_members.begin(), g_members.end(), [](const Member& a, const Member& b) { return a.off < b.off; });
	}
	const u8* const bytes = reinterpret_cast<const u8*>(&r);
	g_census_before.assign(bytes, bytes + sizeof(GSRendererHW));
	g_census_pair = 0;
	PreciseDepthStateSave(g_pd_before);
}

void pcsx2gs::native::HW::CensusEnd(GSRendererHW& r)
{
	const u8* const bytes = reinterpret_cast<const u8*>(&r);
	g_census_after.assign(bytes, bytes + sizeof(GSRendererHW));
	g_census_pair = g_pair;
}

bool pcsx2gs::native::HW::Gate(GSState& s)
{
	NativeTrace(&s, s.PRIM, *s.m_context, s.m_xyof, s.m_nativeres, s.m_vt.m_accurate_stq);
	// the drawn vertices, [0, next) (the trace's; what lies past next, the GS's queue may already have dropped: GSState::ApplyPRIM)
	return g_nt.ok && g_nt.idx.size() == s.m_index->tail && g_nt.buf.size() == s.m_vertex->next;
}

// ---- B (rung5-map.md "B grill" rounds 1-2, "B's build notes"): the GS takes the records' vertices ----

namespace
{

	struct TakeStats
	{
		u64 taken = 0, vertices = 0; // live: records the GS took, their vertices
		u64 trace_skipped = 0, trace_handback = 0;  // FlushPrim's own trace: skipped (native draws); computed at a hand-back
		// step 6 (rung5-map.md "6a map"): virtual takes, materialised (by why: M_*), vertices copied in, rebuilt packets
		// the GS parsed (B refused or an unhooked handler)
		u64 virtual_takes = 0, materialised[M_COUNT] = {}, materialised_vertices = 0, materialise_lost = 0, rebuilt = 0;
	} g_take;

	// GSState::VertexKick's backup of the draw's environment at a pending draw's first kept triangle (m_prev_env is
	// what FlushPrim draws with); env: where it goes
	void BackupEnv(const GSState& s, GSDrawingEnvironment& env)
	{
		const int ctx = s.m_env.PRIM.CTXT;
		std::memcpy(static_cast<void*>(&env), &s.m_env, 88);
		std::memcpy(static_cast<void*>(&env.CTXT[ctx]), &s.m_env.CTXT[ctx], 96);
		std::memcpy(static_cast<void*>(&env.CTXT[ctx].offset), &s.m_env.CTXT[ctx].offset, sizeof(s.m_env.CTXT[ctx].offset));
		std::memcpy(static_cast<void*>(&env.CTXT[ctx].scissor), &s.m_env.CTXT[ctx].scissor, sizeof(s.m_env.CTXT[ctx].scissor));
	}

	// The xy ring entry GSState::VertexKick keeps for a vertex (its XY minus XYOFFSET, each lane pair)
	GSVector4i RingXY(const GSVector4i& xyof, const Pcsx2GsNativeVertex& r)
	{
		const u32 xy = static_cast<u32>(r.x) | static_cast<u32>(r.y) << 16;
		return GSVector4i::load(static_cast<int>(xy)).xxxx().u16to32().sub32(xyof);
	}

	// GSState::GrowVertexBuffer's count after growth checks up to grow_tail
	u32 GrownMax(u32 max, u32 grow_tail)
	{
		while (grow_tail != 0 && grow_tail >= max)
			max = std::max<u32>(max * 3 / 2, 10000) - 3;
		return max;
	}
}

bool pcsx2gs::native::HW::Take(GSState& s, u32 count)
{
	GSState::GSVertexBuff& vb = *s.m_vertex;
	GSState::GSIndexBuff& ib = *s.m_index;
	QueueAt at;
	at.head = vb.head;
	at.tail = vb.tail;
	at.next = vb.next;
	at.idx = ib.tail;
	at.count = count;
	at.uv = s.m_v.UV;
	at.xyof = s.m_xyof;
	at.cull = s.m_context->scissor.cull;
	at.nativeres = s.m_nativeres;
	// what VertexKick<GS_TRIANGLESTRIP / GS_TRIANGLEFAN, false> does beyond the queue's own steps: the draw buffering
	// hack's overlap flush, the 24-bit depth hack, AA1's widened bounds, an invalid scissor culling everything
	at.gs_state = (GSConfig.UserHacks_DrawBuffering || GSConfig.UserHacks_Limit24BitDepth != GSLimit24BitDepth::Disabled ||
					  s.m_scissor_invalid || s.PRIM->AA1) ? T_GS_STATE : T_NONE;
	at.prim = s.m_env.PRIM.PRIM;
	QueueKicked k;
	if (KickRecord(at, k) != T_NONE)
		return false;
	// the buffers grow where VertexKick's checks would have grown them (GrowBuffer keeps [0, tail): the record's part is
	// copied after)
	while (k.grow_tail != 0 && k.grow_tail >= s.m_max_vertex_count)
		s.GrowVertexBuffer();
	// step 6: virtual contents: the vertices and indices stay in the native queue until something reads them
	// (GSState::KamiteMaterialise; K's check run of ac64b5e poisoned this region: no reader missed)
	// a closed batch's detached queue still behind the GS's vertices: whatever of it the GS's queue still holds first
	// (after this record's PRIM restart usually nothing: the copy is empty)
	if (s.m_km_virtual && QueueDetached())
		s.KamiteMaterialise(M_CLOSE);
	if (!s.m_km_virtual)
	{
		QueueDetachedDrop();
		s.m_km_virtual = true;
		s.m_km_virtual_v = k.start;
		s.m_km_virtual_i = k.idx0;
	}
	++g_take.virtual_takes;
	if (k.idx1 > k.idx0)
	{
		if (k.idx0 == 0)
		{
			BackupEnv(s, s.m_prev_env);
			s.m_dirty_gs_regs = 0;
			s.m_backed_up_ctx = s.m_env.PRIM.CTXT;
		}
	}
	vb.head = k.head;
	vb.tail = k.tail;
	vb.next = k.next;
	ib.tail = k.idx1;
	for (u32 i = count > 4 ? count - 4 : 0; i < count; i++)
		vb.xy[(vb.xy_tail + i) & 3] = RingXY(s.m_xyof, k.rec[i]);
	if (k.fan) // the fan's first vertex came with tail == head (the packet's PRIM restart)
		vb.xyhead = RingXY(s.m_xyof, k.rec[0]);
	vb.xy_tail += count;
	s.m_v = k.last;
	s.m_q = k.last_q;
	++g_take.taken;
	g_take.vertices += count;
	return true;
}

void pcsx2gs::native::HW::Materialise(GSState& s, u8 why)
{
	GSState::GSVertexBuff& vb = *s.m_vertex;
	GSState::GSIndexBuff& ib = *s.m_index;
	u32 qidx = 0;
	const GSVertex* qv = QueueVertices();
	const u16* qi = QueueIndices(qidx);
	++g_take.materialised[why < M_COUNT ? why : M_CLOSE];
	if (!qv || ib.tail > qidx)
	{
		++g_take.materialise_lost; // never by design (a closed batch's queue is detached, not dropped): a bug to read
		return;
	}
	if (vb.tail > s.m_km_virtual_v)
	{
		std::memcpy(static_cast<void*>(&vb.buff[s.m_km_virtual_v]), &qv[s.m_km_virtual_v],
			(vb.tail - s.m_km_virtual_v) * sizeof(GSVertex));
		g_take.materialised_vertices += vb.tail - s.m_km_virtual_v;
	}
	if (ib.tail > s.m_km_virtual_i)
		std::memcpy(&ib.buff[s.m_km_virtual_i], &qi[s.m_km_virtual_i], (ib.tail - s.m_km_virtual_i) * sizeof(u16));
	QueueDetachedDrop();
}

const u8* pcsx2gs::native::HW::Rebuild(const u64* tag, const Pcsx2GsNativeVertex* v, u32 count, bool with_tag)
{
	// what GSState::GIFPackedRegHandlerSTQRGBAXYZF2 reads: ST (bits 0-63), Q (64-95); RGBA's four lanes' low bytes; X
	// (0-15), Y (32-47), Z (68-91), F (100-107), ADC (111)
	thread_local std::vector<u64> out;
	out.resize(static_cast<size_t>(count) * 6 + 2);
	u64* p = out.data();
	if (with_tag)
	{
		*p++ = tag[0];
		*p++ = tag[1];
	}
	for (u32 i = 0; i < count; i++)
	{
		Pcsx2GsNativeVertex r; // copied as bytes: v may lie unaligned in the GS queue's op
		std::memcpy(&r, &v[i], sizeof(r));
		u32 sb, tb, qb;
		std::memcpy(&sb, &r.s, 4);
		std::memcpy(&tb, &r.t, 4);
		std::memcpy(&qb, &r.q, 4);
		p[0] = sb | static_cast<u64>(tb) << 32;
		p[1] = qb;
		p[2] = (r.rgba & 0xFFu) | static_cast<u64>((r.rgba >> 8) & 0xFFu) << 32;
		p[3] = ((r.rgba >> 16) & 0xFFu) | static_cast<u64>(r.rgba >> 24) << 32;
		p[4] = r.x | static_cast<u64>(r.y) << 32;
		p[5] = static_cast<u64>(r.z & 0xFFFFFFu) << 4 | static_cast<u64>(r.fog) << 36 | static_cast<u64>(r.adc ? 1u : 0u) << 47;
		p += 6;
	}
	++g_take.rebuilt;
	return reinterpret_cast<const u8*>(out.data());
}

u64 pcsx2gs::native::TakenVertices()
{
	return g_take.vertices;
}

bool pcsx2gs::native::HW::TraceSkip()
{
	if (!pcsx2gs::g_nativeLivePair)
		return false;
	++g_take.trace_skipped;
	return true;
}

void pcsx2gs::native::HW::TraceDone(GSState& s)
{
	if (g_nt.pair == g_pair && g_nt.ok && g_nt.vt)
		s.m_vt.m_accurate_stq = g_nt.vt->m_accurate_stq;
}

void pcsx2gs::native::HW::TraceHandback()
{
	++g_take.trace_handback;
}

void pcsx2gs::native::HW::Own(GSRendererHW& r)
{
	const Capture& c = r.m_km_cap;
	if (c.pair != g_pair || c.site == S_NONE) // Draw did not run for this pair (no indices, ZTST NEVER): NoDraw's
		return;
	++g_st.pairs;
	if (g_nt.pair != g_pair || !g_nt.ok)
	{
		++g_st.declined[X_NO_RECORD];
		return;
	}
	// a fresh copy of the trace's alpha (Derive works on the native trace, which the next pair rebuilds anyway)
	g_nt.vt->m_alpha.valid = false;
	RendererState rs;
	rs.clut = &r.m_mem.m_clut;
	rs.mipmap = r.m_mipmap;
	rs.coverage_alpha_supported = r.IsCoverageAlphaSupported();
	rs.upscale = r.GetUpscaleMultiplier();
	rs.resolution = r.PCRTCDisplays.GetResolution();
	rs.tcoffset = r.m_userhacks_tcoffset;
	rs.skip_no_output = r.m_km_skip_no_output;
	rs.skip_empty_rect = r.m_km_skip_empty_rect;
	const GIFRegPRIM& prim = c.draw_env.PRIM;
	Der d{rs, c, c.draw_env, c.env, prim, c.draw_env.CTXT[prim.CTXT], *g_nt.vt, g_nt.buf, g_nt.idx, {}};
	d.cc.TEX0 = d.ctx.TEX0;
	d.cc.TEXA = c.draw_env.TEXA;
	d.cc.CLAMP = d.ctx.CLAMP;
	d.cc.TEST = d.ctx.TEST;
	d.cc.FRAME = d.ctx.FRAME;
	d.cc.ZBUF = d.ctx.ZBUF;
	Capture n;
	CaptureOracle oracle(c);
	const Decline why = Derive(d, n, oracle);
	++g_st.declined[why];
	Compare(c, n, why, rs);
	if (why == X_NONE && g_census_pair == g_pair && g_census_before.size() == g_census_after.size())
	{
		// the census: every byte Draw changed
		if (g_census_changed.size() != g_census_after.size())
			g_census_changed.assign(g_census_after.size(), 0);
		for (size_t i = 0; i < g_census_after.size(); i++)
			if (g_census_before[i] != g_census_after[i])
				++g_census_changed[i];
		++g_census_pairs;
		// what a live native draw leaves behind (the inventory, rung5-map.md "Live grilled" Q9) against what the GS's
		// Draw left (its image at Draw's exit)
		const Cached& cc = d.cc;
		Cmp k{g_pair};
		const char* const base = reinterpret_cast<const char*>(&r);
		const auto off = [base](const void* m) { return static_cast<size_t>(reinterpret_cast<const char*>(m) - base); };
		const auto after = [&](const void* m) { return g_census_after.data() + off(m); };
		const auto before = [&](const void* m) { return g_census_before.data() + off(m); };
		// a value Draw sets (the predicted one) / one it leaves as it was
#define KM_EXPECT(m, value) do { const auto v_ = static_cast<std::remove_cv_t<std::remove_reference_t<decltype(r.m)>>>(value); \
			k.Field(G_STATE, #m, after(&r.m), &v_, sizeof(v_)); } while (0)
#define KM_SAME(m) k.Field(G_STATE, #m, after(&r.m), before(&r.m), sizeof(r.m))
		// Draw's start for a draw that is no channel shuffle (GSRendererHW.cpp 3071-3081)
		KM_EXPECT(m_last_channel_shuffle_fbp, 0xffffu);
		KM_EXPECT(m_last_channel_shuffle_tbp, 0xffffu);
		KM_EXPECT(m_last_channel_shuffle_end_block, 0xffffu);
		KM_SAME(m_last_channel_shuffle_fbmsk);
		KM_EXPECT(m_last_rt, nullptr);
		KM_EXPECT(m_channel_shuffle_width, 0u);
		KM_EXPECT(m_full_screen_shuffle, false);
		KM_EXPECT(m_channel_shuffle_finish, false);
		KM_EXPECT(m_channel_shuffle_src_valid, GSVector4i::zero());
		KM_EXPECT(m_channel_shuffle, false);
		// DetectTextureShuffle: none (field by field: the struct's padding says nothing)
		KM_EXPECT(m_texture_shuffle.type, GSRendererHW::TextureShuffleType::None);
		KM_EXPECT(m_texture_shuffle.channels, GSRendererHW::TextureShuffleChannels_None);
		KM_EXPECT(m_texture_shuffle.real_16_bit_source, false);
		// the main path
		KM_EXPECT(m_process_texture, n.process_texture);
		KM_EXPECT(m_downscale_source, false);
		KM_EXPECT(m_in_target_draw, false);
		KM_EXPECT(m_target_offset, 0u);
		KM_EXPECT(m_using_temp_z, false);
		KM_SAME(m_temp_z_full_copy);
		KM_EXPECT(m_primitive_covers_without_gaps, static_cast<GSState::NoGapsType>(n.covers));
		KM_EXPECT(m_r, n.r_clamped);
		KM_EXPECT(m_r_no_scissor, n.r_ns);
		KM_EXPECT(m_lod, GSVector2i(0, 0));
		KM_EXPECT(m_cached_ctx.TEX0.U64, cc.TEX0.U64);
		KM_EXPECT(m_cached_ctx.TEXA.U64, cc.TEXA.U64);
		KM_EXPECT(m_cached_ctx.CLAMP.U64, cc.CLAMP.U64);
		KM_EXPECT(m_cached_ctx.TEST.U64, cc.TEST.U64);
		KM_EXPECT(m_cached_ctx.FRAME.U64, cc.FRAME.U64);
		KM_EXPECT(m_cached_ctx.ZBUF.U64, cc.ZBUF.U64);
		KM_SAME(m_skip);
		KM_SAME(m_skip_offset);
		KM_SAME(m_split_clear_pages);
		KM_SAME(m_split_texture_shuffle_pages);
		// CleanupDraw(false): the context's scissor and offsets as Draw found them (the drawing context is m_prev_env's)
		KM_SAME(m_prev_env);
		KM_SAME(m_env);
#undef KM_EXPECT
#undef KM_SAME
		++g_st.compared[G_STATE];
		if (k.group_diff[G_STATE])
			++g_st.differ[G_STATE];
	}
}




// ---- live (rung5-map.md "Live grilled", "L2's design") ----
namespace
{
	struct LiveStats
	{
		u64 pairs = 0, drawn = 0, nothing = 0, split = 0, vk_declined = 0, apply_differ = 0, blend_1001 = 0;
		u64 declined[X_COUNT] = {};
		u64 handbacks = 0, hb_clean = 0, hb_checked = 0, hb_differ = 0, hb_unreached = 0;
		u64 hb_by[X_COUNT + 1] = {}; // by reason (X_COUNT: the native shader's own declines)
		std::vector<std::string> evidence;
	};
	LiveStats g_live;
	// by draw class (pcsx2gs::native::DrawClass; the characters build): what Live did with each class's batches
	struct LiveClass
	{
		u64 pairs = 0, drawn = 0, nothing = 0, vk_declined = 0, other = 0; // other: a second Draw, blend 1001
		u64 drawn_no_rt = 0; // of drawn: no colour target (the depth-only pass)
		u64 drawn_no_tex[2] = {}; // of drawn: no texture (Draw's m_process_texture false): the texture off / not needed
		u64 vk_declined_no_tex = 0; // of the native shader's declines: no texture
		u64 declined[X_COUNT] = {};
	};
	LiveClass g_live_by[pcsx2gs::native::K_CLASSES];
	u64 g_live_pair = 0; // the pair Live already ran for (a second Draw in one pair: declined)

	// The armed hand-back check: the cache after the native side's calls, and what they returned.
	struct Handback
	{
		bool armed = false;
		u8 site = 0;
		u8 reason = 0;
		u64 pair = 0;
		std::string state;
		const void* a = nullptr;
		const void* b = nullptr;
		GSVector2i size = {};
	};
	Handback g_hb;

	void LiveNote(const std::string& line)
	{
		if (g_live.evidence.size() < 16)
			g_live.evidence.push_back("  live: " + line + "\n");
	}

	// A view's fields written back into the cache's target (the derivation proved them equal to what the GS's Draw
	// leaves there at the same point: 1e's target groups).
	void ApplyView(GSTextureCache::Target* t, const TargetView& v)
	{
		if (!t)
			return;
		t->m_TEX0 = v.TEX0;
		t->m_32_bits_fmt = v.b32;
		t->m_age = v.age;
		t->m_end_block = v.end_block;
		t->m_alpha_max = v.alpha_max;
		t->m_alpha_min = v.alpha_min;
		t->m_alpha_range = v.alpha_range;
		t->m_valid_alpha_low = v.valid_alpha_low;
		t->m_valid_alpha_high = v.valid_alpha_high;
		t->m_valid_rgb = v.valid_rgb;
		t->m_rt_alpha_scale = v.rt_alpha_scale;
		t->m_last_draw = v.last_draw;
		t->m_valid = v.valid;
		t->m_drawn_since_read = v.drawn;
	}

	// The live oracle: the real cache calls, with the inputs the derivation put in `n` (GSRendererHW::Draw's own calls,
	// line by line: rung5-map.md "L2's design").
	struct LiveOracle final : Oracle
	{
		Capture& c;
		GSTextureCache::Source* src = nullptr;
		GSTextureCache::Target* rt = nullptr;
		GSTextureCache::Target* ds = nullptr;
		GSVector2i t_size = {};
		u8 last = S_NONE; // the capture site right after the last call made (S_NONE: none)
		explicit LiveOracle(Capture& capture, GSClut& clut)
			: c(capture)
			, clut(clut)
		{
		}
		GSClut& clut;
		void Clut(const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA) override { clut.Read32(TEX0, TEXA); }
		bool own = false;     // the swap's step 1, live: the texture came from the port's own cache (no GS cache source)
		SourceView own_view;
		GSTexture* Tex() const { return own ? own_view.texture : (src ? src->m_texture : nullptr); }
		bool Source(Capture& n, SourceView& v) override
		{
			if (pcsx2gs::tex::Live() && pcsx2gs::tex::OwnSource(n.src_TEX0, n.src_TEXA, n.src_CLAMP, n.hash_lod, v))
			{
				src = nullptr;
				own = true;
				own_view = v;
				last = S_SRC_OUT;
				return true;
			}
			GSVector2i range = n.hash_lod_range;
			src = g_texture_cache->LookupSource(true, n.src_TEX0, n.src_TEXA, n.src_CLAMP, n.coverage, n.hash_lod ? &range : nullptr,
				n.possible_shuffle, n.linear, n.src_FRAME, n.req_color, n.req_alpha);
			last = S_SRC_OUT;
			if (pcsx2gs::tex::Fed()) // the swap's step 1, check: the port's own texture for this lookup against the cache's
				pcsx2gs::tex::CheckSource(n.src_TEX0, n.src_TEXA, n.src_CLAMP, n.hash_lod, src);
			SnapSource(src, v);
			return true;
		}
		bool Size(Capture& n, GSVector2i& t) override
		{
			t = g_texture_cache->GetTargetSize(n.src_FRAME.Block(), n.src_FRAME.FBW, n.src_FRAME.PSM, n.valid_size.x, n.valid_size.y,
				n.can_expand);
			t_size = t;
			last = S_SCALE;
			return true;
		}
		bool Depth(Capture& n, TargetView& v) override
		{
			ds = g_texture_cache->LookupDrawTarget(n.ds_TEX0, n.ds_size, n.ds_scale, GSTextureCache::DepthStencil, n.ds_used, 0,
				n.ds_force_preload, n.ds_preserve, n.ds_preserve, n.ds_rect, n.ds_shuffle, n.ds_clear, n.ds_preserve_scale, src,
				nullptr, -1);
			last = S_DS_OUT;
			SnapTarget(ds, v);
			// a draw with no colour target (no Colour call): the temporary Z as the after-draw part reads it
			c.tempz = g_texture_cache->GetTemporaryZ() != nullptr;
			c.tempz_zbp = c.tempz ? g_texture_cache->GetTemporaryZInfo().ZBP : 0;
			return true;
		}
		bool Colour(Capture& n, TargetView& vrt, TargetView& vds) override
		{
			rt = g_texture_cache->LookupDrawTarget(n.rt_TEX0, n.rt_size, n.rt_scale, GSTextureCache::RenderTarget, true, n.rt_fm,
				n.rt_force_preload, n.rt_preserve_rgb, n.rt_preserve_alpha, n.rt_rect, n.rt_possible_shuffle, n.rt_clear,
				n.rt_preserve_scale, src, ds, ds ? n.rt_offset : -1);
			last = S_RT_OUT;
			SnapTarget(rt, vrt);
			SnapTarget(ds, vds);
			c.tempz = g_texture_cache->GetTemporaryZ() != nullptr;
			c.tempz_zbp = c.tempz ? g_texture_cache->GetTemporaryZInfo().ZBP : 0;
			return true;
		}
		bool Combine(Capture& n, TargetView& vrt, TargetView& vds) override
		{
			// what the GS's Draw writes into the targets between the colour lookup and CombineAlignedInsideTargets
			ApplyView(rt, n.rt_mid_pre);
			ApplyView(ds, n.ds_mid_pre);
			if (rt) // no colour target: the GS's Draw combines the depth target alone
				g_texture_cache->CombineAlignedInsideTargets(rt, src);
			g_texture_cache->CombineAlignedInsideTargets(ds, src);
			last = S_MID;
			SnapTarget(rt, vrt);
			SnapTarget(ds, vds);
			return true;
		}
		GSTexture* Resized(bool, const TargetView& v) override { return v.texture; } // the real resize comes after
		void SourceDraw(SourceView& v) override
		{
			if (own)
				v = own_view; // the target lookups change only sources made from targets
			else
				SnapSource(src, v);
		}
		bool Live() const override { return true; }
	};

	template <class T>
	void Bytes(std::string& out, const T& v)
	{
		out.append(reinterpret_cast<const char*>(&v), sizeof(T));
	}
}

bool pcsx2gs::native::HW::TargetOverlaps(u32 bp, u32 bw, u32 psm, const GSVector4i& rect)
{
	const GSTextureCache& tc = *g_texture_cache;
	for (int type = 0; type < 2; type++)
		for (const GSTextureCache::Target* t : tc.m_dst[type])
			if (t->Overlaps(bp, bw, psm, rect))
				return true;
	return false;
}

std::string pcsx2gs::native::HW::CacheState()
{
	std::string out;
	const GSTextureCache& tc = *g_texture_cache;
	for (int type = 0; type < 2; type++)
	{
		Bytes(out, static_cast<u32>(tc.m_dst[type].size()));
		for (const GSTextureCache::Target* t : tc.m_dst[type])
		{
			Bytes(out, t);
			out.append(reinterpret_cast<const char*>(t), sizeof(GSTextureCache::Target));
			for (const GSDirtyRect& d : t->m_dirty)
				Bytes(out, d);
		}
	}
	std::vector<const GSTextureCache::Source*> sources(tc.m_src.m_surfaces.begin(), tc.m_src.m_surfaces.end());
	std::sort(sources.begin(), sources.end());
	Bytes(out, static_cast<u32>(sources.size()));
	for (const GSTextureCache::Source* src : sources)
	{
		Bytes(out, src);
		out.append(reinterpret_cast<const char*>(src), sizeof(GSTextureCache::Source));
	}
	for (u32 page = 0; page < GS_MAX_PAGES; page++)
	{
		if (tc.m_src.m_map[page].empty())
			continue;
		Bytes(out, page);
		for (const GSTextureCache::Source* src : tc.m_src.m_map[page])
			Bytes(out, src);
	}
	for (const GSTextureCache::TargetHeightElem& h : tc.m_target_heights)
		Bytes(out, h);
	std::vector<std::string> hashes;
	for (const auto& [key, entry] : tc.m_hash_cache)
	{
		std::string e;
		Bytes(e, key);
		Bytes(e, entry);
		hashes.push_back(std::move(e));
	}
	std::sort(hashes.begin(), hashes.end());
	for (const std::string& e : hashes)
		out += e;
	Bytes(out, tc.m_source_memory_usage);
	Bytes(out, tc.m_hash_cache_memory_usage);
	Bytes(out, tc.m_hash_cache_replacement_memory_usage);
	Bytes(out, tc.m_target_memory_usage);
	Bytes(out, tc.m_expected_src_bp);
	Bytes(out, tc.m_remembered_src_bp);
	Bytes(out, tc.m_expected_dst_bp);
	Bytes(out, tc.m_remembered_dst_bp);
	Bytes(out, tc.m_temporary_source);
	Bytes(out, tc.m_temporary_z);
	Bytes(out, tc.m_temporary_z_info);
	return out;
}

void pcsx2gs::native::HW::Handback(u8 site, const void* a, const void* b, const GSVector2i* size)
{
	if (!g_hb.armed || g_hb.site != site || g_hb.pair != g_pair)
		return;
	g_hb.armed = false;
	pcsx2gs::g_nativeCap = false; // the check is done: the rest of the GS's Draw records nothing
	++g_live.hb_checked;
	const bool returns = (site == S_SCALE) ? (size && size->x == g_hb.size.x && size->y == g_hb.size.y) : (a == g_hb.a && b == g_hb.b);
	if (CacheState() == g_hb.state && returns)
		return;
	++g_live.hb_differ;
	LiveNote(std::string("hand-back after ") + (g_hb.reason < X_COUNT ? kDeclineNames[g_hb.reason] : "the native shader") + ": the GS's repeated calls " +
		(returns ? "changed the cache" : "returned something else") + " (site " + std::to_string(site) + ", pair " + std::to_string(g_pair) + ")");
}

bool pcsx2gs::native::HW::Live(GSRendererHW& r)
{
	++g_live.pairs;
	LiveClass& L = g_live_by[BatchClass()];
	++L.pairs;
	if (g_live_pair == g_pair)
	{
		++g_live.split; // a second Draw in one pair: the GS's
		++L.other;
		return false;
	}
	g_live_pair = g_pair;
	NativeTrace(&r, r.PRIM, *r.m_context, r.m_xyof, r.m_nativeres, r.m_vt.m_accurate_stq);
	if (!g_nt.ok)
	{
		++g_live.declined[X_NO_RECORD];
		++L.declined[X_NO_RECORD];
		if (pcsx2gs::prof::active())
			pcsx2gs::prof::recordNativeRenderDraw(false, static_cast<uint32_t>(X_NO_RECORD));
		return false;
	}
	// batching: the batch's records are exactly the GS's pending draw (a flush inside a record's packet splits it)
	if (g_nt.idx.size() != r.m_index->tail || g_nt.buf.size() != r.m_vertex->next)
	{
		++g_live.declined[X_BATCH];
		++L.declined[X_BATCH];
		return false;
	}
	g_nt.vt->m_alpha.valid = false;

	// the renderer state the derivation reads (what HW::Entry captures in shadow)
	Capture c;
	c.pair = g_pair;
	c.site = S_ENTRY;
	c.s_n = GSState::s_n;
	c.channel_shuffle = r.m_channel_shuffle;
	c.split_clear = r.m_split_clear_pages != 0;
	c.split_texture_shuffle = r.m_split_texture_shuffle_pages != 0;
	c.gsc = r.m_gsc != nullptr;
	c.oi = r.m_oi != nullptr;
	c.colclip = g_gs_device->GetColorClipTexture() != nullptr;
	c.skip = r.m_skip;
	std::memcpy(static_cast<void*>(&c.draw_env), r.m_draw_env, sizeof(c.draw_env));
	std::memcpy(static_cast<void*>(&c.env), &r.m_env, sizeof(c.env));
	c.flush_reason = static_cast<u8>(r.m_state_flush_reason);
	c.backed_up_ctx = r.m_backed_up_ctx;
	RendererState rs;
	rs.clut = &r.m_mem.m_clut;
	rs.mipmap = r.m_mipmap;
	rs.coverage_alpha_supported = r.IsCoverageAlphaSupported();
	rs.upscale = r.GetUpscaleMultiplier();
	rs.resolution = r.PCRTCDisplays.GetResolution();
	rs.tcoffset = r.m_userhacks_tcoffset;
	const GIFRegPRIM& prim = c.draw_env.PRIM;
	Der d{rs, c, c.draw_env, c.env, prim, c.draw_env.CTXT[prim.CTXT], *g_nt.vt, g_nt.buf, g_nt.idx, {}};
	d.cc.TEX0 = d.ctx.TEX0;
	d.cc.TEXA = c.draw_env.TEXA;
	d.cc.CLAMP = d.ctx.CLAMP;
	d.cc.TEST = d.ctx.TEST;
	d.cc.FRAME = d.ctx.FRAME;
	d.cc.ZBUF = d.ctx.ZBUF;
	d.live = true;
	Capture n;
	LiveOracle o(c, r.m_mem.m_clut); // its Read32 repeated in a hand-back does nothing (GSClut.cpp 364)
	const Decline why = Derive(d, n, o);
	const auto hand_back = [&](u8 reason) {
		if (o.last == S_NONE)
		{
			++g_live.hb_clean;
			return false;
		}
		++g_live.handbacks;
		++g_live.hb_by[reason];
		if (!pcsx2gs::g_nativeChecks.load(std::memory_order_relaxed))
			return false; // play: no snapshot (K, Dec 4: the per-draw dev checks run in dev replays only)
		if (o.own)
		{
			// the texture was the port's own: the GS's Draw looks its source up for the first time, so its cache calls are
			// no repeat to check (counted in render.txt "own textures")
			pcsx2gs::tex::HandBackAfterOwn();
			return false;
		}
		// dev check: armed at the GS's capture site after the same call (rung5-map.md "Live grilled" Q8)
		g_hb.armed = true;
		g_hb.site = o.last;
		g_hb.reason = reason;
		g_hb.pair = g_pair;
		g_hb.state = CacheState();
		g_hb.a = o.last == S_SRC_OUT ? static_cast<const void*>(o.src) : o.last == S_DS_OUT ? static_cast<const void*>(o.ds) :
				 (o.last == S_RT_OUT || o.last == S_MID) ? static_cast<const void*>(o.rt) : nullptr;
		g_hb.b = (o.last == S_RT_OUT || o.last == S_MID) ? static_cast<const void*>(o.ds) : nullptr;
		g_hb.size = o.t_size;
		pcsx2gs::g_nativeCap = true;
		return false;
	};
	if (why != X_NONE)
	{
		++g_live.declined[why];
		++L.declined[why];
		if (pcsx2gs::prof::active())
			pcsx2gs::prof::recordNativeRenderDraw(false, static_cast<uint32_t>(why));
		return hand_back(why);
	}
	if (pcsx2gs::prof::active())
		pcsx2gs::prof::recordNativeRenderDraw(true, 0u);

	// the native shader's own decisions, on the derivation's values: its plan (Precise Depth learns here), nothing drawn
	GsDraw g;
	g.rt = o.rt ? o.rt->m_texture : nullptr; // none: the depth-only draw (Draw's no_rt path)
	g.ds = o.ds->m_texture;
	g.tex = o.Tex(); // none: no texture (TFX 4)
	g.no_texture = n.no_texture != 0;
	g.no_rt = n.no_rt_draw;
	g.sampler.key = n.sampler;
	g.sw_aniso = n.sw_aniso;
	g.automatic_lod = n.automatic_lod;
	g.vertex_scale = n.vertex_scale;
	g.vertex_offset = n.vertex_offset;
	g.st_scale = n.st_scale;
	g.scissor = n.scissor;
	g.drawarea = n.drawarea;
	g.rta_correction = n.rta_correction;
	g.alpha_min = n.alpha_min;
	g.alpha_max = n.alpha_max;
	g.ate_alpha_min = n.ate_amin;
	g.ate_alpha_max = n.ate_amax;
	g.ate2_valid = n.ate2_valid;
	g.ate2_alpha_min = n.ate2_amin;
	g.ate2_alpha_max = n.ate2_amax;
	g.tex_path_plain = !n.ltf && n.aem_fmt == 0 && n.pal_fmt == 0 && !n.region_rect && n.wms < 2 && n.wmt < 2 && !n.adjs &&
					   !n.adjt && !n.tcoffsethack && !n.tex_is_fb && !n.point_sampler && !n.manual_lod && n.depth_fmt == 0 && !n.pal;
	g.prim = *r.PRIM;
	g.ctx = r.m_context;
	g.env = r.m_draw_env;
	g.scissor_cull = r.m_context->scissor.cull;
	g.xyof = r.m_xyof;
	g.nativeres = r.m_nativeres;
	g.max_vertex_count = r.m_max_vertex_count;
	g.rt_size = n.no_rt_draw ? n.ds_conf.tex_size : n.rt_conf.tex_size;
	g.ds_size = n.ds_conf.tex_size;
	g.live = true;
	const DrawResult plan = pcsx2gs::native::Draw(g);
	if (plan == DrawResult::Declined)
	{
		++g_live.vk_declined;
		++L.vk_declined;
		L.vk_declined_no_tex += n.no_texture != 0;
		return hand_back(X_COUNT);
	}

	// ---- phase 3: the draw's bookkeeping, then the draw (nothing declines from here on) ----
	GSTextureCache::Target* const rt = o.rt; // null: no colour target
	GSTextureCache::Target* const ds = o.ds;
	if (rt)
		rt->ResizeTexture(n.new_w, n.new_h);
	ds->ResizeTexture(n.new_w, n.new_h);
	if (n.gen_mips && o.Tex())
		o.Tex()->GenerateMipmapsIfNeeded();
	if (d.unscale && rt)
		rt->UnscaleRTAlpha();
	ApplyView(rt, n.rt_post);
	ApplyView(ds, n.ds_post);
	if (plan == DrawResult::Planned)
	{
		// the plan into the targets as the bookkeeping left them (Nothing: Precise Depth learned at the plan)
		g.rt = rt ? rt->m_texture : nullptr;
		g.ds = ds->m_texture;
		g.tex = o.Tex();
		if (pcsx2gs::native::Submit(g) != DrawResult::Drawn)
			LiveNote("the native draw's plan was not there to submit (pair " + std::to_string(g_pair) + ")");
		++g_live.drawn;
		++L.drawn;
		L.drawn_no_rt += n.no_rt_draw;
		if (n.no_texture)
			++L.drawn_no_tex[n.no_texture - 1];
	}
	else
	{
		++g_live.nothing;
		++L.nothing;
	}
	// after the draw (GSRendererHW::Draw's end): the CLUT, the invalidations
	const Cached& cc = d.cc;
	if (n.inval_fb && rt)
	{
		if (r.m_mem.m_clut.GetGPUTexture() && r.m_mem.m_clut.GetGPUTexture() == rt->m_texture)
			r.m_mem.m_clut.SetGPUTextureDirty(rt->m_last_draw, rt->m_texture);
		g_texture_cache->InvalidateVideoMem(r.m_context->offset.fb, n.real_rect, false);
		g_texture_cache->InvalidateVideoMemType(GSTextureCache::DepthStencil, cc.FRAME.Block(), cc.FRAME.PSM, n.inval_fb_mask);
	}
	if (n.inval_zb)
	{
		g_texture_cache->InvalidateVideoMem(r.m_context->offset.zb, n.real_rect, false);
		g_texture_cache->InvalidateVideoMemType(GSTextureCache::RenderTarget, cc.ZBUF.Block(), cc.ZBUF.PSM, n.inval_zb_mask);
	}
	// what Draw leaves behind (the inventory, rung5-map.md "Live grilled" Q9; the census of K's run 1 checks it)
	r.m_last_channel_shuffle_fbp = 0xffff;
	r.m_last_channel_shuffle_tbp = 0xffff;
	r.m_last_channel_shuffle_end_block = 0xffff;
	r.m_last_rt = nullptr;
	r.m_channel_shuffle_width = 0;
	r.m_full_screen_shuffle = false;
	r.m_channel_shuffle_finish = false;
	r.m_channel_shuffle_src_valid = GSVector4i::zero();
	r.m_channel_shuffle = false;
	r.m_texture_shuffle = GSRendererHW::TextureShuffleInfo();
	r.m_process_texture = n.process_texture && n.no_texture == 0; // Draw drops it when the draw needs nothing from it
	r.m_downscale_source = false;
	r.m_in_target_draw = false;
	r.m_target_offset = 0;
	r.m_using_temp_z = false;
	r.m_primitive_covers_without_gaps = static_cast<GSState::NoGapsType>(n.covers);
	r.m_r = n.r_clamped;
	r.m_r_no_scissor = n.r_ns;
	r.m_lod = GSVector2i(0, 0);
	r.m_cached_ctx.TEX0 = cc.TEX0;
	r.m_cached_ctx.TEXA = cc.TEXA;
	r.m_cached_ctx.CLAMP = cc.CLAMP;
	r.m_cached_ctx.TEST = cc.TEST;
	r.m_cached_ctx.FRAME = cc.FRAME;
	r.m_cached_ctx.ZBUF = cc.ZBUF;
	r.CleanupDraw(false);
	// dev: the targets as the bookkeeping left them = the derivation's (but the texture the resize made); dev replays only
	if (pcsx2gs::g_nativeChecks.load(std::memory_order_relaxed))
	{
		TargetView now;
		TargetView want;
		Cmp k{g_pair};
		if (rt)
		{
			SnapTarget(rt, now);
			want = n.rt_post;
			want.texture = now.texture;
			want.tex_size = now.tex_size;
			k.View(G_STATE, "live rt", want, now);
		}
		SnapTarget(ds, now);
		want = n.ds_post;
		want.texture = now.texture;
		want.tex_size = now.tex_size;
		k.View(G_STATE, "live ds", want, now);
		if (k.any)
			++g_live.apply_differ;
	}
	if (r.m_km_trace_skipped)
		TraceDone(r); // B: FlushPrim skipped the GS's own trace for this draw
	return true;
}

void pcsx2gs::native::LiveEnd()
{
	if (g_hb.armed && g_hb.pair == g_pair)
	{
		g_hb.armed = false;
		++g_live.hb_unreached;
		LiveNote(std::string("hand-back after ") + (g_hb.reason < X_COUNT ? kDeclineNames[g_hb.reason] : "the native shader") +
				 ": the GS's Draw never reached the check's site " + std::to_string(g_hb.site) + " (pair " + std::to_string(g_pair) + ")");
	}
}

std::string pcsx2gs::native::Report1e()
{
	std::string text;
	char line[256];
	std::snprintf(line, sizeof(line), "own lookups (1e): %llu pairs with a GS draw;", static_cast<unsigned long long>(g_st.pairs));
	text += line;
	for (u32 i = 0; i < X_COUNT; i++)
	{
		if (!g_st.declined[i])
			continue;
		std::snprintf(line, sizeof(line), " %s %llu;", kDeclineNames[i], static_cast<unsigned long long>(g_st.declined[i]));
		text += line;
	}
	text += "\n  compared / differ:";
	for (u32 g = 0; g < G_COUNT; g++)
	{
		std::snprintf(line, sizeof(line), "%s %s %llu / %llu", g ? "," : "", kGroupNames[g], static_cast<unsigned long long>(g_st.compared[g]),
			static_cast<unsigned long long>(g_st.differ[g]));
		text += line;
	}
	text += "\n";
	for (const std::string& e : g_st.evidence)
		text += e;
	if (g_take.virtual_takes || g_take.rebuilt)
	{
		// step 6 (rung5-map.md "6a map"): the record path's virtual takes, what read them, rebuilt packets
		static constexpr const char* kWhy[M_COUNT] = {"a closed batch's (detached)", "mixed (a parsed vertex joined)", "hand-back", "the GS's own trace", "dump"};
		std::snprintf(line, sizeof(line), "step 6: virtual takes %llu; materialised %llu vertices (lost %llu):",
			static_cast<unsigned long long>(g_take.virtual_takes), static_cast<unsigned long long>(g_take.materialised_vertices),
			static_cast<unsigned long long>(g_take.materialise_lost));
		text += line;
		for (u32 w = 0; w < M_COUNT; w++)
		{
			std::snprintf(line, sizeof(line), "%s %s %llu", w ? "," : "", kWhy[w], static_cast<unsigned long long>(g_take.materialised[w]));
			text += line;
		}
		std::snprintf(line, sizeof(line), "; rebuilt packets the GS parsed %llu\n", static_cast<unsigned long long>(g_take.rebuilt));
		text += line;
	}
	if (g_take.taken || g_take.trace_skipped)
	{
		// B (rung5-map.md "B grill"): the records the GS took, FlushPrim's own trace
		std::snprintf(line, sizeof(line), "B: records the GS took from the native queue %llu (vertices %llu); FlushPrim's own trace "
			"skipped %llu draws, computed at a hand-back %llu\n", static_cast<unsigned long long>(g_take.taken),
			static_cast<unsigned long long>(g_take.vertices), static_cast<unsigned long long>(g_take.trace_skipped),
			static_cast<unsigned long long>(g_take.trace_handback));
		text += line;
	}
	if (g_live.pairs)
	{
		// live (rung5-map.md "Live grilled"): what Live did, and the hand-back check (Q8)
		std::snprintf(line, sizeof(line), "live: %llu pairs; drawn %llu, nothing to draw %llu; declined:",
			static_cast<unsigned long long>(g_live.pairs), static_cast<unsigned long long>(g_live.drawn),
			static_cast<unsigned long long>(g_live.nothing));
		text += line;
		for (u32 i = 1; i < X_COUNT; i++)
			if (g_live.declined[i])
			{
				std::snprintf(line, sizeof(line), " %s %llu;", kDeclineNames[i], static_cast<unsigned long long>(g_live.declined[i]));
				text += line;
			}
		std::snprintf(line, sizeof(line),
			" blend 1001 %llu; native shader %llu; second Draw in a pair %llu\n  hand-backs: %llu clean (no cache call), %llu after one (checked %llu, "
			"the GS's repeat changed something %llu, check never reached %llu); applied targets != derived %llu\n",
			static_cast<unsigned long long>(g_live.blend_1001), static_cast<unsigned long long>(g_live.vk_declined),
			static_cast<unsigned long long>(g_live.split),
			static_cast<unsigned long long>(g_live.hb_clean), static_cast<unsigned long long>(g_live.handbacks),
			static_cast<unsigned long long>(g_live.hb_checked), static_cast<unsigned long long>(g_live.hb_differ),
			static_cast<unsigned long long>(g_live.hb_unreached), static_cast<unsigned long long>(g_live.apply_differ));
		text += line;
		std::snprintf(line, sizeof(line), "  quads from the screen's origin (the GS's full cover) %llu\n", static_cast<unsigned long long>(g_covered));
		text += line;
		for (u32 c = 0; c < K_CLASSES; c++)
		{
			const LiveClass& L = g_live_by[c];
			if (!L.pairs)
				continue;
			std::snprintf(line, sizeof(line), "  live %s: %llu pairs; drawn %llu (no colour target %llu; no texture: off %llu, not needed %llu), "
				"nothing to draw %llu; native shader %llu (no texture %llu); second Draw / blend 1001 %llu; declined:", kClassNames[c],
				static_cast<unsigned long long>(L.pairs), static_cast<unsigned long long>(L.drawn), static_cast<unsigned long long>(L.drawn_no_rt),
				static_cast<unsigned long long>(L.drawn_no_tex[0]), static_cast<unsigned long long>(L.drawn_no_tex[1]),
				static_cast<unsigned long long>(L.nothing), static_cast<unsigned long long>(L.vk_declined),
				static_cast<unsigned long long>(L.vk_declined_no_tex), static_cast<unsigned long long>(L.other));
			text += line;
			bool any = false;
			for (u32 i = 1; i < X_COUNT; i++)
				if (L.declined[i])
				{
					std::snprintf(line, sizeof(line), " %s %llu;", kDeclineNames[i], static_cast<unsigned long long>(L.declined[i]));
					text += line;
					any = true;
				}
			text += any ? "\n" : " none\n";
		}
		for (u32 i = 0; i <= X_COUNT; i++)
			if (g_live.hb_by[i])
			{
				std::snprintf(line, sizeof(line), "    hand-back after %s: %llu\n", i < X_COUNT ? kDeclineNames[i] : "the native shader",
					static_cast<unsigned long long>(g_live.hb_by[i]));
				text += line;
			}
		for (const std::string& e : g_live.evidence)
			text += e;
	}
	// the census (rung5-map.md "Live grilled" Q9): GSRendererHW's bytes Draw changed on the derived-whole pairs, by member
	std::snprintf(line, sizeof(line), "census (what Draw leaves behind): %llu derived-whole pairs; changed (member: bytes, pairs):\n",
		static_cast<unsigned long long>(g_census_pairs));
	text += line;
	for (size_t i = 0; i < g_census_changed.size();)
	{
		if (!g_census_changed[i])
		{
			i++;
			continue;
		}
		const std::string label = CensusLabel(i);
		size_t j = i;
		u64 most = 0;
		while (j < g_census_changed.size() && (g_census_changed[j] == 0 || CensusLabel(j) == label))
		{
			most = std::max(most, g_census_changed[j]);
			// stop at the member's end or a run of unchanged bytes past it
			if (g_census_changed[j] == 0)
			{
				size_t k = j;
				while (k < g_census_changed.size() && g_census_changed[k] == 0)
					k++;
				if (k >= g_census_changed.size() || CensusLabel(k) != label)
					break;
				j = k;
				continue;
			}
			j++;
		}
		size_t first = i;
		for (const Member& m : g_members)
			if (m.off <= i && i < m.off + m.size && label == m.name)
				first = m.off;
		std::snprintf(line, sizeof(line), "  %s (+%zu..%zu): %llu\n", label.c_str(), i - first, j - first,
			static_cast<unsigned long long>(most));
		text += line;
		i = j;
	}
	return text;
}

// The swap's step 3 (dev, KAMITE_GS_PIXEL; NativeRenderVK.cpp PixelProbe): the GS's own last draw, as PCSX2 configured it:
// <base>.txt (GSHWDrawConfig::DumpConfig) and <base>.bin (the 64-byte VS constants, the PS constants' first 160 bytes, the counts, the
// vertices, the indices) in the working folder
void pcsx2gs::native::HW::ConfDump(const char* base)
{
	GSRendererHW* r = static_cast<GSRendererHW*>(g_gs_renderer.get());
	if (!r)
		return;
	const GSHWDrawConfig& c = r->m_conf;
	GSHWDrawConfig::DumpConfig(std::string(base) + ".txt", c);
	if (std::FILE* f = std::fopen((std::string(base) + ".txt").c_str(), "a"))
	{
		std::fprintf(f, "kamite: texture %dx%d, %d mip levels; HWMipmap %d TriFilter %d; ps.iip %u; provoking last %d\n", c.tex ? c.tex->GetWidth() : 0,
			c.tex ? c.tex->GetHeight() : 0, c.tex ? c.tex->GetMipmapLevels() : 0, GSConfig.HWMipmap ? 1 : 0, static_cast<int>(GSConfig.TriFilter),
			static_cast<unsigned>(c.ps.iip), g_gs_device->Features().provoking_vertex_last ? 1 : 0);
		std::fprintf(f, "kamite: rt %dx%d ds %dx%d scissor %d,%d-%d,%d\n", c.rt ? c.rt->GetWidth() : 0, c.rt ? c.rt->GetHeight() : 0,
			c.ds ? c.ds->GetWidth() : 0, c.ds ? c.ds->GetHeight() : 0, c.scissor.x, c.scissor.y, c.scissor.z, c.scissor.w);
		std::fclose(f);
	}
	if (std::FILE* f = std::fopen((std::string(base) + ".bin").c_str(), "wb"))
	{
		std::fwrite(&c.cb_vs, 1, 64, f);
		std::fwrite(&c.cb_ps, 1, 160, f);
		const u32 counts[4] = {c.nverts, c.nindices, c.sampler.key, static_cast<u32>(c.alpha_test)};
		std::fwrite(counts, 4, 4, f);
		if (c.verts)
			std::fwrite(c.verts, sizeof(GSVertex), c.nverts, f);
		if (c.indices)
			std::fwrite(c.indices, 2, c.nindices, f);
		std::fclose(f);
	}
	// the texture it sampled (level 0, RGBA8): <base>.tex
	if (GSTexture* t = c.tex; t && t->GetFormat() == GSTexture::Format::Color)
	{
		const int w = t->GetWidth(), h = t->GetHeight();
		std::unique_ptr<GSDownloadTexture> dl = g_gs_device->CreateDownloadTexture(w, h, GSTexture::Format::Color);
		if (dl)
		{
			dl->CopyFromTexture(GSVector4i(0, 0, w, h), t, GSVector4i(0, 0, w, h), 0, true);
			dl->Flush();
			if (dl->Map(GSVector4i(0, 0, w, h)))
			{
				if (std::FILE* f = std::fopen((std::string(base) + ".tex").c_str(), "wb"))
				{
					const u32 wh[2] = {static_cast<u32>(w), static_cast<u32>(h)};
					std::fwrite(wh, 4, 2, f);
					for (int y = 0; y < h; y++)
						std::fwrite(dl->GetMapPointer() + static_cast<size_t>(y) * dl->GetMapPitch(), 4, w, f);
					std::fclose(f);
				}
				dl->Unmap();
			}
		}
	}
}
