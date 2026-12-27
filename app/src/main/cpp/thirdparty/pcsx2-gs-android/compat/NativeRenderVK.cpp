


// Rung 5 builds 1c and 1d: the native rasterizer inside pcsx2gs's Vulkan device, and its diff against the GS (the tech
// deck's claude/rung5-map.md; NativeRender.h says what is borrowed and what is the native draw's own). Dev builds only
// send native draws (KAMITE_NATIVE_RENDER=shadow); in shadow the native draw renders into scratch copies of the targets
// and nothing it draws reaches the screen.
//
// The SDL_GPU rule (K, Dec 3): the native draws use only what SDL_GPU also has: one colour output, fixed-function
// blending with ordinary factors and a blend constant, push constants, a combined image sampler, depth output. The diff
// (dev tooling) uses compute with a storage buffer, which SDL_GPU has too.
#include "NativeRender.h"
#include "NativeCapture.h" // HW::ConfDump (the swap's step 3, dev)
#include "pcsx2gs_api.h"

#include "common/Console.h"
#include "GS/GSLocalMemory.h"
#include "GS/GSPerfMon.h"
#include "GS/GSPng.h"
#include "GS/Renderers/HW/GSRendererHW.h"
#include "GS/Renderers/Vulkan/GSDeviceVK.h"
#include "GS/Renderers/Vulkan/GSTextureVK.h"
#include "GS/Renderers/Vulkan/VKBuilders.h"
#include "GS/Renderers/Vulkan/VKShaderCache.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <mutex>
#include <chrono>
#include <thread>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <map>
#include <unordered_map>
#include <vector>

namespace pcsx2gs
{
	extern std::atomic<bool> g_nativePicture;       // compat/Bridge.cpp: pcsx2gs_set_option("native_picture")
	extern std::atomic<bool> g_preciseDepth;        // compat/Bridge.cpp: pcsx2gs_set_option("precise_depth")
	extern std::atomic<bool> g_perspectiveShading; // compat/Bridge.cpp: pcsx2gs_set_option("perspective_shading")
	extern std::atomic<uint32_t> g_frame;           // compat/Bridge.cpp: Vsync
	extern bool g_nativeShadowPair;
	extern bool g_nativeLivePair;                   // compat/Bridge.cpp: the open batch is live
	extern int g_pixelProbeFrame;                   // below: KAMITE_GS_PIXEL (the swap's step 3, dev)
	extern std::vector<u8> g_probeDraw;
}

// GSDeviceVK's friend (GSDeviceVK.h): what the native draw needs of the device that has no public door.
struct KamiteNativeVK
{
	static VkBuffer IndexBuffer(GSDeviceVK* d) { return d->m_index_stream_buffer.GetBuffer(); }
	static u32 VertexStart(GSDeviceVK* d) { return d->m_vertex.start; }
	static u32 IndexStart(GSDeviceVK* d) { return d->m_index.start; }
	static VkSampler Sampler(GSDeviceVK* d, GSHWDrawConfig::SamplerSelector sel) { return d->GetSampler(sel); }
	// a draw with no texture binds the device's placeholder, as the GS does (the shader's TFX 4 samples nothing)
	static GSTextureVK* NullTexture(GSDeviceVK* d) { return d->m_null_texture.get(); }
	// the framebuffer's targets (GSDeviceVK::RenderHW's render pass restart check reads them)
	static GSTextureVK* CurrentRT(GSDeviceVK* d) { return d->m_current_render_target; }
	static GSTextureVK* CurrentDS(GSDeviceVK* d) { return d->m_current_depth_target; }
	// Live: what GSDeviceVK::InvalidateCachedState resets, but the framebuffer and its targets, so the GS's next draw
	// on the same targets goes on in the render pass the native draw used (the live grill's Q7).
	static void InvalidateBindings(GSDeviceVK* d)
	{
		d->m_dirty_flags = GSDeviceVK::ALL_DIRTY_STATE;
		for (u32 i = 0; i < GSDeviceVK::NUM_TFX_TEXTURES; i++)
			d->m_tfx_textures[i] = d->m_null_texture.get();
		d->m_utility_texture = d->m_null_texture.get();
		d->m_current_pipeline_layout = GSDeviceVK::PipelineLayout::Undefined;
		d->m_tfx_texture_descriptor_set = VK_NULL_HANDLE;
		d->m_tfx_rt_descriptor_set = VK_NULL_HANDLE;
		d->m_utility_descriptor_set = VK_NULL_HANDLE;
	}
};

namespace
{
	using pcsx2gs::native::GsDraw;

	// The diff's results buffer (native_diff.glsl's Results): a header, the evidence slots' meta, their pixels.
	constexpr u32 kSlots = 6, kSlotW = 1024, kSlotH = 1024, kSlotPixels = kSlotW * kSlotH;
	constexpr u32 kMetaWords = 12;
	constexpr u32 kMetaAt = 20; // the header's counters (native_diff.glsl's Results up to cur_any)
	constexpr u32 kHeaderWords = kMetaAt + kSlots * kMetaWords;
	constexpr VkDeviceSize kResultsBytes = (static_cast<VkDeviceSize>(kHeaderWords) + kSlots * 2ull * kSlotPixels) * 4ull;
	constexpr u32 kTolerance = 2; // a channel more than 2/255 apart (K's grill, Dec 3: the starting value)
	constexpr u32 kPicSlots = 64;  // the picture digest's ring (frames on the GPU at once, at most)
	constexpr u32 kPicBufSlots = kPicSlots * 2; // the swap's step 4 C: a second ring for the picture after Shade Boost / FXAA

	enum Decline : u32
	{
		D_NOT_VULKAN,
		D_NO_PRIM,
		D_TARGET_RT,
		D_TARGET_DS,
		D_TARGET_TEX,
		D_TARGET_FORMAT,
		D_SCRATCH,
		D_TEXTURE_PATH,
		D_PRIM,
		D_BLEND_1001,
		D_BLEND_OTHER,
		D_ALPHA_ONLY,
		D_ALPHA_OVER,
		D_ALPHA_TEST,
		D_DEPTH,
		D_FRAME,
		D_ENV,
		D_FLAT,
		D_NOTHING,
		D_SPLIT,
		D_PIPELINE,
		D_TFX,
		D_COUNT
	};
	const char* const kDeclineNames[D_COUNT] = {"not Vulkan", "no PRIM in the tag", "no colour target", "no depth target",
		"no texture bound", "target / texture format", "scratch copies failed", "texture path", "not textured STQ triangles", "blend 1001", "other blend", "alpha-only", "alpha over 0x80",
		"alpha test", "depth", "frame", "PABE / DTHE / COLCLAMP / FBA", "flat with different colours", "nothing to draw",
		"packet split into 2+ GS draws", "pipeline failed", "texture function"};

	enum Check : u32
	{
		C_VERTS,
		C_KEPT,
		C_ALPHA_TEST,
		C_DEPTH_WRITE,
		C_BLEND,
		C_PRECISE,
		C_PERSP,
		C_ZFLOOR,
		C_LEARN, // the live grill's Q5 (a): the native draw's commit leaves Precise Depth's state as the GS's did
		C_COUNT
	};
	const char* const kCheckNames[C_COUNT] = {"vertices / indices drawn", "kept vertices / triangles", "alpha test mode", "depth write", "blend on / off",
		"Precise Depth outcome", "Perspective Shading", "zfloor / zclamp", "Precise Depth learning"};

	enum Blend : u32
	{
		B_NONE,
		B_MIX,  // 0101
		B_ADD,  // 0201
		B_MUL,  // 1201
		B_DARK, // 2101 (the effects' darkening particles): Cd (1 - As)
		B_OVER, // 0101 with As over 1 (text at alpha 0xFF, the casino's lamps): no fixed-function blend has it: the shader blends,
				// reading a copy of the picture as it was before the draw
		B_BACK, // 1001 (r602's water, cutscene particles): (Cd - Cs) As + Cd, the same way
		B_SUB,  // 2001 (the water's other layer): Cd - Cs As
	};
	enum AlphaMode : u32
	{
		A_NONE,
		A_KEEP,
		A_SIMPLE_FB_ONLY,
		A_PASS_THEN_FAIL,
	};

	struct alignas(16) NativePC
	{
		float vertex_scale[2];
		float vertex_offset[2];
		float st_scale[2];
		u32 max_depth;
		float depth_scale;
		float fog_aref[4];
		float max_depth_ps;
		float pad[3];
	};
	static_assert(sizeof(NativePC) == 64, "native_draw.glsl's NativePC");

	struct DiffPC
	{
		s32 rect[4];
		u32 serial;
		u32 tol;
	};
	static_assert(sizeof(DiffPC) == 24, "native_diff.glsl's DiffPC");

	// A pipeline: native_draw.glsl's macros and the fixed-function state, as one key.
	union PipeKey
	{
		struct
		{
			u32 iip : 1;
			u32 persp : 1;
			u32 zfloor : 1;
			u32 zclamp : 1;
			u32 atst : 2;   // 0 none, 1 pass, 2 the failing pixels
			u32 blend : 3;  // Blend
			u32 rta : 1;
			u32 fog : 1;
			u32 af : 5;     // anisotropy (0 / 1 = none)
			u32 lod : 1;    // automatic
			u32 zwe : 1;
			u32 ztst : 2;   // ZTST
			u32 color : 1;  // colour written
			u32 blend_const : 1; // the stored alpha through the blend constant (0101 / 2101 without the RT alpha correction)
			u32 no_rt : 1;  // a depth-only render pass (no colour attachment): a draw with no colour target
			u32 tfx : 2;    // 0 MODULATE, 1 HIGHLIGHT2 (N_TFX 3), 2 no texture (N_TFX 4)
			u32 keep_alpha : 1; // the stored alpha masked (FBMSK FF000000: the effects' particles)
		};
		u32 key;
	};

	// A read-only view (step 6, rung5-map.md "6a map": KickCached hands the live queue's storage without copying it).
	template <class T>
	struct View
	{
		const T* p = nullptr;
		size_t n = 0;
		size_t size() const { return n; }
		bool empty() const { return n == 0; }
		const T& operator[](size_t i) const { return p[i]; }
		const T* begin() const { return p; }
		const T* end() const { return p + n; }
		const T* data() const { return p; }
	};
	struct Kicked
	{
		View<GSVertex> buf; // the GS's vertex buffer for the draw, [0, next)
		View<u16> idx;
		u32 next = 0;
		bool z_bits_const = true; // GSVertexTrace::CorrectDepthTrace's test over the drawn vertices, [0, next) (KamiteTraceVertices)
		// the storage when rebuilt from the records (Kick); a live queue's views point into the batch's queue
		std::vector<GSVertex> buf_store;
		std::vector<u16> idx_store;
	};

	// What the native draw decided, kept per serial for the evidence lines.
	struct Info
	{
		u8 mode, blend, outcome, npass;
		bool zwe, persp, iip, rt_cleared, ds_cleared;
		u16 checks; // bit per Check that differed
		u16 tris;
		u8 gs_mode;       // GSHWDrawConfig::AlphaTestMode
		u8 test_ate, test_atst, test_afail, test_aref;
		u8 vert_diff;     // the first vertex field that differed: 1 count, 2 XY, 3 Z, 4 Q, 5 ST, 6 RGBA, 7 FOG, 8 indices
		u16 vert_at;      // which vertex
		bool eq_z;
		u32 gs_q, nat_q, gs_z, nat_z; // that vertex's Q (bits) and Z in the GS's draw and the native one
		s16 ate_amin, ate_amax, amin, amax;
	};

	struct State
	{
		// the open batch's records (batching, K Dec 4: the GS's own draw of their packets), one after another
		std::vector<Pcsx2GsNativeVertex> rec;
		std::vector<u32> rec_starts; // where each record begins in rec
		std::vector<u8> rec_fan;     // each record's PRIM: a fan (clip scenery's pieces), else a strip
		bool has_prim = false;       // every record's packet writes PRIM, a strip or a fan (the GS's queue restarts at each)
		u32 program = 0;             // the open record's
		u32 batch_programs = 0;      // the batch's records' programs (bit 1 << program): its class (ClassOf)
		bool open = false;
		// the record whose packet is on its way (joins the batch at RecordEnd: a flush at its start is the batch's)
		std::vector<Pcsx2GsNativeVertex> cur;
		bool cur_prim = false;
		bool cur_fan = false;
		bool cur_open = false;
		u64 records = 0;
		u64 batch_sizes[7] = {}; // batches by records: 1, 2, 3-4, 5-8, 9-16, 17-32, 33+
		// the batch's queue, built once (the gate, Draw, NoDraw ask for it with the same inputs; kept storage: no
		// allocation per batch, the live cost's heap share in K's Twice of 106a3f8)
		u32 kick_serial = 0xFFFFFFFFu;
		bool kick_valid = false, kick_nativeres = false;
		GSVector4i kick_xyof, kick_cull;
		std::vector<GSVertex> work_verts, pd_verts; // Draw's vertices and Precise Depth's line-tie output (kept storage)
		std::vector<u16> work_idx, pd_idx;
		std::vector<u8> work_done;
		// B (rung5-map.md "B grill"): a live batch's running queue, a record at a time at its packet (KickRecord); the GS
		// takes each record's part instead of parsing the packet, KickCached draws from it when it holds the whole batch
		bool q_on = false;    // the batch keeps one (live)
		bool q_valid = false; // it holds every record kicked so far, as the GS's queue does
		bool q_inputs = false, q_nativeres = false; // the inputs its records were kicked with (the same for all)
		GSVector4i q_xyof, q_cull;
		u32 q_head = 0, q_tail = 0, q_next = 0, q_records = 0;
		std::vector<GSVertex> q_buf; // kept storage: no allocation per batch
		// step 6: a closed batch's queue still backing the GS's virtual vertices (a batch that kept no triangle: its
		// vertices dead unless a packet continues the strip without a PRIM restart); swapped out at the close, never
		// copied unless something reads them (HW::Materialise)
		std::vector<GSVertex> q_detached;
		bool q_detached_on = false;
		std::vector<u16> q_idx;
		bool cur_tried = false, cur_kicked = false; // the open record's packet reached the handler / was kicked
		u32 cur_kick_serial = 0;                    // ... into the queue of this batch
		u64 take_records = 0, take_vertices = 0, q_used = 0, q_rebuilt = 0;
		u64 take_refused[pcsx2gs::native::T_COUNT_REASONS] = {};
		// by draw class (pcsx2gs::native::DrawClass): batches, live draws, declines, B's takes (records' own programs)
		u64 pairs_by[pcsx2gs::native::K_CLASSES] = {}, live_drawn_by[pcsx2gs::native::K_CLASSES] = {};
		u64 take_records_by[pcsx2gs::native::K_CLASSES] = {}, take_vertices_by[pcsx2gs::native::K_CLASSES] = {};
		u32 hooks = 0;
		u32 serial = 0;
		u32 frame_last = 0xFFFFFFFFu;
		u32 frame_draw = 0;

		// counts
		u64 pairs = 0, drawn = 0, passes = 0, issued = 0, nodraw_pairs = 0, nodraw_kept = 0,
			nodraw_kept_gs_had_triangles = 0, nodraw_idx_differ = 0, compare_dropped = 0, rt_cleared = 0, ds_cleared = 0,
			targets_alpha_only = 0;
		// no-draw pairs the GS kept triangles in: where GSRendererHW::Draw stopped (GS) against where the native mirror of
		// Draw's two skips stops (native), [gs stop][native stop]
		u64 nodraw_verdict[3][4] = {};
		std::vector<std::string> nodraw_evidence; // the first disagreements
		std::unordered_map<u32, Info> info;
		std::map<u32, u64> nodraw_lines;
		u64 declined[D_COUNT] = {};
		u64 declined_by[pcsx2gs::native::K_CLASSES][D_COUNT] = {};
		u64 live_drawn = 0; // live: native draws submitted into the real targets
		u64 no_rt_kept_pass = 0, no_rt_depth_pass = 0; // live, no colour target: the open pass's colour target kept / a depth-only pass
		// live: Draw's plan, drawn by Submit once the targets have the draw's bookkeeping (HW::Live's phase 3)
		struct LivePlan
		{
			std::vector<GSVertex> verts;
			std::vector<u16> idx;
			VkPipeline pipes[2] = {};
			VkPipeline pipes_d[2] = {}; // no colour target: the depth-only render pass's (Submit picks; pipes: the GS's render pass restart)
			u32 npass = 0, max_depth = 0;
			float depth_scale = 1.0f;
			bool ready = false;
			GSVector4i read = {}; // B_OVER, B_BACK: the part of the picture to copy first
		} plan;
		std::vector<u8> pd_saved; // live: Precise Depth's state before Draw's commit, put back if Draw then declines
		u64 checks[C_COUNT] = {};
		u64 reads = 0, read_parts = 0; // draws blended by the shader (B_OVER, B_BACK), in how many parts

		// device objects
		GSDeviceVK* dev = nullptr;
		bool failed = false;
		bool push_desc = false;
		VkDescriptorSetLayout dsl = VK_NULL_HANDLE, diff_dsl = VK_NULL_HANDLE;
		VkPipelineLayout layout = VK_NULL_HANDLE, diff_layout = VK_NULL_HANDLE;
		std::unordered_map<u32, VkPipeline> pipes;
		VkPipeline diff[3] = {};
		VkPipeline pic[2] = {}; // the picture digest: PIC_HASH, PIC_CLAIM
		VkBuffer pic_buf = VK_NULL_HANDLE;
		VmaAllocation pic_alloc = VK_NULL_HANDLE;
		u32* pic_map = nullptr;
		VkBuffer results = VK_NULL_HANDLE;
		VmaAllocation results_alloc = VK_NULL_HANDLE;
		u32* results_map = nullptr;
		std::vector<u32> results_copy; // kept when the device goes
		std::string draw_src, diff_src;
		GSTexture* under = nullptr; // B_OVER, B_BACK: the picture before the draw
		GSTexture* scratch_rt = nullptr;
		GSTexture* scratch_ds = nullptr;

		// Target-copy reuse across consecutive reading native draws (non-fbfetch GPUs)
		struct UnderCache
		{
			GSTextureVK* rt = nullptr;
			double gs_draws = -1.0;
			GSVector4i covered = GSVector4i::zero();
			std::vector<GSVector4i> dirty;
			bool valid = false;
		} under_cache;

		// Per-frame descriptor-set cache for devices without VK_KHR_push_descriptor (Mali)
		struct DsCacheEntry
		{
			VkImageView tex = VK_NULL_HANDLE;
			VkSampler samp = VK_NULL_HANDLE;
			VkImageView under = VK_NULL_HANDLE;
			VkDescriptorSet set = VK_NULL_HANDLE;
		};
		static constexpr size_t kDsCacheSize = 128u;
		std::array<DsCacheEntry, kDsCacheSize> ds_cache{};
		VkCommandBuffer ds_cache_cmd = VK_NULL_HANDLE;
		u64 ds_cache_frame = ~0ull;

		// Last dynamic state issued by SubmitLive (valid only while zero GS draws intervene)
		VkCommandBuffer last_live_cmd = VK_NULL_HANDLE;
		double last_live_gs_draws = -1.0;
		VkViewport last_live_vp{};
		VkRect2D last_live_sc{};
		bool last_live_state_valid = false;

		// the draw waiting for its compare
		bool pending = false;
		GSVector4i rect;
		GSTexture* rt = nullptr;
		GSTexture* ds = nullptr;
	};
	State s;
	Kicked s_kick; // the batch's queue (KickCached)

	// ---- the GS's vertex queue for the packet (GSState::VertexKick, triangle strips and fans) ----

	GSVertex ToGSVertex(const Pcsx2GsNativeVertex& r)
	{
		GSVertex v;
		std::memset(&v, 0, sizeof(v));
		v.ST.S = r.s;
		v.ST.T = r.t;
		v.RGBAQ.U32[0] = r.rgba;
		u32 qbits;
		std::memcpy(&qbits, &r.q, 4);
		v.RGBAQ.Q = qbits == 0 ? FLT_MIN : r.q; // GSState::GIFPackedRegHandlerSTQRGBAXYZF2: Q 0 -> FLT_MIN
		v.XYZ.X = r.x;
		v.XYZ.Y = r.y;
		v.XYZ.Z = r.z & 0x00FFFFFFu;
		v.FOG = r.fog;
		return v;
	}

	// One vertex into a strip queue, as GSState::VertexKick<GS_TRIANGLESTRIP> does: the strip's triangles the GS keeps
	// (off the scissor, no pixel centre, degenerate: culled; the vertex's ADC bit: no triangle) and its vertex buffer
	// with the copy-down VertexKick does when culled triangles leave a gap. x / y: the vertex's 12.4 XY minus XYOFFSET.
	// fan: VertexKick<GS_TRIANGLEFAN> instead: each triangle is (the fan's first vertex, the last two), a culled one
	// moves nothing, a kept one sets next to the tail (no copy-down).
	struct StripQueue
	{
		u32 head = 0, tail = 0, next = 0, xy_tail = 0;
		u32 grow = 0; // the highest tail at VertexKick's growth checks (0: none reached)
		s32 ring[4][2] = {};
		s32 xyhead[2] = {}; // a fan's first vertex (VertexKick's xyhead: kept when tail == head)
	};

	inline void KickOne(StripQueue& q, GSVertex* buf, std::vector<u16>& idx, const GSVertex& v, bool adc, s32 x, s32 y,
		const GSVector4i& cull, bool nativeres, bool fan)
	{
		buf[q.tail] = v;
		q.ring[q.xy_tail & 3][0] = x;
		q.ring[q.xy_tail & 3][1] = y;
		if (fan && q.tail == q.head)
		{
			q.xyhead[0] = x;
			q.xyhead[1] = y;
		}
		q.tail++;
		q.xy_tail++;
		if (q.tail - q.head < 3)
			return;
		q.grow = std::max(q.grow, q.tail);
		bool skip = adc;
		if (!skip)
		{
			const s32* v0 = q.ring[(q.xy_tail - 1) & 3];
			const s32* v1 = q.ring[(q.xy_tail - 2) & 3];
			const s32* v2 = fan ? q.xyhead : q.ring[(q.xy_tail - 3) & 3];
			s32 b[4] = {std::min({v0[0], v1[0], v2[0]}), std::min({v0[1], v1[1], v2[1]}),
				std::max({v0[0], v1[0], v2[0]}), std::max({v0[1], v1[1], v2[1]})};
			if (nativeres)
			{
				// the interior pixel centres
				b[0] = (b[0] + 0xF) & ~0xF;
				b[1] = (b[1] + 0xF) & ~0xF;
				b[2] = ((b[2] - 1) & ~0xF) + 1;
				b[3] = ((b[3] - 1) & ~0xF) + 1;
			}
			else
			{
				if ((b[2] & 0xF) == 0)
					b[2] -= 1;
				if ((b[3] & 0xF) == 0)
					b[3] -= 1;
			}
			const s32 ex[4] = {b[0], b[1], b[2] + 1, b[3] + 1};
			const s32 in[4] = {std::max(ex[0], cull.x), std::max(ex[1], cull.y), std::min(ex[2], cull.z), std::min(ex[3], cull.w)};
			bool test = !(in[0] < in[2] && in[1] < in[3]);
			test |= !(b[0] < b[2] && b[1] < b[3]);
			const auto eq = [](const s32* a, const s32* c) { return a[0] == c[0] && a[1] == c[1]; };
			test |= eq(v0, v1) || eq(v1, v2) || eq(v0, v2);
			skip = test;
		}
		if (skip)
		{
			if (!fan)
				q.head++;
			return;
		}
		if (fan)
		{
			idx.push_back(static_cast<u16>(q.head));
			idx.push_back(static_cast<u16>(q.tail - 2));
			idx.push_back(static_cast<u16>(q.tail - 1));
			q.next = q.tail;
			return;
		}
		if (q.next < q.head)
		{
			buf[q.next + 0] = buf[q.head + 0];
			buf[q.next + 1] = buf[q.head + 1];
			buf[q.next + 2] = buf[q.head + 2];
			q.head = q.next;
			q.tail = q.next + 3;
		}
		idx.push_back(static_cast<u16>(q.head + 0));
		idx.push_back(static_cast<u16>(q.head + 1));
		idx.push_back(static_cast<u16>(q.head + 2));
		q.head++;
		q.next = q.head + 2;
	}

	// The live queue's record kick (KickRecord; rung5-map.md "Step 6 speed"): what KickOne does for each vertex of one
	// record, inlined and specialised for fan / native resolution: the vertex built in place, the indices through a
	// pointer into storage sized beforehand, the same arithmetic. Same results as KickOne vertex for vertex (proven
	// offline, Dec 6: 400,000 random records, 8.2 M vertices, 2.3 M kept triangles, 0 differences). ip: the next slot.
	template <bool fan, bool nativeres>
	__forceinline void KickRun(StripQueue& q, GSVertex* RESTRICT buf, u16*& ip, const Pcsx2GsNativeVertex* RESTRICT rec,
		u32 n, s32 xo, s32 yo, u32 uv, const GSVector4i& cullv)
	{
		const s32 cull[4] = {cullv.x, cullv.y, cullv.z, cullv.w};
		s32 ring[4][2];
		std::memcpy(ring, q.ring, sizeof(ring));
		s32 hx = q.xyhead[0], hy = q.xyhead[1];
		u32 head = q.head, tail = q.tail, next = q.next, xy_tail = q.xy_tail, grow = q.grow;
		for (u32 i = 0; i < n; i++)
		{
			const Pcsx2GsNativeVertex& r = rec[i];
			u32 sb, tb, qb;
			std::memcpy(&sb, &r.s, 4);
			std::memcpy(&tb, &r.t, 4);
			std::memcpy(&qb, &r.q, 4);
			if (qb == 0)
				qb = 0x00800000u;
			GSVertex& d = buf[tail];
			d.m[0] = GSVector4i(static_cast<int>(sb), static_cast<int>(tb), static_cast<int>(r.rgba), static_cast<int>(qb));
			d.m[1] = GSVector4i(static_cast<int>(r.x | static_cast<u32>(r.y) << 16), static_cast<int>(r.z & 0x00FFFFFFu),
				static_cast<int>(uv), static_cast<int>(r.fog));
			const s32 x = static_cast<s32>(r.x) - xo, y = static_cast<s32>(r.y) - yo;
			ring[xy_tail & 3][0] = x;
			ring[xy_tail & 3][1] = y;
			if (fan && tail == head)
			{
				hx = x;
				hy = y;
			}
			tail++;
			xy_tail++;
			if (tail - head < 3)
				continue;
			grow = std::max(grow, tail);
			bool skip = r.adc != 0;
			if (!skip)
			{
				const s32* v0 = ring[(xy_tail - 1) & 3];
				const s32* v1 = ring[(xy_tail - 2) & 3];
				const s32 v2x = fan ? hx : ring[(xy_tail - 3) & 3][0];
				const s32 v2y = fan ? hy : ring[(xy_tail - 3) & 3][1];
				s32 b0 = std::min(std::min(v0[0], v1[0]), v2x), b1 = std::min(std::min(v0[1], v1[1]), v2y);
				s32 b2 = std::max(std::max(v0[0], v1[0]), v2x), b3 = std::max(std::max(v0[1], v1[1]), v2y);
				if constexpr (nativeres)
				{
					b0 = (b0 + 0xF) & ~0xF;
					b1 = (b1 + 0xF) & ~0xF;
					b2 = ((b2 - 1) & ~0xF) + 1;
					b3 = ((b3 - 1) & ~0xF) + 1;
				}
				else
				{
					b2 -= (b2 & 0xF) == 0;
					b3 -= (b3 & 0xF) == 0;
				}
				const s32 i0 = std::max(b0, cull[0]), i1 = std::max(b1, cull[1]);
				const s32 i2 = std::min(b2 + 1, cull[2]), i3 = std::min(b3 + 1, cull[3]);
				skip = !(i0 < i2 && i1 < i3) | !(b0 < b2 && b1 < b3) |
					   (v0[0] == v1[0] && v0[1] == v1[1]) | (v1[0] == v2x && v1[1] == v2y) | (v0[0] == v2x && v0[1] == v2y);
			}
			if (skip)
			{
				if (!fan)
					head++;
				continue;
			}
			if constexpr (fan)
			{
				ip[0] = static_cast<u16>(head);
				ip[1] = static_cast<u16>(tail - 2);
				ip[2] = static_cast<u16>(tail - 1);
				ip += 3;
				next = tail;
			}
			else
			{
				if (next < head)
				{
					buf[next + 0] = buf[head + 0];
					buf[next + 1] = buf[head + 1];
					buf[next + 2] = buf[head + 2];
					head = next;
					tail = next + 3;
				}
				ip[0] = static_cast<u16>(head + 0);
				ip[1] = static_cast<u16>(head + 1);
				ip[2] = static_cast<u16>(head + 2);
				ip += 3;
				head++;
				next = head + 2;
			}
		}
		std::memcpy(q.ring, ring, sizeof(ring));
		q.xyhead[0] = hx;
		q.xyhead[1] = hy;
		q.head = head;
		q.tail = tail;
		q.next = next;
		q.xy_tail = xy_tail;
		q.grow = grow;
	}

	// GSVertexTrace::CorrectDepthTrace (triangles): every vertex in the buffer at FlushPrim, [0, tail), including the ones
	// of culled triangles and the strip's last two, must carry vertex 0's set bits (Z odd) or no others (Z even)
	bool ZBitsConst(const GSVertex* buf, u32 tail)
	{
		if (tail == 0)
			return true;
		const u32 z0 = buf[0].XYZ.Z;
		u32 z = z0;
		for (u32 i = 0; i < tail; i++)
			z = (z0 & 1) ? (z & buf[i].XYZ.Z) : (z | buf[i].XYZ.Z);
		return z == z0;
	}

	// The batch's queue rebuilt from its records (KickOne each), each packet's PRIM write restarting the queue as
	// GSState::ApplyPRIM does (no indices yet: from 0; else after the last kept vertex, the earlier strip's last two
	// dropped).
	void Kick(const GSDrawingContext& ctx, const GSVector4i& xyof, bool nativeres, Kicked& out)
	{
		out.buf_store.assign(s.rec.size() + 3, GSVertex{});
		out.idx_store.clear();
		StripQueue q;
		const GSVector4i& cull = ctx.scissor.cull;
		size_t record = 0;
		bool fan = false;
		const auto restart = [&](size_t i) {
			// every record starting here (an empty one too), as each packet's PRIM write does
			for (; record < s.rec_starts.size() && s.rec_starts[record] == i; record++)
			{
				if (out.idx_store.empty())
					q.next = 0;
				q.head = q.tail = q.next;
				fan = s.rec_fan[record] != 0;
			}
		};
		for (size_t i = 0; i < s.rec.size(); i++)
		{
			restart(i);
			const Pcsx2GsNativeVertex& r = s.rec[i];
			KickOne(q, out.buf_store.data(), out.idx_store, ToGSVertex(r), r.adc != 0, static_cast<s32>(r.x) - xyof.x,
				static_cast<s32>(r.y) - xyof.y, cull, nativeres, fan);
		}
		restart(s.rec.size()); // records with no vertex at the end
		out.next = q.next;
		out.z_bits_const = ZBitsConst(out.buf_store.data(), q.next);
		out.buf_store.resize(q.next);
		out.buf = {out.buf_store.data(), out.buf_store.size()};
		out.idx = {out.idx_store.data(), out.idx_store.size()};
	}

	// The open batch's queue, once per batch and inputs. B: a live batch's running
	// queue when it holds every record of the batch, kicked with these inputs; else rebuilt from the records.
	const Kicked& KickCached(const GSDrawingContext& ctx, const GSVector4i& xyof, bool nativeres)
	{
		const GSVector4i& cull = ctx.scissor.cull;
		if (!s.kick_valid || s.kick_serial != s.serial || s.kick_nativeres != nativeres || !s.kick_xyof.eq(xyof) ||
			!s.kick_cull.eq(cull))
		{
			if (s.q_on && s.q_valid && s.q_records != 0 && s.q_records == s.rec_starts.size() && s.q_nativeres == nativeres &&
				s.q_xyof.eq(xyof) && s.q_cull.eq(cull))
			{
				// views of the queue (valid until its next record or the batch's end: both clear kick_valid)
				s_kick.buf = {s.q_buf.data(), s.q_next};
				s_kick.idx = {s.q_idx.data(), s.q_idx.size()};
				s_kick.next = s.q_next;
				s_kick.z_bits_const = ZBitsConst(s.q_buf.data(), s.q_next);
				++s.q_used;
			}
			else
			{
				Kick(ctx, xyof, nativeres, s_kick);
				if (s.q_on)
					++s.q_rebuilt;
			}
			s.kick_valid = true;
			s.kick_serial = s.serial;
			s.kick_nativeres = nativeres;
			s.kick_xyof = xyof;
			s.kick_cull = cull;
		}
		return s_kick;
	}

	// GSState::PrimitiveOverlap for triangles without AA1: 3 vertices, or two triangles making a quad
	// (AreTrianglesQuadNonAA), cannot overlap.
	bool NoOverlap(const Kicked& k)
	{
		if (k.next < 4)
			return true;
		if (k.idx.size() != 6)
			return false;
		const auto xy = [&k](u16 i) { return k.buf[i].XYZ.U32[0]; };
		const u32 v0[3] = {xy(k.idx[0]), xy(k.idx[1]), xy(k.idx[2])};
		const u32 v1[3] = {xy(k.idx[3]), xy(k.idx[4]), xy(k.idx[5])};
		for (int i = 0; i < 3; i++)
		{
			for (int j = 0; j < 3; j++)
			{
				const u32 a0 = v0[i], a1 = v0[(i + 1) % 3], b0 = v1[j], b1 = v1[(j + 1) % 3];
				if ((a0 == b0 && a1 == b1) || (a0 == b1 && a1 == b0))
				{
					const int xs0 = static_cast<int>(v0[(i + 0) % 3] & 0xFFFF), ys0 = static_cast<int>(v0[(i + 0) % 3] >> 16);
					const int xs1 = static_cast<int>(v0[(i + 1) % 3] & 0xFFFF), ys1 = static_cast<int>(v0[(i + 1) % 3] >> 16);
					const int xn0 = static_cast<int>(v0[(i + 2) % 3] & 0xFFFF), yn0 = static_cast<int>(v0[(i + 2) % 3] >> 16);
					const int xn1 = static_cast<int>(v1[(j + 2) % 3] & 0xFFFF), yn1 = static_cast<int>(v1[(j + 2) % 3] >> 16);
					const int dxs = xs1 - xs0, dys = ys1 - ys0;
					const int cross0 = (xn0 - xs0) * dys - (yn0 - ys0) * dxs;
					const int cross1 = (xn1 - xs0) * dys - (yn1 - ys0) * dxs;
					return (cross0 < 0) != (cross1 < 0);
				}
			}
		}
		return false;
	}

	// Whether two triangles share a pixel (an edge or a corner in common doesn't count): no edge of either parts them.
	bool TrianglesMeet(const GSVertex* const* a, const GSVertex* const* b)
	{
		for (int t = 0; t < 2; t++, std::swap(a, b))
			for (int i = 0; i < 3; i++)
			{
				const s64 x = a[i]->XYZ.X, y = a[i]->XYZ.Y, dx = a[(i + 1) % 3]->XYZ.X - x, dy = a[(i + 1) % 3]->XYZ.Y - y;
				const auto side = [&](const GSVertex* v) { return dx * (v->XYZ.Y - y) - dy * (v->XYZ.X - x); };
				const s64 own = side(a[(i + 2) % 3]);
				if (own == 0)
					return false; // no area
				if (own > 0 ? side(b[0]) <= 0 && side(b[1]) <= 0 && side(b[2]) <= 0 : side(b[0]) >= 0 && side(b[1]) >= 0 && side(b[2]) >= 0)
					return false;
			}
		return true;
	}

	// B_OVER, B_BACK: a triangle over another of the same draw blends with what that one left (the water's layers): how many indices
	// from `first` on can go together.
	size_t ApartFrom(const std::vector<GSVertex>& verts, const std::vector<u16>& idx, size_t first)
	{
		constexpr size_t kMost = 3 * 1024; // the cost grows with its square
		size_t end = first;
		for (; end + 3 <= idx.size() && end - first < kMost; end += 3)
		{
			const GSVertex* const t[3] = {&verts[idx[end]], &verts[idx[end + 1]], &verts[idx[end + 2]]};
			const auto [l, r] = std::minmax({t[0]->XYZ.X, t[1]->XYZ.X, t[2]->XYZ.X});
			const auto [u, d] = std::minmax({t[0]->XYZ.Y, t[1]->XYZ.Y, t[2]->XYZ.Y});
			for (size_t i = first; i < end; i += 3)
			{
				const GSVertex* const o[3] = {&verts[idx[i]], &verts[idx[i + 1]], &verts[idx[i + 2]]};
				if ((o[0]->XYZ.X <= l && o[1]->XYZ.X <= l && o[2]->XYZ.X <= l) || (o[0]->XYZ.X >= r && o[1]->XYZ.X >= r && o[2]->XYZ.X >= r) ||
					(o[0]->XYZ.Y <= u && o[1]->XYZ.Y <= u && o[2]->XYZ.Y <= u) || (o[0]->XYZ.Y >= d && o[1]->XYZ.Y >= d && o[2]->XYZ.Y >= d))
					continue;
				if (TrianglesMeet(t, o))
					return end;
			}
		}
		return end;
	}

	// ---- device objects ----

	void DestroyObjects(VkDevice vd)
	{
		for (auto& [key, p] : s.pipes)
			if (p != VK_NULL_HANDLE)
				vkDestroyPipeline(vd, p, nullptr);
		s.pipes.clear();
		for (VkPipeline& p : s.diff)
		{
			if (p != VK_NULL_HANDLE)
				vkDestroyPipeline(vd, p, nullptr);
			p = VK_NULL_HANDLE;
		}
		for (VkPipeline& p : s.pic)
		{
			if (p != VK_NULL_HANDLE)
				vkDestroyPipeline(vd, p, nullptr);
			p = VK_NULL_HANDLE;
		}
		if (s.layout != VK_NULL_HANDLE)
			vkDestroyPipelineLayout(vd, s.layout, nullptr);
		if (s.diff_layout != VK_NULL_HANDLE)
			vkDestroyPipelineLayout(vd, s.diff_layout, nullptr);
		if (s.dsl != VK_NULL_HANDLE)
			vkDestroyDescriptorSetLayout(vd, s.dsl, nullptr);
		if (s.diff_dsl != VK_NULL_HANDLE)
			vkDestroyDescriptorSetLayout(vd, s.diff_dsl, nullptr);
		s.layout = s.diff_layout = VK_NULL_HANDLE;
		s.dsl = s.diff_dsl = VK_NULL_HANDLE;
	}

	std::string Header()
	{
		return "#version 460 core\n";
	}

	bool EnsureDevice(GSDeviceVK* dev)
	{
		if (!dev || dev->GetRenderAPI() != RenderAPI::Vulkan)
			return false;
		if (s.dev == dev)
			return !s.failed;
		s.dev = dev;
		s.failed = true;
		s.push_desc = dev->GetOptionalExtensions().vk_khr_push_descriptor;
		const VkDevice vd = dev->GetDevice();

		const std::optional<std::string> draw_src = GSDevice::ReadShaderSource("shaders/vulkan/native_draw.glsl");
		const std::optional<std::string> diff_src = GSDevice::ReadShaderSource("shaders/vulkan/native_diff.glsl");
		if (!draw_src || !diff_src)
		{
			Console.Error("pcsx2gs: native rasterizer: shaders/vulkan/native_draw.glsl or native_diff.glsl missing");
			return false;
		}
		s.draw_src = *draw_src;
		s.diff_src = *diff_src;

		Vulkan::DescriptorSetLayoutBuilder dslb;
		Vulkan::PipelineLayoutBuilder plb;
		if (s.push_desc)
			dslb.SetPushFlag();
		dslb.AddBinding(0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT);
		dslb.AddBinding(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT); // s.under
		if ((s.dsl = dslb.Create(vd)) == VK_NULL_HANDLE)
			return false;
		plb.AddPushConstants(VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(NativePC));
		plb.AddDescriptorSet(s.dsl);
		if ((s.layout = plb.Create(vd)) == VK_NULL_HANDLE)
			return false;

		if (!s.diff_src.empty() && (pcsx2gs::g_nativeShadowPair || pcsx2gs::g_nativePicture.load(std::memory_order_relaxed)))
		{
			if (s.push_desc)
				dslb.SetPushFlag();
			for (u32 b = 0; b < 4; b++)
				dslb.AddBinding(b, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT);
			dslb.AddBinding(4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT);
			if ((s.diff_dsl = dslb.Create(vd)) == VK_NULL_HANDLE)
				return false;
			plb.AddPushConstants(VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(DiffPC));
			plb.AddDescriptorSet(s.diff_dsl);
			if ((s.diff_layout = plb.Create(vd)) == VK_NULL_HANDLE)
				return false;

			static const char* const kDiffMacros[5] = {"DIFF_COMPARE", "DIFF_CLAIM", "DIFF_EVIDENCE", "PIC_HASH", "PIC_CLAIM"};
			for (u32 i = 0; i < 5; i++)
			{
				if (i < 3 && !pcsx2gs::g_nativeShadowPair)
					continue;
				if (i >= 3 && !pcsx2gs::g_nativePicture.load(std::memory_order_relaxed))
					continue;
				const std::string src = Header() + "#define " + kDiffMacros[i] + " 1\n" + s.diff_src;
				const VkShaderModule cs = g_vulkan_shader_cache->GetComputeShader(src);
				if (cs == VK_NULL_HANDLE)
					return false;
				Vulkan::ComputePipelineBuilder cpb;
				cpb.SetShader(cs, "main");
				cpb.SetPipelineLayout(s.diff_layout);
				VkPipeline& pipe = i < 3 ? s.diff[i] : s.pic[i - 3];
				pipe = cpb.Create(vd, g_vulkan_shader_cache->GetPipelineCache(true));
				vkDestroyShaderModule(vd, cs, nullptr);
				if (pipe == VK_NULL_HANDLE)
					return false;
			}
			if (pcsx2gs::g_nativePicture.load(std::memory_order_relaxed))
			{
				// the picture digest's slots: frame + 1, sum 1, sum 2, size (native_diff.glsl's Pictures)
				const VkBufferCreateInfo pbci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, kPicBufSlots * 16ull,
					VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
				VmaAllocationCreateInfo paci = {};
				paci.usage = VMA_MEMORY_USAGE_AUTO;
				paci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
				VmaAllocationInfo pai = {};
				if (vmaCreateBuffer(dev->GetAllocator(), &pbci, &paci, &s.pic_buf, &s.pic_alloc, &pai) != VK_SUCCESS)
					return false;
				s.pic_map = static_cast<u32*>(pai.pMappedData);
				std::memset(s.pic_map, 0, kPicBufSlots * 16);
				vmaFlushAllocation(dev->GetAllocator(), s.pic_alloc, 0, kPicBufSlots * 16);
			}
			if (pcsx2gs::g_nativeShadowPair)
			{
				const VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, kResultsBytes,
					VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
				VmaAllocationCreateInfo aci = {};
				aci.usage = VMA_MEMORY_USAGE_AUTO;
				aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
				VmaAllocationInfo ai = {};
				if (vmaCreateBuffer(dev->GetAllocator(), &bci, &aci, &s.results, &s.results_alloc, &ai) != VK_SUCCESS)
					return false;
				s.results_map = static_cast<u32*>(ai.pMappedData);
				std::memset(s.results_map, 0, kHeaderWords * 4);
				vmaFlushAllocation(dev->GetAllocator(), s.results_alloc, 0, kHeaderWords * 4);
			}
		}
		s.results_copy.clear();

		s.failed = false;
		return true;
	}

	VkPipeline GetPipeline(PipeKey k)
	{
		if (const auto it = s.pipes.find(k.key); it != s.pipes.end())
			return it->second;
		const auto pipeT0 = std::chrono::steady_clock::now();
		GSDeviceVK* const dev = s.dev;
		const VkDevice vd = dev->GetDevice();
		char defs[512];
		std::snprintf(defs, sizeof(defs),
			"#define N_IIP %u\n#define N_PERSP_COLOR %u\n#define N_ZFLOOR %u\n#define N_ZCLAMP %u\n#define N_ATST %u\n"
			"#define N_BLEND %u\n#define N_RTA %u\n#define N_FOG %u\n#define N_AF %u\n#define N_LOD %u\n#define N_TFX %u\n",
			k.iip, k.persp, k.zfloor, k.zclamp, k.atst, k.blend, k.rta, k.fog, k.af, k.lod, k.tfx == 1 ? 3u : k.tfx == 2 ? 4u : 0u);
		const VkShaderModule vs = g_vulkan_shader_cache->GetVertexShader(Header() + "#define VERTEX_SHADER 1\n" + defs + s.draw_src);
		const VkShaderModule fs = g_vulkan_shader_cache->GetFragmentShader(Header() + "#define FRAGMENT_SHADER 1\n" + defs + s.draw_src);
		VkPipeline pipe = VK_NULL_HANDLE;
		if (vs != VK_NULL_HANDLE && fs != VK_NULL_HANDLE)
		{
			Vulkan::GraphicsPipelineBuilder gpb;
			gpb.SetPipelineLayout(s.layout);
			gpb.SetRenderPass(dev->GetTFXRenderPass(!k.no_rt, true, false, false, false, false, VK_ATTACHMENT_LOAD_OP_LOAD,
								  VK_ATTACHMENT_LOAD_OP_LOAD),
				0);
			gpb.SetPrimitiveTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
			gpb.SetRasterizationState(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE, VK_FRONT_FACE_CLOCKWISE);
			gpb.SetDynamicViewportAndScissorState();
			gpb.AddDynamicState(VK_DYNAMIC_STATE_BLEND_CONSTANTS);
			gpb.SetVertexShader(vs);
			gpb.SetFragmentShader(fs);
			gpb.AddVertexBuffer(0, sizeof(GSVertex));
			gpb.AddVertexAttribute(0, 0, VK_FORMAT_R32G32_SFLOAT, 0);   // ST
			gpb.AddVertexAttribute(1, 0, VK_FORMAT_R8G8B8A8_UINT, 8);   // RGBA
			gpb.AddVertexAttribute(2, 0, VK_FORMAT_R32_SFLOAT, 12);     // Q
			gpb.AddVertexAttribute(3, 0, VK_FORMAT_R16G16_UINT, 16);    // XY
			gpb.AddVertexAttribute(4, 0, VK_FORMAT_R32_UINT, 20);       // Z
			gpb.AddVertexAttribute(6, 0, VK_FORMAT_R8G8B8A8_UNORM, 28); // FOG
			static const VkCompareOp ztst[] = {
				VK_COMPARE_OP_NEVER, VK_COMPARE_OP_ALWAYS, VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_GREATER};
			gpb.SetDepthState(k.ztst != ZTST_ALWAYS || k.zwe, k.zwe, ztst[k.ztst]);
			const VkColorComponentFlags mask = k.color ? (VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
															 VK_COLOR_COMPONENT_B_BIT | (k.keep_alpha ? 0 : VK_COLOR_COMPONENT_A_BIT)) :
														 0;
			if (k.no_rt)
				gpb.ClearBlendAttachments(); // no colour attachment in the pass
			else switch (k.blend)
			{
				case B_MIX:
					gpb.SetBlendAttachment(0, true, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD,
						k.blend_const ? VK_BLEND_FACTOR_CONSTANT_COLOR : VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO,
						VK_BLEND_OP_ADD, mask);
					break;
				case B_ADD:
					gpb.SetBlendAttachment(0, true, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD,
						VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, mask);
					break;
				case B_MUL:
					gpb.SetBlendAttachment(0, true, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD,
						VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, mask);
					break;
				case B_SUB:
					gpb.SetBlendAttachment(0, true, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_REVERSE_SUBTRACT,
						VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, mask);
					break;
				case B_DARK: // the shader's alpha = As / 128, its colour unused; the stored alpha as B_MIX's
					gpb.SetBlendAttachment(0, true, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD,
						k.blend_const ? VK_BLEND_FACTOR_CONSTANT_COLOR : VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO,
						VK_BLEND_OP_ADD, mask);
					break;
				default:
					gpb.SetBlendAttachment(0, false, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD,
						VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, mask);
					break;
			}
			pipe = gpb.Create(vd, g_vulkan_shader_cache->GetPipelineCache(true));
		}
		if (vs != VK_NULL_HANDLE)
			vkDestroyShaderModule(vd, vs, nullptr);
		if (fs != VK_NULL_HANDLE)
			vkDestroyShaderModule(vd, fs, nullptr);
		s.pipes.emplace(k.key, pipe);
		const double pipeMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - pipeT0).count();
		if (pipeMs >= 2.0)
			Console.Warning("NativeRenderVK: pipeline miss key=0x%016llx compiled in %.2f ms",
				static_cast<unsigned long long>(k.key), pipeMs);
		return pipe;
	}

	bool EnsureScratch(GSTexture* rt, GSTexture* ds)
	{
		const auto fits = [](GSTexture* have, GSTexture* want) {
			return have && have->GetWidth() == want->GetWidth() && have->GetHeight() == want->GetHeight() &&
				   have->GetFormat() == want->GetFormat();
		};
		if (!fits(s.scratch_rt, rt))
		{
			if (s.scratch_rt)
				g_gs_device->Recycle(s.scratch_rt);
			s.scratch_rt = g_gs_device->CreateRenderTarget(rt->GetWidth(), rt->GetHeight(), rt->GetFormat(), false);
		}
		if (!fits(s.scratch_ds, ds))
		{
			if (s.scratch_ds)
				g_gs_device->Recycle(s.scratch_ds);
			s.scratch_ds = g_gs_device->CreateDepthStencil(ds->GetWidth(), ds->GetHeight(), false);
		}
		return s.scratch_rt && s.scratch_ds;
	}

	// GSState::TryAlphaTest's verdict on the alpha range (GREATER / GEQUAL, the ones the native shader has).
	enum AlphaResult
	{
		R_UNKNOWN,
		R_ALL_PASS,
		R_ALL_FAIL
	};
	AlphaResult AlphaRange(u32 atst, int aref, int amin, int amax)
	{
		switch (atst)
		{
			case ATST_NEVER:
				return R_ALL_FAIL;
			case ATST_ALWAYS:
				return R_ALL_PASS;
			case ATST_GEQUAL:
				return amin >= aref ? R_ALL_PASS : (amax < aref ? R_ALL_FAIL : R_UNKNOWN);
			case ATST_GREATER:
				return amin > aref ? R_ALL_PASS : (amax <= aref ? R_ALL_FAIL : R_UNKNOWN);
			default:
				return R_UNKNOWN;
		}
	}

	GSHWDrawConfig::AlphaTestMode ToConf(AlphaMode m)
	{
		switch (m)
		{
			case A_KEEP: return GSHWDrawConfig::AlphaTestMode::KEEP;
			case A_SIMPLE_FB_ONLY: return GSHWDrawConfig::AlphaTestMode::SIMPLE_FB_ONLY;
			case A_PASS_THEN_FAIL: return GSHWDrawConfig::AlphaTestMode::PASS_THEN_FAIL;
			default: return GSHWDrawConfig::AlphaTestMode::NONE;
		}
	}

	// GSRendererHW::Draw up to its "no color nor depth output" skip: the depth / frame masks after GSState::TryAlphaTest
	// (first try, the vertex / palette range), then no_rt && no_ds (with no RT, no_ds is zm).
	bool NothingWritten(const GSDrawingContext& ctx, const GIFRegPRIM& prim, int amin, int amax)
	{
		const GIFRegTEST& test = ctx.TEST;
		u32 fm = ctx.FRAME.FBMSK;
		u32 zm = (ctx.ZBUF.ZMSK || !test.ZTE || (test.ATE && test.ATST == ATST_NEVER && test.AFAIL != AFAIL_ZB_ONLY)) ? 0xFFFFFFFFu : 0;
		const u32 fmsk = GSLocalMemory::m_psm[ctx.FRAME.PSM].fmsk;
		if (test.ATE && test.ATST != ATST_ALWAYS)
		{
			const u32 afail = test.GetAFAIL(ctx.FRAME.PSM);
			bool shortcut = false;
			switch (afail)
			{
				case AFAIL_FB_ONLY: shortcut = zm == 0xFFFFFFFFu; break;
				case AFAIL_ZB_ONLY: shortcut = (fm & fmsk) == fmsk; break;
				case AFAIL_RGB_ONLY: shortcut = zm == 0xFFFFFFFFu && (fm & fmsk & 0xFF000000u) == (fmsk & 0xFF000000u); break;
				default: break;
			}
			if (!shortcut)
			{
				const int aref = test.AREF;
				int r = 0; // 0 unknown, 1 all pass, 2 all fail
				switch (test.ATST)
				{
					case ATST_NEVER: r = 2; break;
					case ATST_LESS: r = amax < aref ? 1 : (amin >= aref ? 2 : 0); break;
					case ATST_LEQUAL: r = amax <= aref ? 1 : (amin > aref ? 2 : 0); break;
					case ATST_EQUAL: r = (amin == aref && amax == aref) ? 1 : ((amin > aref || amax < aref) ? 2 : 0); break;
					case ATST_GEQUAL: r = amin >= aref ? 1 : (amax < aref ? 2 : 0); break;
					case ATST_GREATER: r = amin > aref ? 1 : (amax <= aref ? 2 : 0); break;
					case ATST_NOTEQUAL: r = (amin == aref && amax == aref) ? 2 : ((amin > aref || amax < aref) ? 1 : 0); break;
					default: break;
				}
				// without AA1 the depth range is the same range
				const u32 fail = r == 2 ? 0xFFFFFFFFu : 0;
				switch (afail)
				{
					case AFAIL_KEEP: fm |= fail; zm |= fail; break;
					case AFAIL_FB_ONLY: zm |= fail; break;
					case AFAIL_ZB_ONLY: fm |= fail; break;
					case AFAIL_RGB_ONLY: fm |= fail & 0xFF000000u; zm |= fail; break;
					default: break;
				}
			}
		}
		if (!zm || test.DATE)
			return false;
		// GSRendererHW::IsRTWritten (the test that only writes Z is gone by now: TryAlphaTest settles ATST NEVER)
		const u32 written = ~fm & fmsk;
		const GIFRegALPHA& a = ctx.ALPHA;
		const bool rt_written = (written & 0xFF000000u) != 0 ||
								((written & 0x00FFFFFFu) != 0 &&
									(!prim.ABE || a.D != 1 ||
										(a.A != a.B && (a.C == 1 || (a.C == 2 && a.FIX != 0) || (a.C == 0 && amax != 0)))));
		return !rt_written;
	}

	pcsx2gs::native::DrawResult Declined(Decline why)
	{
		++s.declined[why];
		++s.declined_by[pcsx2gs::native::ClassOf(s.batch_programs)][why];
		// nothing to draw is no decline live: the draw's bookkeeping still applies (HW::Live)
		return why == D_NOTHING ? pcsx2gs::native::DrawResult::Nothing : pcsx2gs::native::DrawResult::Declined;
	}
}

void pcsx2gs::native::BatchBegin()
{
	s.rec.clear();
	s.rec_starts.clear();
	s.rec_fan.clear();
	s.kick_valid = false;
	s.has_prim = true;
	s.batch_programs = 0;
	s.open = true;
	s.hooks = 0;
	s.pending = false;
	const u32 frame = pcsx2gs::g_frame.load(std::memory_order_relaxed);
	if (frame != s.frame_last)
	{
		s.frame_last = frame;
		s.frame_draw = 0;
	}
	s.serial = (frame << 16) | (s.frame_draw++ & 0xFFFFu);
	// B: a live batch's running queue starts empty, as the GS's does at the batch's first record
	s.q_on = pcsx2gs::g_nativeLivePair;
	s.q_valid = true;
	s.q_inputs = false;
	s.q_head = s.q_tail = s.q_next = s.q_records = 0;
	s.q_idx.clear();
	Begin1e(); // build 1e: a new pair for the capture
}

void pcsx2gs::native::RecordBegin(const Pcsx2GsNativeDraw& draw)
{
	// the vertices may lie unaligned in the GS queue's op (step 6's speed round 2): copied as bytes
	s.cur.resize(draw.count);
	if (draw.count)
		std::memcpy(s.cur.data(), draw.vertices, sizeof(Pcsx2GsNativeVertex) * draw.count);
	// a strip or a fan (clip scenery's pieces): any other primitive is no record the queue can mirror
	s.cur_prim = draw.has_prim != 0 && StripOrFan(static_cast<u32>(draw.prim & 7u));
	s.cur_fan = s.cur_prim && (draw.prim & 7u) == GS_TRIANGLEFAN;
	s.cur_open = true;
	s.cur_tried = false;
	s.cur_kicked = false;
	s.program = draw.program;
}

void pcsx2gs::native::RecordEnd()
{
	if (!s.cur_open)
		return;
	s.cur_open = false;
	++s.records;
	if (!s.open)
		return;
	// B: a record not in this batch's queue (its packet parsed, or taken into the batch a flush inside it closed)
	if (s.q_on && (!s.cur_kicked || s.cur_kick_serial != s.serial))
	{
		if (!s.cur_tried)
			++s.take_refused[pcsx2gs::native::T_UNREACHED];
		s.q_valid = false;
	}
	s.rec_starts.push_back(static_cast<u32>(s.rec.size()));
	s.rec_fan.push_back(s.cur_fan ? 1u : 0u);
	s.rec.insert(s.rec.end(), s.cur.begin(), s.cur.end());
	s.kick_valid = false;
	s.has_prim = s.has_prim && s.cur_prim;
	s.batch_programs |= 1u << (s.program & 31u);
}

u8 pcsx2gs::native::BatchClass()
{
	return s.open ? ClassOf(s.batch_programs) : K_MIXED;
}

bool pcsx2gs::native::QueueOn()
{
	return s.open && s.q_on;
}

// B: the open record kicked into the batch's running queue at its packet, from where the GS's queue is (the record's
// PRIM restart, GSState::ApplyPRIM, then the handler's CheckFlushes), with the inputs the GS's VertexKick reads there.
u8 pcsx2gs::native::KickRecord(const QueueAt& at, QueueKicked& out)
{
	if (!s.open || !s.q_on || !s.cur_open)
		return T_QUEUE;
	const bool first_try = !s.cur_tried;
	s.cur_tried = true;
	u8 why = T_NONE;
	const u32 start = s.q_idx.empty() ? 0u : s.q_next; // the queue's own PRIM restart
	if (!first_try)
		why = T_AGAIN;
	else if (!s.cur_prim)
		why = T_NO_PRIM;
	else if (s.cur.empty() || s.cur.size() != at.count)
		why = T_COUNT;
	else if (at.gs_state)
		why = T_GS_STATE;
	else if (at.prim != (s.cur_fan ? GS_TRIANGLEFAN : GS_TRIANGLESTRIP))
		why = T_STATE; // the GS kicks another primitive than the record's packet set
	else if (!s.q_valid || s.q_records != s.rec_starts.size())
		why = T_QUEUE;
	else if (at.idx != s.q_idx.size() || at.next != start || at.head != start || at.tail != start)
		why = T_STATE;
	else if (s.q_inputs && (s.q_nativeres != at.nativeres || !s.q_xyof.eq(at.xyof) || !s.q_cull.eq(at.cull)))
		why = T_INPUTS;
	if (why != T_NONE)
	{
		s.q_valid = false;
		++s.take_refused[why];
		return why;
	}
	if (!s.q_inputs)
	{
		s.q_inputs = true;
		s.q_nativeres = at.nativeres;
		s.q_xyof = at.xyof;
		s.q_cull = at.cull;
	}
	const u32 n = static_cast<u32>(s.cur.size());
	if (s.q_buf.size() < start + n + 3)
		s.q_buf.resize(std::max<size_t>(start + n + 3, s.q_buf.size() * 3 / 2));
	StripQueue q;
	q.head = q.tail = q.next = start;
	const u32 idx0 = static_cast<u32>(s.q_idx.size());
	// at most one triangle a vertex: the indices go through a pointer, the storage trimmed after
	s.q_idx.resize(idx0 + 3u * n);
	u16* ip = s.q_idx.data() + idx0;
	const s32 xo = at.xyof.x, yo = at.xyof.y;
	if (s.cur_fan)
		at.nativeres ? KickRun<true, true>(q, s.q_buf.data(), ip, s.cur.data(), n, xo, yo, at.uv, at.cull)
					 : KickRun<true, false>(q, s.q_buf.data(), ip, s.cur.data(), n, xo, yo, at.uv, at.cull);
	else
		at.nativeres ? KickRun<false, true>(q, s.q_buf.data(), ip, s.cur.data(), n, xo, yo, at.uv, at.cull)
					 : KickRun<false, false>(q, s.q_buf.data(), ip, s.cur.data(), n, xo, yo, at.uv, at.cull);
	s.q_idx.resize(static_cast<size_t>(ip - s.q_idx.data()));
	GSVertex v = ToGSVertex(s.cur[n - 1]);
	v.UV = at.uv; // the handler carries m_v.UV into every vertex
	s.q_head = q.head;
	s.q_tail = q.tail;
	s.q_next = q.next;
	++s.q_records;
	s.cur_kicked = true;
	s.cur_kick_serial = s.serial;
	s.kick_valid = false;
	++s.take_records;
	s.take_vertices += n;
	++s.take_records_by[ClassOf(1u << (s.program & 31u))];
	s.take_vertices_by[ClassOf(1u << (s.program & 31u))] += n;
	out.buf = s.q_buf.data();
	out.idx = s.q_idx.data();
	out.start = start;
	out.head = q.head;
	out.tail = q.tail;
	out.next = q.next;
	out.idx0 = idx0;
	out.idx1 = static_cast<u32>(s.q_idx.size());
	out.grow_tail = q.grow;
	out.last = v; // the handler's m_v: the last vertex as decoded, before any copy-down moved it
	out.last_q = s.cur[n - 1].q;
	out.rec = s.cur.data();
	out.count = n;
	out.fan = s.cur_fan;
	return T_NONE;
}

const GSVertex* pcsx2gs::native::QueueVertices()
{
	if (s.q_detached_on)
		return s.q_detached.data();
	return s.open && s.q_on ? s.q_buf.data() : nullptr;
}

const u16* pcsx2gs::native::QueueIndices(u32& count)
{
	count = !s.q_detached_on && s.open && s.q_on ? static_cast<u32>(s.q_idx.size()) : 0u;
	return count ? s.q_idx.data() : nullptr;
}

void pcsx2gs::native::QueueDetach()
{
	s.q_buf.swap(s.q_detached);
	s.q_detached_on = true;
}

bool pcsx2gs::native::QueueDetached()
{
	return s.q_detached_on;
}

void pcsx2gs::native::QueueDetachedDrop()
{
	s.q_detached_on = false;
}

const Pcsx2GsNativeVertex* pcsx2gs::native::RecordVertices(u32& count)
{
	count = s.cur_open ? static_cast<u32>(s.cur.size()) : 0u;
	return s.cur_open ? s.cur.data() : nullptr;
}

u32 pcsx2gs::native::BatchRecords()
{
	return s.open ? static_cast<u32>(s.rec_starts.size()) : 0u;
}

bool pcsx2gs::native::Vertices(const GSDrawingContext& ctx, const GSVector4i& xyof, bool nativeres, std::vector<GSVertex>& buf,
	std::vector<u16>& idx)
{
	if (!s.open || s.rec.empty())
		return false;
	const Kicked& k = KickCached(ctx, xyof, nativeres);
	buf.assign(k.buf.begin(), k.buf.end()); // [0, next): what the GS's trace reads (KamiteTraceVertices)
	idx.assign(k.idx.begin(), k.idx.end());
	return true;
}

namespace
{
	// GSDeviceVK's GetLoadOpForTexture (GSDeviceVK.cpp, file-local there): a pending clear is the pass's clear.
	VkAttachmentLoadOp LoadOp(GSTextureVK* tex)
	{
		switch (tex->GetState())
		{
			case GSTexture::State::Cleared: tex->SetState(GSTexture::State::Dirty); return VK_ATTACHMENT_LOAD_OP_CLEAR;
			case GSTexture::State::Invalidated: tex->SetState(GSTexture::State::Dirty); return VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			default: return VK_ATTACHMENT_LOAD_OP_LOAD;
		}
	}

	// Live (the live grill's Q7): the native draw into the real targets through the GS's own target binding; a render
	// pass already open on them goes on (OMSetRenderTargets ends it when they change and applies a clear still
	// pending inside it), else one is begun with the targets' load ops. The pass stays open for the GS's next draw.
	void SubmitLive(GSDeviceVK* dev, const pcsx2gs::native::GsDraw& gs, const std::vector<GSVertex>& verts,
		const std::vector<u16>& idx, const VkPipeline* pipes, const VkPipeline* pipes_d, u32 npass, u32 max_depth, float depth_scale,
		const GSVector4i& read)
	{
		GSTextureVK* rt = static_cast<GSTextureVK*>(gs.rt);
		GSTextureVK* const under = rt && !read.rempty() ? static_cast<GSTextureVK*>(s.under) : nullptr;
		const double cur_gs_draws = g_perfmon.GetCounter(GSPerfMon::DrawCalls);
		if (under)
		{
			const bool same_size = (under->GetSize() == rt->GetSize()) && (under->GetFormat() == rt->GetFormat());
			bool hit_dirty = false;
			if (s.under_cache.valid && s.under_cache.rt == rt && same_size &&
				s.under_cache.gs_draws == cur_gs_draws && dev->InRenderPass() &&
				KamiteNativeVK::CurrentRT(dev) == rt &&
				s.under_cache.covered.rintersect(read).eq(read))
			{
				for (const GSVector4i& dr : s.under_cache.dirty)
				{
					if (!dr.rintersect(read).rempty())
					{
						hit_dirty = true;
						break;
					}
				}
			}
			else
			{
				hit_dirty = true;
			}
			if (hit_dirty)
			{
				const bool copy_full = same_size && (s.under_cache.gs_draws == cur_gs_draws) && s.under_cache.valid && s.under_cache.rt == rt;
				const GSVector4i copy_rect = copy_full ? GSVector4i(0, 0, rt->GetWidth(), rt->GetHeight()) : read;
				dev->EndRenderPass();
				rt->CommitClear();
				dev->CopyRect(rt, under, copy_rect, copy_rect.left, copy_rect.top);
				under->TransitionToLayout(GSTextureVK::Layout::ShaderReadOnly);
				s.under_cache.rt = rt;
				s.under_cache.gs_draws = cur_gs_draws;
				s.under_cache.covered = copy_rect;
				s.under_cache.dirty.clear();
				s.under_cache.valid = true;
				s.last_live_state_valid = false;
			}
			if (s.under_cache.dirty.size() < 64u)
				s.under_cache.dirty.push_back(read);
			else
				s.under_cache.valid = false;
		}
		else if (rt && s.under_cache.valid && s.under_cache.rt == rt)
		{
			s.under_cache.valid = false;
		}
		GSTextureVK* const ds = static_cast<GSTextureVK*>(gs.ds);
		GSTextureVK* const null_tex = KamiteNativeVK::NullTexture(dev);
		GSTextureVK* const tex = gs.tex ? static_cast<GSTextureVK*>(gs.tex) : null_tex;
		const GSDrawingContext& ctx = *gs.ctx;
		const GSDrawingEnvironment& env = *gs.env;
		// the source is sampled: its clear and layout settle outside a render pass (GSDeviceVK::PSSetShaderResource)
		tex->CommitClear();
		if (tex != null_tex && tex->GetLayout() != GSTextureVK::Layout::ShaderReadOnly)
		{
			dev->EndRenderPass();
			tex->TransitionToLayout(GSTextureVK::Layout::ShaderReadOnly);
		}
		// no colour target (the depth-only draw): GSDeviceVK::RenderHW's render pass restart check, as the GS's own draw
		// would take it: an open pass on this depth target keeps its colour target bound (colour mask 0) when it is not
		// the texture and has the depth target's size; else a depth-only pass
		const GSVector2i rtsize = rt ? rt->GetSize() : ds->GetSize();
		if (!rt)
		{
			GSTextureVK* const cur = KamiteNativeVK::CurrentRT(dev);
			if (dev->InRenderPass() && KamiteNativeVK::CurrentDS(dev) == ds && cur &&
				cur->GetFormat() == GSTexture::Format::Color && cur != tex && cur->GetSize() == ds->GetSize())
			{
				rt = cur;
				++s.no_rt_kept_pass;
			}
			else
			{
				pipes = pipes_d;
				++s.no_rt_depth_pass;
			}
		}
		dev->OMSetRenderTargets(rt, ds, gs.scissor);
		if (!dev->InRenderPass())
		{
			const VkAttachmentLoadOp rt_op = rt ? LoadOp(rt) : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			const VkAttachmentLoadOp ds_op = LoadOp(ds);
			const VkRenderPass rp = dev->GetTFXRenderPass(rt != nullptr, true, false, false, false, false, rt_op, ds_op);
			const GSVector4i area = GSVector4i::loadh(rtsize);
			if (rt_op == VK_ATTACHMENT_LOAD_OP_CLEAR || ds_op == VK_ATTACHMENT_LOAD_OP_CLEAR)
			{
				alignas(16) VkClearValue cvs[2];
				u32 n = 0;
				if (rt)
					GSVector4::store<true>(&cvs[n++].color, rt->GetClearForFormat());
				cvs[n++].depthStencil = {ds->GetClearDepth(), 0};
				dev->BeginClearRenderPass(rp, area, cvs, n);
			}
			else
				dev->BeginRenderPass(rp, area);
		}
		// Upload vertex/index stream buffers before allocating from the frame descriptor pool,
		// because wrapping either stream buffer submits the command buffer and advances m_current_frame.
		dev->IASetVertexBuffer(verts.data(), sizeof(GSVertex), verts.size());
		dev->IASetIndexBuffer(idx.data(), idx.size());
		const VkCommandBuffer cmd = dev->GetCurrentCommandBuffer();
		const u64 cur_frame = dev->GetCurrentFenceCounter();
		GSTextureVK* const under_bind = under ? under : null_tex;
		const VkImageView tex_view = tex->GetView();
		const VkSampler tex_samp = KamiteNativeVK::Sampler(dev, gs.sampler);
		const VkImageView under_view = under_bind->GetView();
		VkDescriptorSet frame_ds = VK_NULL_HANDLE;
		bool ds_cache_hit = false;
		size_t ds_slot = 0u;
		if (!s.push_desc)
		{
			if (s.ds_cache_frame != cur_frame || s.ds_cache_cmd != cmd)
			{
				s.ds_cache.fill({});
				s.ds_cache_frame = cur_frame;
				s.ds_cache_cmd = cmd;
			}
			const uintptr_t h = (reinterpret_cast<uintptr_t>(tex_view) * 11400714819323198485ull) ^
			                    (reinterpret_cast<uintptr_t>(tex_samp) * 14029467366897019727ull) ^
			                    (reinterpret_cast<uintptr_t>(under_view) * 1609587929392839161ull);
			ds_slot = (h >> 4) & (State::kDsCacheSize - 1u);
			const State::DsCacheEntry& e = s.ds_cache[ds_slot];
			if (e.set != VK_NULL_HANDLE && e.tex == tex_view && e.samp == tex_samp && e.under == under_view)
			{
				frame_ds = e.set;
				ds_cache_hit = true;
			}
			else
			{
				frame_ds = dev->AllocateDescriptorSetFromFramePool(s.dsl);
				if (frame_ds == VK_NULL_HANDLE)
				{
					dev->ExecuteCommandBufferAndRestartRenderPass(false, "NativeRender SubmitLive out of descriptors");
					s.ds_cache.fill({});
					s.ds_cache_cmd = dev->GetCurrentCommandBuffer();
					s.ds_cache_frame = dev->GetCurrentFenceCounter();
					s.last_live_state_valid = false;
					frame_ds = dev->AllocateDescriptorSetFromFramePool(s.dsl);
					if (frame_ds == VK_NULL_HANDLE)
						return;
				}
			}
		}
		const VkCommandBuffer active_cmd = dev->GetCurrentCommandBuffer();
		const VkViewport vp = {0.0f, 0.0f, static_cast<float>(rtsize.x), static_cast<float>(rtsize.y), 0.0f, 1.0f};
		const VkRect2D sc = {{gs.scissor.left, gs.scissor.top},
			{static_cast<u32>(gs.scissor.width()), static_cast<u32>(gs.scissor.height())}};
		const bool can_skip_dyn = s.last_live_state_valid && s.last_live_cmd == active_cmd &&
		                          s.last_live_gs_draws == cur_gs_draws;
		if (!can_skip_dyn || std::memcmp(&s.last_live_vp, &vp, sizeof(vp)) != 0)
			vkCmdSetViewport(active_cmd, 0, 1, &vp);
		if (!can_skip_dyn || std::memcmp(&s.last_live_sc, &sc, sizeof(sc)) != 0)
			vkCmdSetScissor(active_cmd, 0, 1, &sc);
		if (!can_skip_dyn)
		{
			const float constants[4] = {0.0f, 0.0f, 0.0f, 128.0f / 255.0f};
			vkCmdSetBlendConstants(active_cmd, constants);
			vkCmdBindIndexBuffer(active_cmd, KamiteNativeVK::IndexBuffer(dev), 0, VK_INDEX_TYPE_UINT16);
		}
		s.last_live_cmd = active_cmd;
		s.last_live_gs_draws = cur_gs_draws;
		s.last_live_vp = vp;
		s.last_live_sc = sc;
		s.last_live_state_valid = true;
		if (s.push_desc)
		{
			Vulkan::DescriptorSetUpdateBuilder dsub;
			dsub.AddCombinedImageSamplerDescriptorWrite(VK_NULL_HANDLE, 0, tex_view, tex_samp, tex->GetVkLayout());
			if (under)
				dsub.AddCombinedImageSamplerDescriptorWrite(VK_NULL_HANDLE, 1, under_view, dev->GetPointSampler(), under_bind->GetVkLayout());
			dsub.PushUpdate(active_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s.layout, 0);
		}
		else
		{
			if (!ds_cache_hit)
			{
				Vulkan::DescriptorSetUpdateBuilder dsub;
				dsub.AddCombinedImageSamplerDescriptorWrite(frame_ds, 0, tex_view, tex_samp, tex->GetVkLayout());
				dsub.AddCombinedImageSamplerDescriptorWrite(frame_ds, 1, under_view, dev->GetPointSampler(), under_bind->GetVkLayout());
				dsub.Update(dev->GetDevice());
				s.ds_cache[ds_slot] = {tex_view, tex_samp, under_view, frame_ds};
			}
			vkCmdBindDescriptorSets(active_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s.layout, 0, 1, &frame_ds, 0, nullptr);
		}
		NativePC pc = {};
		pc.vertex_scale[0] = gs.vertex_scale.x;
		pc.vertex_scale[1] = gs.vertex_scale.y;
		pc.vertex_offset[0] = gs.vertex_offset.x;
		pc.vertex_offset[1] = gs.vertex_offset.y;
		pc.st_scale[0] = gs.st_scale.x;
		pc.st_scale[1] = gs.st_scale.y;
		pc.max_depth = max_depth;
		pc.depth_scale = depth_scale;
		pc.fog_aref[0] = static_cast<float>(env.FOGCOL.FCR);
		pc.fog_aref[1] = static_cast<float>(env.FOGCOL.FCG);
		pc.fog_aref[2] = static_cast<float>(env.FOGCOL.FCB);
		constexpr float small_val = 0x100p-23f; // GSRendererHW::GetAlphaTestConfigPS (as the shadow's)
		pc.fog_aref[3] = ctx.TEST.ATST == ATST_GREATER ? static_cast<float>(ctx.TEST.AREF) - small_val + 1.0f :
														  static_cast<float>(ctx.TEST.AREF) - small_val;
		pc.max_depth_ps = static_cast<float>(0xFFFFu) * 0x1p-32f;
		vkCmdPushConstants(cmd, s.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
		if (pcsx2gs::g_pixelProbeFrame >= 0) // the swap's step 3 (dev): the inputs, written by PixelProbe if the pixel changes
		{
			pcsx2gs::g_probeDraw.assign(reinterpret_cast<const u8*>(&pc), reinterpret_cast<const u8*>(&pc) + sizeof(pc));
			const u32 counts[4] = {static_cast<u32>(verts.size()), static_cast<u32>(idx.size()), gs.sampler.key,
				static_cast<u32>(tex->GetWidth() | (tex->GetHeight() << 16))};
			pcsx2gs::g_probeDraw.insert(pcsx2gs::g_probeDraw.end(), reinterpret_cast<const u8*>(counts), reinterpret_cast<const u8*>(counts + 4));
			pcsx2gs::g_probeDraw.insert(pcsx2gs::g_probeDraw.end(), reinterpret_cast<const u8*>(verts.data()),
				reinterpret_cast<const u8*>(verts.data() + verts.size()));
			pcsx2gs::g_probeDraw.insert(pcsx2gs::g_probeDraw.end(), reinterpret_cast<const u8*>(idx.data()),
				reinterpret_cast<const u8*>(idx.data() + idx.size()));
		}
		for (u32 i = 0; i < npass; i++)
		{
			vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[i]);
			vkCmdDrawIndexed(cmd, static_cast<u32>(idx.size()), 1, KamiteNativeVK::IndexStart(dev),
				static_cast<s32>(KamiteNativeVK::VertexStart(dev)), 0);
		}
		const u64 fence = dev->GetCurrentFenceCounter();
		tex->SetUseFenceCounter(fence);
		if (under)
			under->SetUseFenceCounter(fence);
		ds->SetUseFenceCounter(fence);
		ds->SetState(GSTexture::State::Dirty);
		if (rt && gs.rt)
		{
			rt->SetUseFenceCounter(fence);
			rt->SetState(GSTexture::State::Dirty);
		}
		KamiteNativeVK::InvalidateBindings(dev);
	}
}

pcsx2gs::native::DrawResult pcsx2gs::native::Draw(const GsDraw& gs)
{
	if (!s.open)
		return DrawResult::Declined;
	if (!gs.live && ++s.hooks > 1)
		return Declined(D_SPLIT);
	if (g_gs_device->GetRenderAPI() != RenderAPI::Vulkan)
		return Declined(D_NOT_VULKAN);
	GSDeviceVK* const dev = GSDeviceVK::GetInstance();
	if (!EnsureDevice(dev))
		return Declined(D_PIPELINE);

	// ---- what the native shader covers (census 1 and 2; anything else stays the GS's, counted) ----
	const GSDrawingContext& ctx = *gs.ctx;
	const GSDrawingEnvironment& env = *gs.env;
	const GIFRegPRIM& prim = gs.prim;
	if (!s.has_prim)
		return Declined(D_NO_PRIM);
	// no colour target: the depth-only draw (live; the derivation mirrors Draw's no_rt path)
	const bool no_rt = gs.live && gs.no_rt && !gs.rt;
	// no texture (live: Draw's m_process_texture false): nothing bound but the placeholder
	const bool no_tex = gs.live && gs.no_texture && !gs.tex;
	if ((!gs.rt && !no_rt) || !gs.ds || (!gs.tex && !no_tex) || (gs.rt && gs.rt->GetFormat() != GSTexture::Format::Color) ||
		gs.ds->GetFormat() != GSTexture::Format::DepthStencil ||
		// a BC replacement texture samples as a colour one (K, Dec 13: BC packs drawn here as RGBA8 packs are, not by the GS)
		(gs.tex && gs.tex->GetFormat() != GSTexture::Format::Color && !gs.tex->IsCompressedFormat()))
	{
		// split by site (the 456 of d5fc8b2's run); and whether the draw has the alpha-only signature (0101 with the
		// draw's alpha max 0: Cd unchanged), the decline run 1 named
		if (prim.ABE && ctx.ALPHA.A == 0 && ctx.ALPHA.B == 1 && ctx.ALPHA.C == 0 && ctx.ALPHA.D == 1 && gs.alpha_max == 0)
			++s.targets_alpha_only;
		return Declined(!gs.rt ? D_TARGET_RT : !gs.ds ? D_TARGET_DS : !gs.tex ? D_TARGET_TEX : D_TARGET_FORMAT);
	}
	if (!gs.tex_path_plain)
		return Declined(D_TEXTURE_PATH);
	if (!StripOrFan(prim.PRIM) || (prim.TME ? prim.FST : !no_tex) || prim.AA1)
		return Declined(D_PRIM);
	if (env.PABE.PABE || env.DTHE.DTHE || !env.COLCLAMP.CLAMP || ctx.FBA.FBA)
		return Declined(D_ENV);
	// unmasked, or the stored alpha kept (the effects rung's particles)
	const bool keep_alpha = !no_rt && ctx.FRAME.FBMSK == 0xFF000000u;
	if (!no_rt && (ctx.FRAME.PSM != PSMCT32 || (ctx.FRAME.FBMSK != 0 && !keep_alpha)))
		return Declined(D_FRAME);
	if (GSLocalMemory::m_psm[ctx.ZBUF.PSM].fmt != 2 || !ctx.TEST.ZTE || ctx.TEST.ZTST == ZTST_NEVER)
		return Declined(D_DEPTH);
	// MODULATE (the GS's DECAL for an all-0x80 vertex colour is the same arithmetic) or HIGHLIGHT2 (character +
	// specular: the vertex alpha added to the colour), the texture's alpha (TCC 1)
	if (!no_tex && ((ctx.TEX0.TFX != TFX_MODULATE && ctx.TEX0.TFX != TFX_HIGHLIGHT2) || !ctx.TEX0.TCC))
		return Declined(D_TFX);
	// As above 1.0: the additive blend (the shader's trunc(Cs As), then ONE / ONE: the GS's own accumulation path whatever As; the
	// shadow: with the alpha kept) and the blends by `under` or subtracting
	const bool over = gs.alpha_max > 128 && gs.live && !no_rt && prim.ABE && ctx.ALPHA.A == 0 && ctx.ALPHA.B == 1 && ctx.ALPHA.C == 0 && ctx.ALPHA.D == 1; // B_OVER
	if (gs.alpha_max > 128 && !over && !(gs.live && ctx.ALPHA.A != 0 && ctx.ALPHA.B == 0) && !((keep_alpha || gs.live) && prim.ABE && ctx.ALPHA.A == 0 && ctx.ALPHA.B == 2 && ctx.ALPHA.C == 0 && ctx.ALPHA.D == 1))
		return Declined(D_ALPHA_OVER);

	Blend blend = B_NONE;
	if (prim.ABE && !no_rt) // no colour target: no blending (GSRendererHW::DrawPrims)
	{
		const GIFRegALPHA& a = ctx.ALPHA;
		if (a.A == 0 && a.B == 1 && a.C == 0 && a.D == 1)
		{
			if (gs.alpha_max == 0 && !gs.live)
				return Declined(D_ALPHA_ONLY); // Cd unchanged: the GS writes alpha only (live: B_MIX leaves Cd as it is too)
			blend = over ? B_OVER : (gs.alpha_min == 128 && gs.alpha_max == 128) ? B_NONE : B_MIX;
		}
		else if (a.A == 0 && a.B == 2 && a.C == 0 && a.D == 1)
			blend = B_ADD;
		else if (a.A == 1 && a.B == 2 && a.C == 0 && a.D == 1)
			blend = B_MUL;
		else if (a.A == 2 && a.B == 1 && a.C == 0 && a.D == 1)
			blend = B_DARK;
		else if (a.A == 1 && a.B == 0 && a.C == 0 && a.D == 1)
		{
			if (!gs.live)
				return Declined(D_BLEND_1001);
			blend = B_BACK;
		}
		else if (gs.live && a.A == 2 && a.B == 0 && a.C == 0 && a.D == 1)
			blend = B_SUB;
		else
			return Declined(D_BLEND_OTHER);
	}
	// With framebuffer fetch (Mali-G615/G52), target-reading draws (B_OVER/B_BACK) run inside the GS's open
	// tile-memory pass with zero target copy or render-pass break, avoiding heavy pass thrashing on UI/water/card screens.
	if (gs.live && (blend == B_OVER || blend == B_BACK) && s.dev && s.dev->Features().framebuffer_fetch)
		return Declined(D_BLEND_OTHER);

	// ---- the GS's alpha test simplifications (GSRendererHW::Draw: TryAlphaTest, EmulateAlphaTest) ----
	const GIFRegTEST& test = ctx.TEST;
	const u32 afail = test.GetAFAIL(ctx.FRAME.PSM);
	if (test.ATE && test.ATST != ATST_ALWAYS && test.ATST != ATST_NEVER && test.ATST != ATST_GEQUAL && test.ATST != ATST_GREATER)
		return Declined(D_ALPHA_TEST);
	if (test.ATE && afail != AFAIL_KEEP && afail != AFAIL_FB_ONLY && !no_rt)
		return Declined(D_ALPHA_TEST);
	bool zm = ctx.ZBUF.ZMSK || !test.ZTE || (test.ATE && test.ATST == ATST_NEVER && test.AFAIL != AFAIL_ZB_ONLY);
	bool fm_all = false;
	bool ate = test.ATE != 0;
	if (ate)
	{
		bool known = test.ATST == ATST_ALWAYS;
		if (!known && afail == AFAIL_FB_ONLY && zm)
			known = true;
		if (!known)
		{
			// GSRendererHW::Draw: TryAlphaTest on the vertex / palette range, then again on the source's range when the
			// first could not tell and the source knows its alpha
			AlphaResult r = AlphaRange(test.ATST, test.AREF, gs.ate_alpha_min, gs.ate_alpha_max);
			if (r == R_UNKNOWN && gs.ate2_valid)
				r = AlphaRange(test.ATST, test.AREF, gs.ate2_alpha_min, gs.ate2_alpha_max);
			if (r == R_ALL_FAIL)
			{
				zm = true;
				if (afail == AFAIL_KEEP)
					fm_all = true;
			}
			known = r != R_UNKNOWN;
		}
		ate = !known;
	}
	if (fm_all && zm)
		return Declined(D_NOTHING);
	if (fm_all)
		return Declined(D_ALPHA_TEST); // depth only: not a path the native shader has
	const bool depth_write = !(ate && test.ATST == ATST_NEVER && test.AFAIL != AFAIL_ZB_ONLY) && !zm && test.ZTE;
	const bool depth_read = test.ZTE && (test.ZTST == ZTST_GEQUAL || test.ZTST == ZTST_GREATER);

	// ---- the vertices: the GS's queue, culling and vertex buffer for this batch ----
	const Kicked& k = KickCached(ctx, gs.xyof, gs.nativeres);
	u16 differ = 0;
	const auto check = [&differ](Check c) {
		++s.checks[c];
		differ |= static_cast<u16>(1u << c);
	};
	if (gs.conf && (k.next != gs.gs_verts || k.idx.size() != gs.gs_indices))
		check(C_KEPT);
	if (k.idx.empty())
		return Declined(D_NOTHING);

	// the draw's vertex trace (GSVertexTrace::Update at FlushPrim: min / max over the indexed vertices, then, with a
	// depth test on, CorrectDepthTrace over the whole buffer)
	bool eq_z = true, eq_rgba = true;
	float qmin = FLT_MAX, qmax = -FLT_MAX;
	u32 zmax = 0;
	{
		const GSVertex& f = k.buf[k.idx[0]];
		for (const u16 i : k.idx)
		{
			const GSVertex& v = k.buf[i];
			eq_z &= v.XYZ.Z == f.XYZ.Z;
			eq_rgba &= v.RGBAQ.U32[0] == f.RGBAQ.U32[0];
			qmin = std::min(qmin, v.RGBAQ.Q);
			qmax = std::max(qmax, v.RGBAQ.Q);
			zmax = std::max(zmax, v.XYZ.Z);
		}
		if (eq_z && ctx.TEST.ZTE && ctx.TEST.ZTST > ZTST_ALWAYS)
			eq_z = k.z_bits_const;
	}
	// flat shading: a triangle's colour is one vertex's; the same on all three (the effects' merged particles, each with
	// its own colour) whichever vertex the GPU takes
	if (!prim.IIP && !eq_rgba)
		for (size_t i = 0; i + 2 < k.idx.size(); i += 3)
		{
			const u32 c = k.buf[k.idx[i]].RGBAQ.U32[0];
			if (k.buf[k.idx[i + 1]].RGBAQ.U32[0] != c || k.buf[k.idx[i + 2]].RGBAQ.U32[0] != c)
				return Declined(D_FLAT);
		}

	// the draw's vertices (kept storage) and GSState::FlushPrim's texel rounding of flat-depth STQ draws on them (the
	// indices only point below next)
	std::vector<GSVertex>& verts = s.work_verts;
	std::vector<u16>& idx = s.work_idx;
	verts.assign(k.buf.begin(), k.buf.begin() + k.next);
	idx.assign(k.idx.begin(), k.idx.end());
	if (eq_z)
	{
		std::vector<u8>& done = s.work_done;
		done.assign(verts.size(), 0);
		const auto mask = [](int exp, int max_exp) { return (1u << std::min(9 + (max_exp - exp), 23)) - 1; };
		for (size_t n = idx.size(); n-- > 0;)
		{
			GSVertex& v = verts[idx[n]];
			if (done[idx[n]])
				continue;
			done[idx[n]] = 1;
			u32 S, T, Q;
			std::memcpy(&S, &v.ST.S, 4);
			std::memcpy(&T, &v.ST.T, 4);
			std::memcpy(&Q, &v.RGBAQ.Q, 4);
			const int expS = (S >> 23) & 0xff, expT = (T >> 23) & 0xff, expQ = (Q >> 23) & 0xff;
			S &= ~mask(expS, std::max(expS, expQ));
			T &= ~mask(expT, std::max(expT, expQ));
			Q &= ~0xffu;
			std::memcpy(&v.ST.S, &S, 4);
			std::memcpy(&v.ST.T, &T, 4);
			std::memcpy(&v.RGBAQ.Q, &Q, 4);
		}
	}

	// the alpha test's mode
	AlphaMode mode = A_NONE;
	if (ate)
	{
		u32 atst = test.ATST;
		u32 af = afail;
		if (no_rt)
		{
			// GSRendererHW::EmulateAlphaTest's simplifications with the colour mask 0 (DrawPrims never set it: no colour
			// target): RGB_ONLY is FB_ONLY; without a depth write the test is NEVER; failing writes nothing but in
			// ZB_ONLY (ALWAYS) or without a depth write in FB_ONLY (ALWAYS); FB_ONLY with a depth write discards (KEEP)
			if (af == AFAIL_RGB_ONLY)
				af = AFAIL_FB_ONLY;
			if (!depth_write)
				atst = ATST_NEVER;
			if ((af == AFAIL_FB_ONLY && !depth_write) || af == AFAIL_ZB_ONLY)
				atst = ATST_ALWAYS;
			if (af == AFAIL_FB_ONLY)
				af = AFAIL_KEEP;
		}
		if (af == AFAIL_FB_ONLY && !depth_write)
			atst = ATST_ALWAYS;
		if (atst == ATST_ALWAYS)
			mode = A_NONE;
		else if (atst == ATST_NEVER)
			return Declined(D_ALPHA_TEST);
		else if (af == AFAIL_KEEP)
			mode = A_KEEP;
		else
		{
			const bool independent_z = (test.ZTST == ZTST_GEQUAL && eq_z) || test.ZTST == ZTST_ALWAYS || !depth_write ||
									   NoOverlap(k);
			mode = independent_z ? A_SIMPLE_FB_ONLY : A_PASS_THEN_FAIL;
		}
	}
	if (gs.conf && ToConf(mode) != gs.conf->alpha_test)
		check(C_ALPHA_TEST);
	if (gs.conf && static_cast<bool>(gs.conf->blend.enable) != (blend != B_NONE))
		check(C_BLEND);

	// depth (GSRendererHW's depth clamp and floor)
	const bool flat_z = eq_z;
	const bool large_z = zmax > 0xFFFFu;
	u32 max_depth = 0xFFFFFFFFu;
	bool zclamp = false;
	bool zfloor = !flat_z && (depth_write || (depth_read && test.ZTST == ZTST_GREATER));
	if (depth_write && large_z)
	{
		if (flat_z)
			max_depth = 0xFFFFu;
		else
			zclamp = true;
	}
	float depth_scale = 1.0f;

	// Precise Depth: the GS's helper, reading the frame's lines its own draw learned
	u8 outcome = KM_DEPTH_OFF;
	bool pd_committed = false;
	if (pcsx2gs::g_preciseDepth.load(std::memory_order_relaxed))
	{
		PreciseDepthInput in;
		in.applies = depth_read && k.next >= 3;
		in.verts = verts.data();
		in.nverts = k.next;
		in.has_indices = true;
		in.nindices = static_cast<u32>(idx.size());
		in.max_vertex_count = gs.max_vertex_count;
		in.tie = !depth_write && test.ZTST == ZTST_GEQUAL;
		in.persp = true;
		in.pass_then_fail = mode == A_PASS_THEN_FAIL;
		in.max_depth = max_depth;
		// live, the native draw learns itself (the GS never sees it): its plan commits (no decline after it but a pipeline
		// the device can't build, which puts the state back); the shadow doesn't
		in.commit = gs.live;
		in.order_first = gs.gs_order_first;
		// the live grill's learning check (live, the native draw commits itself): its commit, tried on the state the GS's
		// Draw started from (saved at its entry), must leave Precise Depth's state as the GS's own commit left it
		if (const std::vector<u8>& before = PreciseDepthBefore(); gs.conf && !before.empty())
		{
			std::vector<u8> gs_after, native_after;
			PreciseDepthStateSave(gs_after);
			PreciseDepthStateLoad(before);
			PreciseDepthInput tried = in;
			tried.commit = true;
			(void)PlanPreciseDepth(tried);
			PreciseDepthStateSave(native_after);
			PreciseDepthStateLoad(gs_after);
			if (!PreciseDepthStateEqual(gs_after, native_after))
				check(C_LEARN);
		}
		if (in.commit)
		{
			PreciseDepthStateSave(s.pd_saved);
			pd_committed = true;
		}
		const PreciseDepthPlan plan = PlanPreciseDepth(in);
		outcome = plan.outcome;
		if (plan.kind == PreciseDepthPlan::LineTies)
		{
			std::vector<GSVertex>& out = s.pd_verts;
			std::vector<u16>& out_idx = s.pd_idx;
			out.resize(idx.size());
			out_idx.resize(idx.size());
			ApplyPreciseDepthPlan(plan, verts.data(), k.next, idx.data(), static_cast<u32>(idx.size()), out.data(), out_idx.data());
			verts.swap(out);
			idx.swap(out_idx);
		}
		else
			ApplyPreciseDepthPlan(plan, verts.data(), k.next, idx.data(), static_cast<u32>(idx.size()), nullptr, nullptr);
		if (plan.kind != PreciseDepthPlan::None && plan.kind != PreciseDepthPlan::StepUp)
		{
			depth_scale = 1.0f / 256.0f;
			if (max_depth != 0xFFFFFFFFu)
				max_depth = max_depth * 256u + 255u;
			zfloor = false;
		}
	}
	if (gs.conf && outcome != gs.gs_depth_outcome)
		check(C_PRECISE);
	// the vertices and indices the GS draws (after Precise Depth) against the native draw's
	u8 vert_diff = 0;
	size_t vert_at = 0;
	if (!gs.conf)
		; // live: no GS draw to compare with
	else if (gs.conf->nverts != verts.size() || gs.conf->nindices != idx.size() || !gs.conf->verts || !gs.conf->indices)
		vert_diff = 1;
	else
	{
		for (size_t i = 0; i < verts.size() && !vert_diff; i++)
		{
			const GSVertex& a = gs.conf->verts[i];
			const GSVertex& b = verts[i];
			vert_at = i;
			if (a.XYZ.X != b.XYZ.X || a.XYZ.Y != b.XYZ.Y)
				vert_diff = 2;
			else if (a.XYZ.Z != b.XYZ.Z)
				vert_diff = 3;
			else if (std::memcmp(&a.RGBAQ.Q, &b.RGBAQ.Q, 4) != 0)
				vert_diff = 4;
			else if (std::memcmp(&a.ST, &b.ST, 8) != 0)
				vert_diff = 5;
			else if (a.RGBAQ.U32[0] != b.RGBAQ.U32[0])
				vert_diff = 6;
			else if ((a.FOG & 0xFFu) != (b.FOG & 0xFFu))
				vert_diff = 7;
		}
		if (!vert_diff && std::memcmp(gs.conf->indices, idx.data(), idx.size() * sizeof(u16)) != 0)
			vert_diff = 8;
	}
	if (vert_diff)
		check(C_VERTS);
	if (gs.conf && (zfloor != static_cast<bool>(gs.conf->ps.zfloor) || zclamp != static_cast<bool>(gs.conf->ps.zclamp)))
		check(C_ZFLOOR);

	// Perspective Shading (GSRendererHW::ApplyPerspectiveShading not present on this Android GS ref)
	const bool iip = prim.IIP && !eq_rgba;
	const bool persp = false;
	if (gs.conf && depth_write != (gs.conf->depth.zwe || (mode == A_SIMPLE_FB_ONLY && gs.conf->alpha_second_pass.depth.zwe)))
		check(C_DEPTH_WRITE);

	// ---- the passes ----
	PipeKey base = {};
	base.iip = iip;
	base.persp = persp;
	base.zfloor = zfloor;
	base.zclamp = zclamp;
	base.blend = blend;
	base.rta = gs.rta_correction;
	base.fog = prim.FGE;
	base.af = gs.sw_aniso > 1 ? std::min<u32>(gs.sw_aniso, 31) : 0;
	base.lod = gs.automatic_lod;
	base.tfx = no_tex ? 2u : ctx.TEX0.TFX == TFX_HIGHLIGHT2 ? 1u : 0u;
	base.ztst = test.ZTST;
	base.color = 1;
	base.keep_alpha = keep_alpha;
	base.blend_const = (blend == B_MIX || blend == B_DARK) && !gs.rta_correction && !keep_alpha;
	PipeKey pass[2];
	u32 npass = 1;
	pass[0] = base;
	pass[0].zwe = depth_write;
	switch (mode)
	{
		case A_KEEP:
			pass[0].atst = 1;
			break;
		case A_PASS_THEN_FAIL:
			pass[0].atst = 1;
			pass[1] = base;
			pass[1].atst = 2;
			pass[1].zwe = 0;
			npass = 2;
			break;
		case A_SIMPLE_FB_ONLY:
			pass[0].zwe = 0;
			if (depth_write)
			{
				pass[1] = base;
				pass[1].atst = 1;
				pass[1].zwe = 1;
				pass[1].color = 0;
				pass[1].blend = B_NONE;
				pass[1].blend_const = 0;
				npass = 2;
			}
			break;
		default:
			break;
	}
	VkPipeline pipes[2] = {}, pipes_d[2] = {};
	if (no_rt)
		for (u32 i = 0; i < npass; i++)
		{
			// no colour output (GSRendererHW::DrawPrims: DisableColorOutput, colour mask 0, no blend)
			pass[i].color = 0;
			pass[i].blend = B_NONE;
			pass[i].blend_const = 0;
			pass[i].rta = 0;
		}
	for (u32 i = 0; i < npass; i++)
	{
		PipeKey dk = pass[i];
		dk.no_rt = 1;
		if ((pipes[i] = GetPipeline(pass[i])) == VK_NULL_HANDLE || (no_rt && (pipes_d[i] = GetPipeline(dk)) == VK_NULL_HANDLE))
		{
			if (pd_committed)
				PreciseDepthStateLoad(s.pd_saved); // the GS's Draw learns it instead
			return Declined(D_PIPELINE);
		}
	}

	// the draw's rectangle in render-target pixels: its vertices through the GS's transform, with the GS's draw area
	const GSVector2i rtsize = gs.rt_size; // live: the size after the resize the derivation planned
	float bx0 = FLT_MAX, by0 = FLT_MAX, bx1 = -FLT_MAX, by1 = -FLT_MAX;
	for (const u16 i : k.idx)
	{
		const GSVertex& v = k.buf[i];
		const float nx = (static_cast<float>(v.XYZ.X) - 0.05f) * gs.vertex_scale.x - gs.vertex_offset.x;
		const float ny = (static_cast<float>(v.XYZ.Y) - 0.05f) * gs.vertex_scale.y - gs.vertex_offset.y;
		const float px = (nx + 1.0f) * 0.5f * static_cast<float>(rtsize.x);
		const float py = (ny + 1.0f) * 0.5f * static_cast<float>(rtsize.y);
		bx0 = std::min(bx0, px);
		by0 = std::min(by0, py);
		bx1 = std::max(bx1, px);
		by1 = std::max(by1, py);
	}
	GSVector4i rect(static_cast<int>(std::floor(bx0)) - 1, static_cast<int>(std::floor(by0)) - 1,
		static_cast<int>(std::ceil(bx1)) + 1, static_cast<int>(std::ceil(by1)) + 1);
	rect = rect.runion(gs.drawarea).rintersect(gs.scissor).rintersect(GSVector4i(0, 0, rtsize.x, rtsize.y));
	const GSVector2i dssize = gs.ds_size;
	rect = rect.rintersect(GSVector4i(0, 0, dssize.x, dssize.y));
	if (rect.rempty())
		return Declined(D_NOTHING);
	if (gs.live)
	{
		// every decline is behind it: the targets get the draw's bookkeeping, then Submit draws the plan
		State::LivePlan& p = s.plan;
		p.verts.swap(verts);
		p.idx.swap(idx);
		p.pipes[0] = pipes[0];
		p.pipes[1] = pipes[1];
		p.pipes_d[0] = pipes_d[0];
		p.pipes_d[1] = pipes_d[1];
		p.npass = npass;
		p.max_depth = max_depth;
		p.depth_scale = depth_scale;
		p.read = blend == B_OVER || blend == B_BACK ? rect : GSVector4i::zero();
		p.ready = true;
		return DrawResult::Planned;
	}

	if (!EnsureScratch(gs.rt, gs.ds))
		return Declined(D_SCRATCH);

	// ---- render: copies of the targets' rectangle, then the native draw into them ----
	// A target with a clear still pending (the GS clears it as its render pass starts) is not copied: the rectangle
	// is cleared to the same value inside the native render pass (GSDeviceVK::CopyRect's clear carry-forward clears
	// at the copy's source position, not its destination).
	const bool rt_cleared = gs.rt->GetState() == GSTexture::State::Cleared;
	const bool ds_cleared = gs.ds->GetState() == GSTexture::State::Cleared;
	if (!rt_cleared)
		dev->CopyRect(gs.rt, s.scratch_rt, rect, rect.left, rect.top);
	if (!ds_cleared)
		dev->CopyRect(gs.ds, s.scratch_ds, rect, rect.left, rect.top);
	s.rt_cleared += rt_cleared;
	s.ds_cleared += ds_cleared;

	GSTextureVK* const null_tex = KamiteNativeVK::NullTexture(dev);
	GSTextureVK* const tex = gs.tex ? static_cast<GSTextureVK*>(gs.tex) : null_tex;
	GSTextureVK* const srt = static_cast<GSTextureVK*>(s.scratch_rt);
	GSTextureVK* const sds = static_cast<GSTextureVK*>(s.scratch_ds);
	dev->EndRenderPass();
	if (tex != null_tex && tex->GetLayout() != GSTextureVK::Layout::ShaderReadOnly)
		tex->TransitionToLayout(GSTextureVK::Layout::ShaderReadOnly);
	dev->OMSetRenderTargets(srt, sds, gs.scissor);
	if (!dev->InRenderPass())
		dev->BeginRenderPass(dev->GetTFXRenderPass(true, true, false, false, false, false, VK_ATTACHMENT_LOAD_OP_LOAD,
								 VK_ATTACHMENT_LOAD_OP_LOAD),
			GSVector4i(0, 0, srt->GetWidth(), srt->GetHeight()));

	// Upload vertex/index stream buffers before allocating from the frame descriptor pool,
	// because wrapping either stream buffer submits the command buffer and advances m_current_frame.
	dev->IASetVertexBuffer(verts.data(), sizeof(GSVertex), verts.size());
	dev->IASetIndexBuffer(idx.data(), idx.size());
	VkDescriptorSet frame_ds = VK_NULL_HANDLE;
	if (!s.push_desc)
	{
		frame_ds = dev->AllocateDescriptorSetFromFramePool(s.dsl);
		if (frame_ds == VK_NULL_HANDLE)
		{
			dev->ExecuteCommandBufferAndRestartRenderPass(false, "NativeRender Draw out of descriptors");
			frame_ds = dev->AllocateDescriptorSetFromFramePool(s.dsl);
			if (frame_ds == VK_NULL_HANDLE)
				return Declined(D_PIPELINE);
		}
	}
	const VkCommandBuffer cmd = dev->GetCurrentCommandBuffer();
	if (rt_cleared || ds_cleared)
	{
		VkClearAttachment ca[2] = {};
		u32 nca = 0;
		if (rt_cleared)
		{
			ca[nca].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			ca[nca].colorAttachment = 0;
			GSVector4::store<false>(ca[nca].clearValue.color.float32, gs.rt->GetClearForFormat());
			nca++;
		}
		if (ds_cleared)
		{
			ca[nca].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
			ca[nca].clearValue.depthStencil.depth = gs.ds->GetClearDepth();
			nca++;
		}
		const VkClearRect cr = {{{rect.left, rect.top}, {static_cast<u32>(rect.width()), static_cast<u32>(rect.height())}}, 0u, 1u};
		vkCmdClearAttachments(cmd, nca, ca, 1, &cr);
	}
	const VkViewport vp = {0.0f, 0.0f, static_cast<float>(srt->GetWidth()), static_cast<float>(srt->GetHeight()), 0.0f, 1.0f};
	vkCmdSetViewport(cmd, 0, 1, &vp);
	const VkRect2D sc = {{gs.scissor.left, gs.scissor.top},
		{static_cast<u32>(gs.scissor.width()), static_cast<u32>(gs.scissor.height())}};
	vkCmdSetScissor(cmd, 0, 1, &sc);
	const float constants[4] = {0.0f, 0.0f, 0.0f, 128.0f / 255.0f};
	vkCmdSetBlendConstants(cmd, constants);
	vkCmdBindIndexBuffer(cmd, KamiteNativeVK::IndexBuffer(dev), 0, VK_INDEX_TYPE_UINT16);

	Vulkan::DescriptorSetUpdateBuilder dsub;
	dsub.AddCombinedImageSamplerDescriptorWrite(s.push_desc ? VK_NULL_HANDLE : frame_ds, 0, tex->GetView(),
		KamiteNativeVK::Sampler(dev, gs.sampler), tex->GetVkLayout());
	if (!s.push_desc)
		dsub.AddCombinedImageSamplerDescriptorWrite(frame_ds, 1, null_tex->GetView(), dev->GetPointSampler(),
			null_tex->GetVkLayout());
	if (s.push_desc)
	{
		dsub.PushUpdate(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s.layout, 0);
	}
	else
	{
		dsub.Update(dev->GetDevice());
		vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s.layout, 0, 1, &frame_ds, 0, nullptr);
	}

	NativePC pc = {};
	pc.vertex_scale[0] = gs.vertex_scale.x;
	pc.vertex_scale[1] = gs.vertex_scale.y;
	pc.vertex_offset[0] = gs.vertex_offset.x;
	pc.vertex_offset[1] = gs.vertex_offset.y;
	pc.st_scale[0] = gs.st_scale.x;
	pc.st_scale[1] = gs.st_scale.y;
	pc.max_depth = max_depth;
	pc.depth_scale = depth_scale;
	pc.fog_aref[0] = static_cast<float>(env.FOGCOL.FCR);
	pc.fog_aref[1] = static_cast<float>(env.FOGCOL.FCG);
	pc.fog_aref[2] = static_cast<float>(env.FOGCOL.FCB);
	// GSRendererHW::GetAlphaTestConfigPS: GREATER as GEQUAL on AREF + 1 - a hair, GEQUAL on AREF - a hair
	constexpr float small_val = 0x100p-23f;
	pc.fog_aref[3] = test.ATST == ATST_GREATER ? static_cast<float>(test.AREF) - small_val + 1.0f :
												 static_cast<float>(test.AREF) - small_val;
	pc.max_depth_ps = static_cast<float>(0xFFFFu) * 0x1p-32f;
	vkCmdPushConstants(cmd, s.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);

	for (u32 i = 0; i < npass; i++)
	{
		vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[i]);
		vkCmdDrawIndexed(cmd, static_cast<u32>(idx.size()), 1, KamiteNativeVK::IndexStart(dev),
			static_cast<s32>(KamiteNativeVK::VertexStart(dev)), 0);
	}
	dev->EndRenderPass();
	const u64 fence = dev->GetCurrentFenceCounter();
	tex->SetUseFenceCounter(fence);
	srt->SetUseFenceCounter(fence);
	sds->SetUseFenceCounter(fence);
	srt->SetState(GSTexture::State::Dirty);
	sds->SetState(GSTexture::State::Dirty);
	dev->InvalidateCachedState();

	++s.drawn;
	s.passes += npass;
	Info info = {};
	info.mode = static_cast<u8>(mode);
	info.blend = static_cast<u8>(blend);
	info.outcome = outcome;
	info.npass = static_cast<u8>(npass);
	info.zwe = depth_write;
	info.persp = persp;
	info.iip = iip;
	info.rt_cleared = rt_cleared;
	info.ds_cleared = ds_cleared;
	info.checks = differ;
	info.tris = static_cast<u16>(std::min<size_t>(k.idx.size() / 3, 0xFFFF));
	info.gs_mode = static_cast<u8>(gs.conf->alpha_test);
	info.test_ate = static_cast<u8>(test.ATE);
	info.test_atst = static_cast<u8>(test.ATST);
	info.test_afail = static_cast<u8>(test.AFAIL);
	info.test_aref = static_cast<u8>(test.AREF);
	info.vert_diff = vert_diff;
	info.vert_at = static_cast<u16>(std::min<size_t>(vert_at, 0xFFFF));
	info.eq_z = eq_z;
	if (vert_diff >= 2 && vert_diff <= 7)
	{
		std::memcpy(&info.gs_q, &gs.conf->verts[vert_at].RGBAQ.Q, 4);
		std::memcpy(&info.nat_q, &verts[vert_at].RGBAQ.Q, 4);
		info.gs_z = gs.conf->verts[vert_at].XYZ.Z;
		info.nat_z = verts[vert_at].XYZ.Z;
	}
	info.ate_amin = static_cast<s16>(gs.ate_alpha_min);
	info.ate_amax = static_cast<s16>(gs.ate_alpha_max);
	info.amin = static_cast<s16>(gs.alpha_min);
	info.amax = static_cast<s16>(gs.alpha_max);
	s.info[s.serial] = info;
	s.pending = true;
	s.rect = rect;
	s.rt = gs.rt;
	s.ds = gs.ds;
	return DrawResult::Drawn;
}

pcsx2gs::native::DrawResult pcsx2gs::native::Submit(const GsDraw& gs)
{
	if (!s.plan.ready)
		return DrawResult::Declined;
	s.plan.ready = false;
	const State::LivePlan& p = s.plan;
	if (!p.read.rempty())
	{
		// the picture's size is the target's after the resize
		if (s.under && s.under->GetSize() != gs.rt->GetSize())
		{
			g_gs_device->Recycle(s.under);
			s.under = nullptr;
		}
		if (!s.under && !(s.under = g_gs_device->CreateRenderTarget(gs.rt->GetWidth(), gs.rt->GetHeight(), gs.rt->GetFormat(), false)))
			return DrawResult::Declined;
		++s.reads;
		std::vector<u16>& part = s.work_idx;
		for (size_t first = 0, end; first < p.idx.size(); first = end)
		{
			end = std::min(std::max(ApartFrom(p.verts, p.idx, first), first + 3), p.idx.size());
			part.assign(p.idx.begin() + first, p.idx.begin() + end);
			// the part's own pixels (as Draw's rectangle)
			float x0 = FLT_MAX, y0 = FLT_MAX, x1 = -FLT_MAX, y1 = -FLT_MAX;
			for (const u16 i : part)
			{
				const float x = ((static_cast<float>(p.verts[i].XYZ.X) - 0.05f) * gs.vertex_scale.x - gs.vertex_offset.x + 1.0f) * 0.5f * static_cast<float>(gs.rt->GetWidth());
				const float y = ((static_cast<float>(p.verts[i].XYZ.Y) - 0.05f) * gs.vertex_scale.y - gs.vertex_offset.y + 1.0f) * 0.5f * static_cast<float>(gs.rt->GetHeight());
				x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
			}
			const GSVector4i read = p.read.rintersect(GSVector4i(static_cast<int>(std::floor(x0)) - 1, static_cast<int>(std::floor(y0)) - 1, static_cast<int>(std::ceil(x1)) + 1, static_cast<int>(std::ceil(y1)) + 1));
			if (read.rempty())
				continue;
			SubmitLive(GSDeviceVK::GetInstance(), gs, p.verts, part, p.pipes, p.pipes_d, p.npass, p.max_depth, p.depth_scale, read);
			++s.read_parts;
		}
	}
	else
		SubmitLive(GSDeviceVK::GetInstance(), gs, p.verts, p.idx, p.pipes, p.pipes_d, p.npass, p.max_depth, p.depth_scale, p.read);
	++s.live_drawn;
	++s.live_drawn_by[ClassOf(s.batch_programs)];
	return DrawResult::Drawn;
}

void pcsx2gs::native::Compare()
{
	if (!s.pending)
		return;
	s.pending = false;
	GSDeviceVK* const dev = GSDeviceVK::GetInstance();
	if (g_gs_device->GetRenderAPI() != RenderAPI::Vulkan || dev != s.dev || s.failed || s.diff[0] == VK_NULL_HANDLE)
		return;

	GSTextureVK* const grt = static_cast<GSTextureVK*>(s.rt);
	GSTextureVK* const gds = static_cast<GSTextureVK*>(s.ds);
	GSTextureVK* const srt = static_cast<GSTextureVK*>(s.scratch_rt);
	GSTextureVK* const sds = static_cast<GSTextureVK*>(s.scratch_ds);
	dev->EndRenderPass();
	grt->TransitionToLayout(GSTextureVK::Layout::ShaderReadOnly);
	gds->TransitionToLayout(GSTextureVK::Layout::ShaderReadOnly);
	srt->TransitionToLayout(GSTextureVK::Layout::ShaderReadOnly);
	sds->TransitionToLayout(GSTextureVK::Layout::ShaderReadOnly);

	VkDescriptorSet diff_ds = VK_NULL_HANDLE;
	if (!s.push_desc)
	{
		diff_ds = dev->AllocateDescriptorSetFromFramePool(s.diff_dsl);
		if (diff_ds == VK_NULL_HANDLE)
		{
			dev->ExecuteCommandBuffer(false, "NativeRender Compare out of descriptors");
			diff_ds = dev->AllocateDescriptorSetFromFramePool(s.diff_dsl);
			if (diff_ds == VK_NULL_HANDLE)
				return;
		}
	}
	const VkCommandBuffer cmd = dev->GetCurrentCommandBuffer();
	const auto barrier = [cmd](VkPipelineStageFlags src_stage, VkAccessFlags src, VkPipelineStageFlags dst_stage, VkAccessFlags dst) {
		const VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, src, dst};
		vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 1, &mb, 0, nullptr, 0, nullptr);
	};
	// both draws and the layout transitions (which wait at the fragment stage only) done before the compute reads them
	barrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		VK_ACCESS_SHADER_READ_BIT);
	// the draw's own counters (cur_over, cur_depth, cur_slot, cur_worst, cur_any) and its depth sample to zero
	barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
	vkCmdFillBuffer(cmd, s.results, 8 * 4, 8 * 4, 0);
	vkCmdFillBuffer(cmd, s.results, 19 * 4, 4, 0);
	barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

	const VkSampler point = dev->GetPointSampler();
	Vulkan::DescriptorSetUpdateBuilder dsub;
	dsub.AddCombinedImageSamplerDescriptorWrite(s.push_desc ? VK_NULL_HANDLE : diff_ds, 0, grt->GetView(), point);
	dsub.AddCombinedImageSamplerDescriptorWrite(s.push_desc ? VK_NULL_HANDLE : diff_ds, 1, srt->GetView(), point);
	dsub.AddCombinedImageSamplerDescriptorWrite(s.push_desc ? VK_NULL_HANDLE : diff_ds, 2, gds->GetView(), point);
	dsub.AddCombinedImageSamplerDescriptorWrite(s.push_desc ? VK_NULL_HANDLE : diff_ds, 3, sds->GetView(), point);
	dsub.AddBufferDescriptorWrite(s.push_desc ? VK_NULL_HANDLE : diff_ds, 4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, s.results, 0, static_cast<u32>(kResultsBytes));
	if (s.push_desc)
	{
		dsub.PushUpdate(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.diff_layout, 0);
	}
	else
	{
		dsub.Update(dev->GetDevice());
		vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.diff_layout, 0, 1, &diff_ds, 0, nullptr);
	}
	DiffPC pc = {{s.rect.left, s.rect.top, s.rect.width(), s.rect.height()}, s.serial, kTolerance};
	vkCmdPushConstants(cmd, s.diff_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);

	const u32 w = static_cast<u32>(s.rect.width()), h = static_cast<u32>(s.rect.height());
	vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.diff[0]);
	vkCmdDispatch(cmd, (w + 7) / 8, (h + 7) / 8, 1);
	barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
	vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.diff[1]);
	vkCmdDispatch(cmd, 1, 1, 1);
	barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
	vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.diff[2]);
	vkCmdDispatch(cmd, (std::min(w, kSlotW) + 7) / 8, (std::min(h, kSlotH) + 7) / 8, 1);
	barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
		VK_ACCESS_HOST_READ_BIT);

	const u64 fence = dev->GetCurrentFenceCounter();
	grt->SetUseFenceCounter(fence);
	gds->SetUseFenceCounter(fence);
	srt->SetUseFenceCounter(fence);
	sds->SetUseFenceCounter(fence);
	dev->InvalidateCachedState();
	++s.issued;
}

void pcsx2gs::native::NoDraw(const GSDrawingContext& ctx, const GIFRegPRIM& prim, const GSVector4i& xyof, bool nativeres,
	bool scissor_invalid, u32 gs_flush_indices, u32 gs_draw_line, bool gs_skip_no_output, bool gs_skip_empty_rect,
	const GSVector4i& gs_rect, bool ate_seen, int ate_alpha_min, int ate_alpha_max)
{
	if (!s.open || s.hooks != 0)
		return;
	++s.nodraw_pairs;
	if (!s.has_prim || !StripOrFan(prim.PRIM) || scissor_invalid)
		return;
	const Kicked& k = KickCached(ctx, xyof, nativeres);
	if (k.idx.empty())
		return;
	++s.nodraw_kept;
	if (gs_flush_indices == 0)
		return;
	// the GS kept triangles too: its Draw skipped the draw later
	++s.nodraw_kept_gs_had_triangles;
	++s.nodraw_lines[gs_draw_line]; // the last checkpoint it reached (GSRendererHW.cpp line)
	if (k.idx.size() != gs_flush_indices)
		++s.nodraw_idx_differ;

	// The native mirror of GSRendererHW::Draw's two skips, in Draw's order: (1) no colour nor depth output (on the
	// range the first TryAlphaTest saw); (2) the rectangle: the vertex trace's bounds (GSVertexTrace::Update over the
	// indexed vertices: min / max of the 12.4 XY, minus XYOFFSET, / 16), + 0.4, rounded to nearest even, a zero-size side
	// + 1, intersected with scissor.in: skipped when empty. A pair stopped by (1) never reaches (2).
	enum : u32 { V_NOOUT, V_RECT, V_DRAW, V_UNKNOWN };
	u32 native = V_UNKNOWN;
	bool noout_known = ate_seen && !(ctx.TEST.ZTE && ctx.TEST.ZTST == ZTST_NEVER) && !prim.AA1;
	float x0 = FLT_MAX, y0 = FLT_MAX, x1 = -FLT_MAX, y1 = -FLT_MAX;
	for (const u16 i : k.idx)
	{
		const float x = static_cast<float>(static_cast<int>(k.buf[i].XYZ.X) - static_cast<int>(ctx.XYOFFSET.OFX)) / 16.0f;
		const float y = static_cast<float>(static_cast<int>(k.buf[i].XYZ.Y) - static_cast<int>(ctx.XYOFFSET.OFY)) / 16.0f;
		x0 = std::min(x0, x);
		y0 = std::min(y0, y);
		x1 = std::max(x1, x);
		y1 = std::max(y1, y);
	}
	int r[4] = {static_cast<int>(std::nearbyint(x0 + 0.4f)), static_cast<int>(std::nearbyint(y0 + 0.4f)),
		static_cast<int>(std::nearbyint(x1 + 0.4f)), static_cast<int>(std::nearbyint(y1 + 0.4f))};
	if (r[0] == r[2])
		r[2]++;
	if (r[1] == r[3])
		r[3]++;
	const GSVector4i& in = ctx.scissor.in;
	const bool rect_empty = !(std::max(r[0], in.x) < std::min(r[2], in.z) && std::max(r[1], in.y) < std::min(r[3], in.w));
	if (noout_known)
		native = NothingWritten(ctx, prim, ate_alpha_min, ate_alpha_max) ? V_NOOUT : rect_empty ? V_RECT : V_DRAW;
	const u32 gs = gs_skip_no_output ? 0u : gs_skip_empty_rect ? 1u : 2u;
	++s.nodraw_verdict[gs][native];
	if (gs != native && s.nodraw_evidence.size() < 8)
	{
		static const char* const kGs[3] = {"no output", "empty rect", "other"};
		static const char* const kNative[4] = {"no output", "empty rect", "would draw", "unknown"};
		char line[384];
		std::snprintf(line, sizeof(line),
			"  no-draw differs: frame %u draw %u: GS %s (line %u%s), native %s; native rect %d,%d,%d,%d%s; GS rect %d,%d,%d,%d; "
			"scissor.in %d,%d,%d,%d; indices native %u GS %u\n",
			s.serial >> 16, s.serial & 0xFFFFu, kGs[gs], gs_draw_line, gs_skip_empty_rect ? "" : ", GS rect stale",
			kNative[native], r[0], r[1], r[2], r[3], rect_empty ? " (empty)" : "", gs_rect.x, gs_rect.y, gs_rect.z, gs_rect.w,
			in.x, in.y, in.z, in.w, static_cast<u32>(k.idx.size()), gs_flush_indices);
		s.nodraw_evidence.emplace_back(line);
	}
}

// ---- the picture digest (the live grill's Q5 (c); dev replays: native_picture=1) ----
// Each frame's display output as GSRenderer::Merge left it (before Shade Boost / FXAA) hashed on the GPU into a ring
// slot; collected in frame order as the GPU finishes; written per case as <base>.pic.bin (magic GHRPIC1, 16-byte
// records: frame, kind (1 no picture: a blank frame; 2 hashed), sum 1, sum 2). The shadow run writes the reference
// (its picture is the GS's own); a live run must match it frame for frame.
namespace
{
	struct PicLog
	{
		std::mutex m;
		u32 frame = 0;           // VSyncs so far
		bool dispatched = false; // this frame's picture went to the GPU
		std::deque<std::pair<u32, u64>> pending; // frames on the GPU, in order, with their command buffer's fence
		std::atomic<u64> completed{0};           // the device's completed fence counter, as the GS thread last saw it
		std::vector<std::array<u32, 4>> rec;     // per frame: frame, kind (0 not known yet), sum 1, sum 2

		// The picture dump (rung5-map.md "The picture dump"; dev: native_picture_dump=<frames>): the listed frames'
		// output, the texture the digest hashed, copied to a host buffer right after the hash; taken off the GPU on the
		// GS thread (VMA is externally synchronized) once its fence completes; written by Pictures as PNGs.
		struct Dump
		{
			u32 frame = 0, w = 0, h = 0;
			u64 fence = 0;
			VkBuffer buf = VK_NULL_HANDLE;
			VmaAllocation alloc = VK_NULL_HANDLE;
			const u8* map = nullptr;
			std::vector<u8> px; // RGBA8, w * h * 4, once taken off
		};
		std::vector<u32> dump_frames; // sorted
		std::deque<Dump> dump_pending; // on the GPU, in frame order
		std::vector<Dump> dump_done;
		u64 dump_bytes = 0;
		u32 dump_skipped = 0; // listed frames past the caps
	};
	PicLog g_pic;
	// the swap's step 4 C (dev): the frame's output after Shade Boost / FXAA (kind 4: neither ran), as <base>.postpic.bin,
	// slots kPicSlots.. of the same buffer; under g_pic.m
	PicLog g_post;
	constexpr u32 kDumpMaxFrames = 64;
	constexpr u64 kDumpMaxBytes = 768ull << 20;

	// The dumps whose copy has completed: pixels off the GPU, buffer freed (GS thread only; the caller holds g_pic.m).
	void DumpCollect(VmaAllocator allocator, u64 completed)
	{
		while (!g_pic.dump_pending.empty() && g_pic.dump_pending.front().fence <= completed)
		{
			PicLog::Dump& d = g_pic.dump_pending.front();
			const size_t bytes = static_cast<size_t>(d.w) * d.h * 4;
			vmaInvalidateAllocation(allocator, d.alloc, 0, VK_WHOLE_SIZE);
			d.px.assign(d.map, d.map + bytes);
			vmaDestroyBuffer(allocator, d.buf, d.alloc);
			d.buf = VK_NULL_HANDLE;
			d.alloc = VK_NULL_HANDLE;
			d.map = nullptr;
			g_pic.dump_done.push_back(std::move(d));
			g_pic.dump_pending.pop_front();
		}
	}

	// Takes the slots whose command buffer has completed (its fence: the host may read them only then) off the GPU, in
	// frame order (the caller holds g_pic.m). A slot without its frame's stamp is a lost frame (kind 3).
	void PicCollect(PicLog& L, u32 base, u64 completed)
	{
		while (!L.pending.empty() && s.pic_map && s.dev && L.pending.front().second <= completed)
		{
			const u32 f = L.pending.front().first;
			const u32 slot = base + f % kPicSlots;
			vmaInvalidateAllocation(s.dev->GetAllocator(), s.pic_alloc, slot * 16ull, 16);
			L.rec[f] = s.pic_map[slot * 4] == f + 1 ? std::array<u32, 4>{f, 2u, s.pic_map[slot * 4 + 1], s.pic_map[slot * 4 + 2]} :
													  std::array<u32, 4>{f, 3u, 0u, 0u};
			L.pending.pop_front();
		}
	}
	void PicCollect(u64 completed)
	{
		PicCollect(g_pic, 0, completed);
		PicCollect(g_post, kPicSlots, completed);
	}
}

// one ring: L / base = g_pic / 0 (the picture before Shade Boost / FXAA) or g_post / kPicSlots (after them, step 4 C)
static void PictureInto(PicLog& L, u32 base, GSTexture* current)
{
	if (!pcsx2gs::g_nativePicture.load(std::memory_order_relaxed) || !current ||
		g_gs_device->GetRenderAPI() != RenderAPI::Vulkan)
		return;
	GSDeviceVK* const dev = GSDeviceVK::GetInstance();
	std::lock_guard<std::mutex> lock(g_pic.m); // both rings
	if (L.dispatched || !EnsureDevice(dev) || !s.pic_map)
		return;
	const u32 f = L.frame, slot = base + f % kPicSlots;
	if (!L.pending.empty() && L.pending.front().first + kPicSlots <= f)
	{
		// the slot's last frame (64 frames ago): its command buffer was submitted long since; wait for it
		if (L.pending.front().second < dev->GetCurrentFenceCounter())
			dev->WaitForFenceCounter(L.pending.front().second);
		PicCollect(dev->GetCompletedFenceCounter());
		if (!L.pending.empty() && L.pending.front().first + kPicSlots <= f)
			return; // never seen; the frame stays unknown (kind 0 ends the file there)
	}
	if (L.rec.size() <= f)
		L.rec.resize(f + 1, {0u, 0u, 0u, 0u});
	L.rec[f] = {f, 0u, 0u, 0u};

	GSTextureVK* const tex = static_cast<GSTextureVK*>(current);
	dev->EndRenderPass();
	tex->TransitionToLayout(GSTextureVK::Layout::ShaderReadOnly);
	VkDescriptorSet pic_ds = VK_NULL_HANDLE;
	if (!s.push_desc)
	{
		pic_ds = dev->AllocateDescriptorSetFromFramePool(s.diff_dsl);
		if (pic_ds == VK_NULL_HANDLE)
		{
			dev->ExecuteCommandBuffer(false, "NativeRender Pic out of descriptors");
			pic_ds = dev->AllocateDescriptorSetFromFramePool(s.diff_dsl);
			if (pic_ds == VK_NULL_HANDLE)
				return;
		}
	}
	const VkCommandBuffer cmd = dev->GetCurrentCommandBuffer();
	const auto barrier = [cmd](VkPipelineStageFlags src_stage, VkAccessFlags src, VkPipelineStageFlags dst_stage, VkAccessFlags dst) {
		const VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, src, dst};
		vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 1, &mb, 0, nullptr, 0, nullptr);
	};
	// everything before (the frame's own rendering, whose layout transition only waits at the fragment stage) done and
	// visible before the hash reads it; the slot's last use done before it is cleared
	barrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT);
	vkCmdFillBuffer(cmd, s.pic_buf, slot * 16ull, 16, 0);
	barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
	Vulkan::DescriptorSetUpdateBuilder dsub;
	dsub.AddCombinedImageSamplerDescriptorWrite(s.push_desc ? VK_NULL_HANDLE : pic_ds, 0, tex->GetView(), dev->GetPointSampler());
	dsub.AddBufferDescriptorWrite(s.push_desc ? VK_NULL_HANDLE : pic_ds, 4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, s.pic_buf, 0, kPicBufSlots * 16);
	if (s.push_desc)
	{
		dsub.PushUpdate(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.diff_layout, 0);
	}
	else
	{
		dsub.Update(dev->GetDevice());
		vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.diff_layout, 0, 1, &pic_ds, 0, nullptr);
	}
	const u32 w = static_cast<u32>(tex->GetWidth()), h = static_cast<u32>(tex->GetHeight());
	DiffPC pc = {{0, 0, static_cast<int>(w), static_cast<int>(h)}, slot, f + 1};
	vkCmdPushConstants(cmd, s.diff_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
	vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.pic[0]);
	vkCmdDispatch(cmd, (w + 15) / 16, (h + 15) / 16, 1);
	barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
	vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.pic[1]);
	vkCmdDispatch(cmd, 1, 1, 1);
	barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
	if (&L == &g_pic && !g_pic.dump_frames.empty() && std::binary_search(g_pic.dump_frames.begin(), g_pic.dump_frames.end(), f))
	{
		// the picture dump: the pixels the hash just read, copied to a host buffer in the same command buffer
		const u64 bytes = static_cast<u64>(w) * h * 4;
		const u32 taken = static_cast<u32>(g_pic.dump_pending.size() + g_pic.dump_done.size());
		PicLog::Dump d;
		VmaAllocationInfo dai = {};
		bool ok = taken < kDumpMaxFrames && g_pic.dump_bytes + bytes <= kDumpMaxBytes;
		if (ok)
		{
			const VkBufferCreateInfo dbci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, bytes,
				VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
			VmaAllocationCreateInfo daci = {};
			daci.usage = VMA_MEMORY_USAGE_AUTO;
			daci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
			ok = vmaCreateBuffer(dev->GetAllocator(), &dbci, &daci, &d.buf, &d.alloc, &dai) == VK_SUCCESS;
		}
		if (ok)
		{
			// the hash's reads done before the layout change (its barrier waits on the fragment stage only)
			barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0);
			tex->TransitionToLayout(GSTextureVK::Layout::CopySrc);
			VkBufferImageCopy region = {};
			region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
			region.imageExtent = {w, h, 1};
			vkCmdCopyImageToBuffer(cmd, tex->GetImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.buf, 1, &region);
			barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
			d.frame = f;
			d.w = w;
			d.h = h;
			d.fence = dev->GetCurrentFenceCounter();
			d.map = static_cast<const u8*>(dai.pMappedData);
			g_pic.dump_bytes += bytes;
			g_pic.dump_pending.push_back(std::move(d));
		}
		else
			g_pic.dump_skipped++;
	}
	tex->SetUseFenceCounter(dev->GetCurrentFenceCounter());
	dev->InvalidateCachedState();
	L.pending.emplace_back(f, dev->GetCurrentFenceCounter());
	L.dispatched = true;
}

void pcsx2gs::native::Picture(GSTexture* current)
{
	PictureInto(g_pic, 0, current);
}

void pcsx2gs::native::PicturePost(GSTexture* current, bool ran)
{
	if (ran)
	{
		PictureInto(g_post, kPicSlots, current);
		return;
	}
	if (!pcsx2gs::g_nativePicture.load(std::memory_order_relaxed) || !current)
		return;
	// neither Shade Boost nor FXAA ran: the picture is the first digest's (kind 4)
	std::lock_guard<std::mutex> lock(g_pic.m);
	if (g_post.dispatched)
		return;
	const u32 f = g_post.frame;
	if (g_post.rec.size() <= f)
		g_post.rec.resize(f + 1, {0u, 0u, 0u, 0u});
	g_post.rec[f] = {f, 4u, 0u, 0u};
	g_post.dispatched = true;
}

// The swap's step 3 (dev; swap-plan.md "Step 3 part 2"): KAMITE_GS_PIXEL=<frame>,<x>,<y>: after every GS draw and screen op of
// that frame (pic.bin's numbering), the picture's (TBP0 0xE00) and the shown picture's (TBP0 0) pixel there, logged when either
// changes, as the new renderer's KAMITE_GPU_PIXEL logs its own: the two traces line up. Each read waits for the GPU: one frame.
namespace pcsx2gs
{
	int g_pixelProbeFrame = [] {
		const char* v = std::getenv("KAMITE_GS_PIXEL");
		int f = -1, x = 0, y = 0;
		return v && std::sscanf(v, "%d,%d,%d", &f, &x, &y) == 3 ? f : -1;
	}();
	std::vector<u8> g_probeDraw; // the last live draw's inputs (SubmitLive): push constants, counts, vertices, indices
	void PixelProbe(const char* what)
	{
		static int px = -1, py = -1, to = -1; // KAMITE_GS_PIXEL=<frame>,<x>,<y>[,<last frame>]
		static u32 n = 0, last[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
		if (px < 0 && std::sscanf(std::getenv("KAMITE_GS_PIXEL"), "%*d,%d,%d,%d", &px, &py, &to) < 3)
			to = g_pixelProbeFrame;
		const int f = static_cast<int>(g_pic.frame);
		if (f < g_pixelProbeFrame || f > to || !g_texture_cache)
			return;
		++n;
		u32 v[2] = {};
		for (int k = 0; k < 2; k++)
		{
			GSTextureCache::Target* t = g_texture_cache->GetTargetWithSharedBits(k == 0 ? 0xE00u : 0u, PSMCT32);
			if (!t || !t->m_texture)
				continue;
			const float sc = t->GetScale();
			const int x = static_cast<int>(px * sc), y = static_cast<int>(py * sc);
			std::unique_ptr<GSDownloadTexture> dl = g_gs_device->CreateDownloadTexture(1, 1, GSTexture::Format::Color);
			if (!dl)
				continue;
			dl->CopyFromTexture(GSVector4i(0, 0, 1, 1), t->m_texture, GSVector4i(x, y, x + 1, y + 1), 0, true);
			dl->Flush();
			if (dl->Map(GSVector4i(0, 0, 1, 1)))
			{
				std::memcpy(&v[k], dl->GetMapPointer(), 4);
				dl->Unmap();
			}
		}
		if (v[0] != last[0] || v[1] != last[1])
		{
			std::fprintf(stderr, "[gs] pixel %d,%d frame %d: %s (%u) -> picture %08x shown %08x%s\n", px, py, f, what, n, v[0], v[1],
				std::strcmp(what, "draw") != 0 ? "" : g_probeDraw.empty() ? " (the GS's own draw)" : " (a live native draw)");
			if (g_probeDraw.empty() && std::strcmp(what, "draw") == 0)
			{
				char name[64];
				std::snprintf(name, sizeof(name), "gs_own_%d_%u", f, n);
				pcsx2gs::native::HW::ConfDump(name);
			}
			if (!g_probeDraw.empty() && std::strcmp(what, "draw") == 0)
			{
				char name[64];
				std::snprintf(name, sizeof(name), "gs_draw_%d_%u.bin", f, n); // in the working folder
				if (std::FILE* file = std::fopen(name, "wb"))
				{
					std::fwrite(g_probeDraw.data(), 1, g_probeDraw.size(), file);
					std::fclose(file);
				}
			}
		}
		g_probeDraw.clear();
		last[0] = v[0], last[1] = v[1];
	}
}

void pcsx2gs::native::PictureVSync()
{
	if (!pcsx2gs::g_nativePicture.load(std::memory_order_relaxed))
		return;
	std::lock_guard<std::mutex> lock(g_pic.m);
	const u32 f = g_pic.frame;
	if (g_pic.rec.size() <= f)
		g_pic.rec.resize(f + 1, {0u, 0u, 0u, 0u});
	if (!g_pic.dispatched)
		g_pic.rec[f] = {f, 1u, 0u, 0u}; // no picture this frame (Merge had nothing to show)
	g_pic.dispatched = false;
	g_pic.frame = f + 1;
	// the second ring keeps the first's frame numbers
	if (g_post.rec.size() <= f)
		g_post.rec.resize(f + 1, {0u, 0u, 0u, 0u});
	if (!g_post.dispatched)
		g_post.rec[f] = {f, 1u, 0u, 0u};
	g_post.dispatched = false;
	g_post.frame = f + 1;
	if (s.dev && g_gs_device->GetRenderAPI() == RenderAPI::Vulkan)
	{
		const u64 completed = s.dev->GetCompletedFenceCounter();
		g_pic.completed.store(completed, std::memory_order_relaxed);
		PicCollect(completed);
		DumpCollect(s.dev->GetAllocator(), completed);
	}
}

void pcsx2gs::native::PictureDump(const char* frames)
{
	// "566,567,600-610": the frames (VSyncs, as in <base>.pic.bin) whose picture is saved
	std::vector<u32> list;
	for (const char* p = frames; p && *p;)
	{
		char* end = nullptr;
		const unsigned long a = std::strtoul(p, &end, 10);
		if (end == p)
		{
			p++;
			continue;
		}
		unsigned long b = a;
		p = end;
		if (*p == '-')
		{
			b = std::strtoul(p + 1, &end, 10);
			p = end;
		}
		for (unsigned long f = a; f <= b && f - a < 10000; f++)
			list.push_back(static_cast<u32>(f));
	}
	std::sort(list.begin(), list.end());
	list.erase(std::unique(list.begin(), list.end()), list.end());
	std::lock_guard<std::mutex> lock(g_pic.m);
	g_pic.dump_frames = std::move(list);
}

u32 pcsx2gs::native::Pictures(const char* base)
{
	if (!base || !*base)
		return 0;
	// the last frames: up to 3 s for the GS thread to see their command buffers complete
	for (int i = 0; i < 300; i++)
	{
		{
			std::lock_guard<std::mutex> lock(g_pic.m);
			PicCollect(g_pic.completed.load(std::memory_order_relaxed));
			if (g_pic.pending.empty() && g_post.pending.empty() && g_pic.dump_pending.empty()) // the dumps: taken off by the GS thread
				break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	std::lock_guard<std::mutex> lock(g_pic.m);
	const auto write = [base](const PicLog& L, const char* ext) -> u32 {
		std::FILE* file = std::fopen((std::string(base) + ext).c_str(), "wb");
		if (!file)
			return 0;
		std::fwrite("GHRPIC1\0", 1, 8, file);
		u32 n = 0;
		for (const std::array<u32, 4>& r : L.rec)
		{
			if (r[1] == 0u)
				break; // the first frame not known: the file ends there (both runs compare up to the shorter one)
			std::fwrite(r.data(), 4, 4, file);
			++n;
		}
		std::fclose(file);
		return n;
	};
	const u32 n = write(g_pic, ".pic.bin");
	if (n == 0)
		return 0;
	write(g_post, ".postpic.bin"); // step 4 C: after Shade Boost / FXAA (kind 4: neither ran)
	if (!g_pic.dump_frames.empty())
	{
		// the picture dump: <base>.pic.<frame>.png (RGBA, as hashed)
		u32 written = 0;
		for (const PicLog::Dump& d : g_pic.dump_done)
			written += GSPng::Save(GSPng::RGBA_PNG, std::string(base) + ".pic." + std::to_string(d.frame) + ".png", d.px.data(),
				static_cast<int>(d.w), static_cast<int>(d.h), static_cast<int>(d.w * 4), 0) ? 1u : 0u;
		std::fprintf(stderr, "[pcsx2-gs] picture dump: %u of %zu listed frames written (%s.pic.<frame>.png); past the caps %u, "
			"still on the GPU %zu\n", written, g_pic.dump_frames.size(), base, g_pic.dump_skipped, g_pic.dump_pending.size());
		g_pic.dump_done.clear();
	}
	return n;
}

void pcsx2gs::native::End()
{
	if (s.pending)
	{
		s.pending = false;
		++s.compare_dropped;
	}
	if (s.open && !s.rec_starts.empty())
	{
		++s.pairs;
		++s.pairs_by[ClassOf(s.batch_programs)];
		const size_t n = s.rec_starts.size();
		++s.batch_sizes[n <= 1 ? 0 : n == 2 ? 1 : n <= 4 ? 2 : n <= 8 ? 3 : n <= 16 ? 4 : n <= 32 ? 5 : 6];
	}
	s.open = false;
	s.rec.clear();
	s.rec_starts.clear();
	s.rec_fan.clear();
	s.kick_valid = false;
}

namespace
{
	// The results as the GPU left them (the live mapping, or the copy kept when the device went).
	const u32* Results()
	{
		if (s.results_map && s.dev)
		{
			vmaInvalidateAllocation(s.dev->GetAllocator(), s.results_alloc, 0, VK_WHOLE_SIZE);
			return s.results_map;
		}
		return s.results_copy.empty() ? nullptr : s.results_copy.data();
	}

	// The results once the GPU has finished every compare issued: render.txt is written on the port's thread at the
	// case's end, when the last compares can still be in flight (227e1b0's run: 16,986 of 17,018 read). Waits up to
	// 3 s on the live mapping; the copy kept when the device went is final.
	const u32* ResultsSettled()
	{
		const u32* r = Results();
		for (int i = 0; i < 300 && r && s.results_map && r[0] < s.issued; i++)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
			r = Results();
		}
		return r;
	}
}

static std::string ReportVK();

std::string pcsx2gs::native::Report()
{
	return ReportVK() + Report1e();
}

static std::string ReportVK()
{
	std::string text;
	char line[512];
	std::snprintf(line, sizeof(line),
		"native rasterizer (1c): %llu pairs; drawn natively %llu (passes %llu; on a target with a clear pending: colour %llu, "
		"depth %llu); pairs with no GS draw %llu (native keeps triangles in %llu of them; of those the GS kept triangles too in "
		"%llu, with other indices %llu)\n",
		static_cast<unsigned long long>(s.pairs), static_cast<unsigned long long>(s.drawn), static_cast<unsigned long long>(s.passes),
		static_cast<unsigned long long>(s.rt_cleared), static_cast<unsigned long long>(s.ds_cleared),
		static_cast<unsigned long long>(s.nodraw_pairs), static_cast<unsigned long long>(s.nodraw_kept),
		static_cast<unsigned long long>(s.nodraw_kept_gs_had_triangles), static_cast<unsigned long long>(s.nodraw_idx_differ));
	text += line;
	// batching (K, Dec 4: the merge factor): a pair is a batch, the GS's own draw of a run of records
	std::snprintf(line, sizeof(line),
		"batching: %llu records in %llu batches; batches by records: 1 %llu, 2 %llu, 3-4 %llu, 5-8 %llu, 9-16 %llu, 17-32 %llu, 33+ %llu\n",
		static_cast<unsigned long long>(s.records), static_cast<unsigned long long>(s.pairs),
		static_cast<unsigned long long>(s.batch_sizes[0]), static_cast<unsigned long long>(s.batch_sizes[1]),
		static_cast<unsigned long long>(s.batch_sizes[2]), static_cast<unsigned long long>(s.batch_sizes[3]),
		static_cast<unsigned long long>(s.batch_sizes[4]), static_cast<unsigned long long>(s.batch_sizes[5]),
		static_cast<unsigned long long>(s.batch_sizes[6]));
	text += line;
	{
		// B (rung5-map.md "B grill"): the records whose vertices the GS took from the native queue instead of parsing
		using namespace pcsx2gs::native;
		static const char* const kWhy[T_COUNT_REASONS] = {"", "no PRIM", "vertex count", "second vertex run", "GS state",
			"GS queue elsewhere (other packets pending)", "inputs differ", "an earlier record parsed", "packet split"};
		u64 refused = 0;
		for (u32 i = 1; i < T_COUNT_REASONS; i++)
			refused += s.take_refused[i];
		if (s.take_records || refused || s.q_used || s.q_rebuilt)
		{
			std::snprintf(line, sizeof(line), "B: records kicked into the running queue %llu (vertices %llu); parsed by the GS %llu:",
				static_cast<unsigned long long>(s.take_records), static_cast<unsigned long long>(s.take_vertices),
				static_cast<unsigned long long>(refused));
			text += line;
			for (u32 i = 1; i < T_COUNT_REASONS; i++)
				if (s.take_refused[i])
				{
					std::snprintf(line, sizeof(line), " %s %llu;", kWhy[i], static_cast<unsigned long long>(s.take_refused[i]));
					text += line;
				}
			std::snprintf(line, sizeof(line), "\n  batches' vertices from the running queue %llu, rebuilt from the records %llu\n",
				static_cast<unsigned long long>(s.q_used), static_cast<unsigned long long>(s.q_rebuilt));
			text += line;
		}
	}
	if (!s.nodraw_lines.empty())
	{
		text += "  no-draw pairs the native draw would draw, by the last GSRendererHW.cpp checkpoint Draw reached:";
		for (const auto& [ln, n] : s.nodraw_lines)
		{
			std::snprintf(line, sizeof(line), " line %u: %llu", ln, static_cast<unsigned long long>(n));
			text += line;
		}
		text += "\n";
		static const char* const kGs[3] = {"no output", "empty rect", "other"};
		static const char* const kNative[4] = {"no output", "empty rect", "would draw", "unknown"};
		text += "  where Draw stopped, GS / native mirror (same / differ):";
		u64 same = 0, differ = 0;
		for (u32 g = 0; g < 3; g++)
			for (u32 n = 0; n < 4; n++)
			{
				const u64 c = s.nodraw_verdict[g][n];
				if (!c)
					continue;
				(g == n ? same : differ) += c;
				std::snprintf(line, sizeof(line), " %s / %s %llu;", kGs[g], kNative[n], static_cast<unsigned long long>(c));
				text += line;
			}
		std::snprintf(line, sizeof(line), " same %llu, differ %llu\n", static_cast<unsigned long long>(same),
			static_cast<unsigned long long>(differ));
		text += line;
		for (const std::string& e : s.nodraw_evidence)
			text += e;
	}
	text += "  blended by the shader (As over 1, 1001): " + std::to_string(s.reads) + " in " + std::to_string(s.read_parts) + " parts\n  left to the GS:";
	bool any = false;
	for (u32 i = 0; i < D_COUNT; i++)
	{
		if (!s.declined[i])
			continue;
		std::snprintf(line, sizeof(line), "%s %s %llu", any ? "," : "", kDeclineNames[i], static_cast<unsigned long long>(s.declined[i]));
		text += line;
		any = true;
	}
	text += any ? "\n" : " none\n";
	{
		// by draw class (the characters build): batches, live draws, the native shader's declines, B's takes
		using namespace pcsx2gs::native;
		for (u32 c = 0; c < K_CLASSES; c++)
		{
			if (!s.pairs_by[c] && !s.take_records_by[c])
				continue;
			std::snprintf(line, sizeof(line), "  %s: batches %llu, drawn live %llu; B took %llu records (vertices %llu); left to the GS:",
				kClassNames[c], static_cast<unsigned long long>(s.pairs_by[c]), static_cast<unsigned long long>(s.live_drawn_by[c]),
				static_cast<unsigned long long>(s.take_records_by[c]), static_cast<unsigned long long>(s.take_vertices_by[c]));
			text += line;
			bool any_c = false;
			for (u32 i = 0; i < D_COUNT; i++)
				if (s.declined_by[c][i])
				{
					std::snprintf(line, sizeof(line), "%s %s %llu", any_c ? "," : "", kDeclineNames[i], static_cast<unsigned long long>(s.declined_by[c][i]));
					text += line;
					any_c = true;
				}
			text += any_c ? "\n" : " none\n";
		}
		if (s.no_rt_kept_pass || s.no_rt_depth_pass)
		{
			std::snprintf(line, sizeof(line), "  live draws with no colour target: in the open pass with its colour target kept %llu, in a depth-only pass %llu\n",
				static_cast<unsigned long long>(s.no_rt_kept_pass), static_cast<unsigned long long>(s.no_rt_depth_pass));
			text += line;
		}
	}
	if (s.targets_alpha_only)
	{
		std::snprintf(line, sizeof(line), "  of the target / texture declines, alpha-only by the blend (0101, draw alpha max 0): %llu\n",
			static_cast<unsigned long long>(s.targets_alpha_only));
		text += line;
	}
	text += "  checks against the GS's draw (differ):";
	for (u32 i = 0; i < C_COUNT; i++)
	{
		std::snprintf(line, sizeof(line), "%s %s %llu", i ? "," : "", kCheckNames[i], static_cast<unsigned long long>(s.checks[i]));
		text += line;
	}
	text += "\n";
	const u32* r = ResultsSettled();
	if (!r)
	{
		std::snprintf(line, sizeof(line), "diff (1d): issued %llu, no results (nothing drawn natively)\n", static_cast<unsigned long long>(s.issued));
		text += line;
		return text;
	}
	std::snprintf(line, sizeof(line),
		"diff (1d): compared %u of %llu issued (dropped %llu); over %u/255: %u draws, %u pixels, worst %u/255; depth "
		"differs: %u draws, %u pixels, worst %.2f/256 of a step; evidence %u\n",
		r[0], static_cast<unsigned long long>(s.issued), static_cast<unsigned long long>(s.compare_dropped), kTolerance, r[1], r[2],
		r[3], r[4], r[5], static_cast<double>(r[6]), r[7]);
	text += line;
	// the live grill's Q5 (b): colour that differs at all (0 = bit-exact)
	std::snprintf(line, sizeof(line), "diff (1d) at tolerance 0: %u draws, %u pixels, worst %u/255\n", r[17], r[16], r[18]);
	text += line;
	static const char* const kModes[4] = {"none", "keep", "simple_fb_only", "pass_then_fail"};
	static const char* const kBlends[4] = {"none", "0101", "0201", "1201"};
	static const char* const kVertDiff[16] = {"equal", "count", "XY", "Z", "Q", "ST", "RGBA", "FOG", "indices", "?", "?", "?",
		"?", "?", "?", "?"};
	static const char* const kDepths[8] = {"off", "n/a", "notpersp", "badvert", "noline", "ptf_step", "line", "line_ties"};
	for (u32 k = 0; k < std::min<u32>(r[7], kSlots); k++)
	{
		const u32* m = r + kMetaAt + k * kMetaWords;
		float gz, nz;
		std::memcpy(&gz, &m[8], 4);
		std::memcpy(&nz, &m[9], 4);
		std::snprintf(line, sizeof(line),
			"  evidence %u: frame %u draw %u, rect %u,%u %ux%u, pixels over %u (worst %u), depth %u (at %u,%u: GS %.4f native %.4f "
			"steps)",
			k + 1, m[0] >> 16, m[0] & 0xFFFFu, m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[10] & 0xFFFFu, m[10] >> 16,
			static_cast<double>(gz) * 4294967296.0, static_cast<double>(nz) * 4294967296.0);
		text += line;
		if (const auto it = s.info.find(m[0]); it != s.info.end())
		{
			const Info& i = it->second;
			std::snprintf(line, sizeof(line),
				"; %u tris, alpha %s (GS mode %u; TEST ate %u atst %u afail %u aref %u, alpha range %d-%d at the test, %d-%d "
				"final), blend %s, depth %s%s, zwe %u, persp %u, iip %u, passes %u%s%s, checks differ 0x%03x, vertices %s",
				i.tris, kModes[i.mode & 3], i.gs_mode, i.test_ate, i.test_atst, i.test_afail, i.test_aref, i.ate_amin, i.ate_amax,
				i.amin, i.amax, kBlends[i.blend & 3], kDepths[i.outcome & 7], (i.outcome & 0x80) ? "+tie" : "", i.zwe, i.persp,
				i.iip, i.npass, i.rt_cleared ? ", colour cleared" : "", i.ds_cleared ? ", depth cleared" : "", i.checks,
				kVertDiff[i.vert_diff & 15]);
			text += line;
			if (i.vert_diff >= 2 && i.vert_diff <= 7)
			{
				std::snprintf(line, sizeof(line), " (vertex %u of the draw, flat Z %u: GS Q %08X Z %u, native Q %08X Z %u)", i.vert_at,
					i.eq_z, i.gs_q, i.gs_z, i.nat_q, i.nat_z);
				text += line;
			}
		}
		text += "\n";
	}
	return text;
}

u32 pcsx2gs::native::Evidence(const char* base)
{
	const u32* r = Results();
	if (!r || !base || !*base)
		return 0;
	const u32 n = std::min<u32>(r[7], kSlots);
	std::vector<u8> gs, nat, diff;
	for (u32 k = 0; k < n; k++)
	{
		const u32* m = r + kMetaAt + k * kMetaWords;
		const u32 w = std::min(m[3], kSlotW), h = std::min(m[4], kSlotH);
		if (!w || !h)
			continue;
		const u32* px = r + kHeaderWords + static_cast<size_t>(k) * 2 * kSlotPixels;
		gs.resize(static_cast<size_t>(w) * h * 4);
		nat.resize(gs.size());
		diff.resize(gs.size());
		std::memcpy(gs.data(), px, gs.size());
		std::memcpy(nat.data(), px + kSlotPixels, nat.size());
		for (size_t i = 0; i < gs.size(); i += 4)
		{
			for (size_t c = 0; c < 3; c++)
				diff[i + c] = static_cast<u8>(std::min(255, std::abs(static_cast<int>(gs[i + c]) - static_cast<int>(nat[i + c])) * 16));
			diff[i + 3] = 255;
		}
		const std::string stem = std::string(base) + ".render." + std::to_string(k + 1);
		GSPng::Save(GSPng::RGBA_PNG, stem + ".gs.png", gs.data(), static_cast<int>(w), static_cast<int>(h), static_cast<int>(w * 4), 0);
		GSPng::Save(GSPng::RGBA_PNG, stem + ".native.png", nat.data(), static_cast<int>(w), static_cast<int>(h), static_cast<int>(w * 4), 0);
		GSPng::Save(GSPng::RGBA_PNG, stem + ".diff.png", diff.data(), static_cast<int>(w), static_cast<int>(h), static_cast<int>(w * 4), 0);
	}
	return n;
}

void pcsx2gs::native::Prepare(GSDeviceVK* dev)
{
	if (!EnsureDevice(dev) || !g_vulkan_shader_cache)
		return;
	// Warm the core native_draw.glsl pipelines used immediately on gameplay entry so first-draw
	// SPIR-V compilation does not stall frame 0.
	static constexpr u32 kWarmConfigs[][6] = {
		// {iip, persp, atst, blend, fog, tfx}
		{1, 1, 0, B_NONE, 0, 0},
		{1, 1, 0, B_NONE, 1, 0},
		{1, 1, 1, B_NONE, 0, 0},
		{1, 1, 1, B_NONE, 1, 0},
		{1, 1, 0, B_MIX,  0, 0},
		{1, 1, 0, B_MIX,  1, 0},
		{1, 1, 1, B_MIX,  1, 0},
		{1, 1, 0, B_ADD,  0, 0},
		{1, 1, 0, B_NONE, 1, 1},
		{1, 1, 0, B_MIX,  1, 1},
		{0, 1, 0, B_NONE, 0, 0},
		{0, 1, 0, B_MIX,  0, 0},
		{1, 0, 0, B_MIX,  0, 0},
		{1, 0, 0, B_ADD,  0, 0},
	};
	for (const auto& cfg : kWarmConfigs)
	{
		PipeKey k = {};
		k.iip = cfg[0];
		k.persp = cfg[1];
		k.atst = cfg[2];
		k.blend = cfg[3];
		k.fog = cfg[4];
		k.tfx = cfg[5];
		k.zwe = (cfg[3] == B_NONE) ? 1u : 0u;
		k.ztst = ZTST_GEQUAL;
		k.color = 1u;
		k.blend_const = (cfg[3] == B_MIX) ? 1u : 0u;
		k.rta = 0u;
		k.af = 0u;
		k.lod = 0u;
		(void)GetPipeline(k);
	}
}

void pcsx2gs::native::ReleaseDevice(GSDeviceVK* dev, bool gpu_idle)
{
	if (dev != s.dev || !dev)
		return;
	if (!gpu_idle)
	{
		// before the texture pool goes: the scratch copies back to it
		if (s.under)
			dev->Recycle(s.under);
		s.under = nullptr;
		if (s.scratch_rt)
			dev->Recycle(s.scratch_rt);
		if (s.scratch_ds)
			dev->Recycle(s.scratch_ds);
		s.scratch_rt = s.scratch_ds = nullptr;
		s.pending = false;
		return;
	}
	if (s.results_map)
	{
		vmaInvalidateAllocation(dev->GetAllocator(), s.results_alloc, 0, VK_WHOLE_SIZE);
		s.results_copy.assign(s.results_map, s.results_map + kResultsBytes / 4);
	}
	{
		// the pictures still on the GPU (idle now: all done), then the slots go
		std::lock_guard<std::mutex> lock(g_pic.m);
		PicCollect(~0ull); // the GPU is idle: every slot is done
		g_pic.pending.clear();
		DumpCollect(dev->GetAllocator(), ~0ull);
		if (s.pic_buf != VK_NULL_HANDLE)
			vmaDestroyBuffer(dev->GetAllocator(), s.pic_buf, s.pic_alloc);
		s.pic_buf = VK_NULL_HANDLE;
		s.pic_alloc = VK_NULL_HANDLE;
		s.pic_map = nullptr;
	}
	if (s.results != VK_NULL_HANDLE)
		vmaDestroyBuffer(dev->GetAllocator(), s.results, s.results_alloc);
	s.results = VK_NULL_HANDLE;
	s.results_alloc = VK_NULL_HANDLE;
	s.results_map = nullptr;
	DestroyObjects(dev->GetDevice());
	s.dev = nullptr;
	s.failed = false;
}
