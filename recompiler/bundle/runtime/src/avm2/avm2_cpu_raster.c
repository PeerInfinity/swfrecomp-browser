// AVM2 CPU shape rasterizer (T5) — see avm2_cpu_raster.h.
//
// Ported by COPY (never call) from action.c's rasterizeMovieClipToBitmap:
//   - INVERT_2D_AFFINE  (action.c:13314) — verbatim
//   - RASTER_TRI edge-coverage math (action.c:13354) — verbatim (pixel centres
//     at +0.5, sign-normalised barycentric, inside test w0,w1,w2 >= 0)
// The SOLID path reuses that coverage directly. The GRADIENT path reuses the
// coverage + barycentric-weight structure but replaces action.c's Drawing-API
// gradient math (raw +/-16384 twips space) with the shape_data convention the
// WGSL shader uses: the forward gradient matrix (uninv_mat_data) already bakes
// the [0,1] UV normalisation, so inverting its 2D affine and applying it to the
// shape-local vertex gives inv_pos.xy in [0,1] — exactly render_webgpu.c's
// vs_main. Ramp sampling, spread, and the focal formula mirror fs_main /
// sample_gradient (t*256-0.5 sampler phase). Timeline-shape ramps are stored
// sRGB-encoded (swf.cpp linearRgbLerp bakes linear->sRGB back), and the
// per-shape style never sets the is_linear_rgb bit, so NO linear->sRGB pass is
// applied here — matching the shader for timeline shapes.
//
// STORE PARITY (the tranche's central risk): final pixels are premultiplied via
// the SAME forward premul avm2_bitmap.c::premul() uses ((ch*a+127)/255), then
// source-over-blended, so BitmapData.getPixel (which un-premultiplies with
// Flash's brute-forced table) round-trips exactly. We do NOT use action.c's
// premultiplyAlpha.

#include <stdint.h>
#include <stddef.h>
#include <math.h>
#include <stdlib.h>

#include "avm2/avm2_cpu_raster.h"
#ifdef SWF_AVM2
#include <avm2/avm2_abc.h>
#include <zlib.h>
#endif

// Resident recompiler geometry tables, defined in the generated draws.c and
// linked into every build (both graphics and no-graphics — see verify_output.py
// DRAWS_ARRAY_NAMES). Read directly: NO_GRAPHICS builds have no render
// `context`, and the GPU dispatch reads the very same rows.
// Declared through libswf/generated_data.h so the in-browser graphics HOST
// (-DDYNAMIC_HOST, no generated code linked) sees them as pointers.
#include <libswf/generated_data.h>
GEN_EXTERN_SHAPE_DATA;            // {x_bits(float), y_bits(float), style_packed, style_index}
GEN_EXTERN_COLOR_DATA;            // {r,g,b,a} straight, 0..1
GEN_EXTERN_UNINV_MAT_DATA;        // 16 floats/gradient: forward UV[0,1]->twips (2D affine in 4x4)
GEN_EXTERN_GRADIENT_DATA;         // 256 rows/gradient: {r,g,b,a} u8, sRGB-encoded
// T6 (DefineMorphShape): END vertices paired 1:1 with the shape_data START
// range, and END solid-fill colours indexed by the high 16 bits of style_index.
GEN_EXTERN_MORPH_END_SHAPE_DATA;  // {x,y} twips, END positions
GEN_EXTERN_MORPH_END_COLOR_DATA;  // {r,g,b,a} straight 0..1, END colours

// …and the COMBINED tables those symbols become once a loaded child movie
// contributes geometry (ng_shared.c ng_buildMovieRenderTables). The generated
// symbol then names only the ROOT's PREFIX of the table, while the vertex
// offsets and style ids reaching this file are COMBINED-table indices
// (avm2_display.c resolve_shape_geom / ng_rebase_style_word) — so reading the
// symbol directly would be an out-of-bounds read, not merely a wrong one.
// Each accessor returns NULL when nothing was combined, in which case the
// generated symbol IS the whole table and every read is exactly what it was.
extern const uint32_t (*ng_combinedShapeData(void))[4];
extern const float (*ng_combinedColorData(void))[4];
extern const float (*ng_combinedMorphEndShapeData(void))[2];
extern const float (*ng_combinedMorphEndColorData(void))[4];
extern const uint8_t (*ng_combinedGradientData(void))[4];
extern const float* ng_combinedUninvMatData(void);

static inline const uint32_t (*cpu_shape_table(void))[4]
{
	const uint32_t (*t)[4] = ng_combinedShapeData();
	return t != NULL ? t : (const uint32_t (*)[4]) shape_data;
}
static inline const float (*cpu_color_table(void))[4]
{
	const float (*t)[4] = ng_combinedColorData();
	return t != NULL ? t : (const float (*)[4]) color_data;
}
static inline const float (*cpu_morph_end_shape_table(void))[2]
{
	const float (*t)[2] = ng_combinedMorphEndShapeData();
	return t != NULL ? t : (const float (*)[2]) morph_end_shape_data;
}
static inline const float (*cpu_morph_end_color_table(void))[4]
{
	const float (*t)[4] = ng_combinedMorphEndColorData();
	return t != NULL ? t : (const float (*)[4]) morph_end_color_data;
}
static inline const uint8_t (*cpu_gradient_table(void))[4]
{
	const uint8_t (*t)[4] = ng_combinedGradientData();
	return t != NULL ? t : (const uint8_t (*)[4]) gradient_data;
}
static inline const float* cpu_uninv_mat_table(void)
{
	const float* t = ng_combinedUninvMatData();
	return t != NULL ? t : (const float*) uninv_mat_data;
}

// ---------------------------------------------------------------------------
// Store helpers — must match avm2_bitmap.c premul()/blend_over() exactly.
// ---------------------------------------------------------------------------

// Flash forward premultiply with the TRUE source alpha (avm2_bitmap.c premul()
// with transparency=1). Its inverse is the FLASH_PREMUL_FACTOR table getPixel
// uses, so an opaque pixel round-trips identically.
static inline uint32_t cpu_premul(uint32_t c)
{
	uint32_t a = (c >> 24) & 0xFF;
	uint32_t r = (((c >> 16) & 0xFF) * a + 127) / 255;
	uint32_t g = (((c >>  8) & 0xFF) * a + 127) / 255;
	uint32_t b = (( c        & 0xFF) * a + 127) / 255;
	return (a << 24) | (r << 16) | (g << 8) | b;
}

// Premultiplied source-over (avm2_bitmap.c blend_over): src on top of dest.
static inline uint32_t cpu_blend_over(uint32_t dest, uint32_t src)
{
	uint32_t sa = (src >> 24) & 0xFF, inv = 255 - sa;
	uint32_t r = ((src >> 16) & 0xFF) + (((dest >> 16) & 0xFF) * inv) / 255;
	uint32_t g = ((src >>  8) & 0xFF) + (((dest >>  8) & 0xFF) * inv) / 255;
	uint32_t b = (( src        & 0xFF)) + ((( dest        & 0xFF)) * inv) / 255;
	uint32_t a = sa + (((dest >> 24) & 0xFF) * inv) / 255;
	if (r > 255) r = 255;
	if (g > 255) g = 255;
	if (b > 255) b = 255;
	if (a > 255) a = 255;
	return (a << 24) | (r << 16) | (g << 8) | b;
}

static inline uint32_t f2b(double x)
{
	if (x <= 0.0) return 0;
	if (x >= 1.0) return 255;
	return (uint32_t) (x * 255.0 + 0.5);
}

static inline float bits_to_f(uint32_t u)
{
	float f;
	__builtin_memcpy(&f, &u, sizeof(f));
	return f;
}

// ---------------------------------------------------------------------------
// Gradient shading — mirrors render_webgpu.c fs_main / sample_gradient exactly.
// ---------------------------------------------------------------------------

// apply_spread: 0 = pad (clamp), 1 = reflect (triangle wave), 2 = repeat (fract).
static inline double grad_spread(double t, uint32_t mode)
{
	if (mode == 1)
	{
		double p = t - 2.0 * floor(t / 2.0);
		return p <= 1.0 ? p : 2.0 - p;
	}
	if (mode == 2) return t - floor(t);
	if (t < 0.0) return 0.0;
	if (t > 1.0) return 1.0;
	return t;
}

// Sample ramp `row` at t in [0,1], matching the shader's hardware-sampler phase
// (u = t*256 - 0.5, clamp-to-edge, manual lerp along U). Returns straight ARGB.
static uint32_t grad_sample(uint32_t row, double t)
{
	if (t < 0.0) t = 0.0; else if (t > 1.0) t = 1.0;
	double u = t * 256.0 - 0.5;
	if (u < 0.0) u = 0.0; else if (u > 255.0) u = 255.0;
	int u0 = (int) floor(u);
	int u1 = u0 + 1; if (u1 > 255) u1 = 255;
	double f = u - (double) u0;
	const uint8_t (*grad)[4] = cpu_gradient_table();
	const uint8_t* c0 = grad[row * 256 + u0];
	const uint8_t* c1 = grad[row * 256 + u1];
	uint32_t r = (uint32_t) ((c0[0] * (1.0 - f) + c1[0] * f) + 0.5);
	uint32_t g = (uint32_t) ((c0[1] * (1.0 - f) + c1[1] * f) + 0.5);
	uint32_t b = (uint32_t) ((c0[2] * (1.0 - f) + c1[2] * f) + 0.5);
	uint32_t a = (uint32_t) ((c0[3] * (1.0 - f) + c1[3] * f) + 0.5);
	return (a << 24) | (r << 16) | (g << 8) | b;
}

// gradient parameter t from normalised UV (gu,gv in [0,1]) per fill type.
static double grad_t(uint32_t style_type, double gu, double gv,
                     double focal_z, uint32_t spread)
{
	if (style_type == 0x10)          // linear
		return grad_spread(gu, spread);
	if (style_type == 0x12)          // radial
	{
		double x = gu * 2.0 - 1.0, y = gv * 2.0 - 1.0;
		return grad_spread(sqrt(x * x + y * y), spread);
	}
	// focal (0x13) — Ruffle's focal formula (render_webgpu.c focal_radial_t;
	// Ruffle render/wgpu/shaders/gradient.wgsl find_t).
	double fx = focal_z;
	double ux = gu * 2.0 - 1.0, uy = gv * 2.0 - 1.0;
	double dx = fx - ux, dy = 0.0 - uy;
	double l = sqrt(dx * dx + dy * dy);
	if (l < 0.00001) return 0.0;
	dx /= l; dy /= l;
	double denom = sqrt(fmax(1.0 - fx * fx * dy * dy, 0.0)) + fx * dx;
	if (fabs(denom) < 0.00001) return 0.0;
	return grad_spread(l / denom, spread);
}

// ---------------------------------------------------------------------------
// Triangle coverage (ported verbatim from action.c RASTER_TRI). Calls back into
// a shader lambda per covered pixel. `solid_argb` non-zero-flag path avoids the
// per-pixel barycentric for the common solid/stroke case.
// ---------------------------------------------------------------------------

typedef struct {
	uint32_t* buf;
	int W, H;
	// gradient params (unused for solid)
	uint32_t style_type, style_id, spread;
	double focal_z, node_alpha;
	// inverted 2D affine (shape twips -> UV[0,1])
	double ia, ib, ic, id, itx, ity;
	// shape-local vertices (for gradient barycentric interp)
	double sx0, sy0, sx1, sy1, sx2, sy2;
	// solid colour (straight ARGB, node-alpha already applied)
	uint32_t solid_argb;
	int is_gradient;
	// Runtime gradient (T4): when `ramp` is non-NULL the gradient is shaded from
	// this 256*4 RGBA8 buffer instead of the static gradient_data row; inv2d is
	// pre-normalised (shape-local twips -> UV[0,1]); linear_out converts the
	// sampled linear ramp back to sRGB (linearRGB interpolation).
	const uint8_t* ramp;
	int linear_out;
	// Bitmap fill (0x40-0x43, s26 w2-tail-bitmap-draw). Straight RGBA8
	// texels; (ia..ity) map shape twips -> bitmap px.
	const uint8_t* bmp;
	int bmp_w, bmp_h, bmp_repeat, bmp_smooth;
	// Flash mipmap (s27 w2b-jpeg-refine): when > 0, `bmp` is the 2^bmp_mip
	// box-reduced level (cpu_bmp_mip_level), u/v are scaled by bmp_mip_scale
	// and the bilinear weights TRUNCATE (measured on gnash BitmapDataDraw).
	int bmp_mip;
	double bmp_mip_scale;
} RasterCtx;

// libswf/tag.c (declared in libswf/tag.h, which this TU does not include).
int ng_getBitmapByIndex(uint32_t idx, const uint8_t** out_pixels,
                        uint32_t* out_width, uint32_t* out_height);

#ifdef SWF_AVM2
// AVM2 embedded bitmap `i` (emission order = the recompiler's bitmap-fill style
// id) as straight RGBA. A zlib-DEFLATEd table entry (z_len != 0) is inflated
// once and cached for the run; the GPU static-bitmap upload (avm2_display.c
// avm2_render_init) and the CPU bitmap-fill arm below share the cache.
const uint8_t* avm2_cpu_raster_embedded_rgba(uint32_t i, uint32_t* out_w, uint32_t* out_h)
{
	static const uint8_t** s_px = NULL;
	static uint32_t s_n = 0;
	if (i >= avm2_generated_bitmap_count) return NULL;
	const Avm2BitmapData* eb = &avm2_generated_bitmaps[i];
	if (eb->rgba == NULL || eb->width == 0 || eb->height == 0) return NULL;
	*out_w = eb->width; *out_h = eb->height;
	if (eb->z_len == 0) return eb->rgba;
	if (s_n < avm2_generated_bitmap_count)
	{
		const uint8_t** grown = (const uint8_t**) realloc((void*) s_px,
			avm2_generated_bitmap_count * sizeof(*s_px));
		if (grown == NULL) return NULL;
		for (uint32_t k = s_n; k < avm2_generated_bitmap_count; k++) grown[k] = NULL;
		s_px = grown; s_n = avm2_generated_bitmap_count;
	}
	if (s_px[i] == NULL)
	{
		uLongf n = (uLongf) eb->width * eb->height * 4;
		uint8_t* d = (uint8_t*) malloc(n);
		if (d != NULL && uncompress(d, &n, eb->rgba, eb->z_len) != Z_OK)
		{ free(d); d = NULL; }
		s_px[i] = d;   // a failed inflate is retried next call (rare)
	}
	return s_px[i];
}
#endif

static inline uint32_t bmp_texel(const RasterCtx* R, int x, int y)
{
	if (R->bmp_repeat) {
		x %= R->bmp_w; if (x < 0) x += R->bmp_w;
		y %= R->bmp_h; if (y < 0) y += R->bmp_h;
	} else {
		if (x < 0) x = 0; if (x >= R->bmp_w) x = R->bmp_w - 1;
		if (y < 0) y = 0; if (y >= R->bmp_h) y = R->bmp_h - 1;
	}
	const uint8_t* p = R->bmp + ((size_t) y * R->bmp_w + x) * 4;
	return ((uint32_t) p[3] << 24) | ((uint32_t) p[0] << 16) | ((uint32_t) p[1] << 8) | p[2];
}

// Flash Player mipmaps a SMOOTHED bitmap that is drawn minified: it box-reduces
// the bitmap by 2 per level while both dimensions are even (Adobe: "use even
// dimensions, ideally powers of two, for mipmapping"), each channel the
// TRUNCATED mean of the 2x2 texels, and samples the chosen level bilinearly
// with truncating weights. Measured (s27 w2b-jpeg-refine) on
// from_gnash/misc-ming.all/BitmapDataDraw line 284: the 170x170 JPEG (IJG v7+
// Flash decode) drawn through a 0x40 fill at 1.25 x 2.5 texels/pixel reads
// 0x014400 in Flash Player 15 and 32 only as level 1 (85x85) + truncating
// bilinear; full-res bilinear gives 0x004600 / 0x014700, rounding variants
// 0x024401 / 0x034402. Level = floor(log2(max texels per pixel)), the GPU LOD
// rule, capped by the evenness chain. Cache: a few levels, keyed by the source
// texel pointer + size (timeline / embedded bitmaps live for the whole run).
#define CPU_BMP_MIP_CACHE 8
static const uint8_t* cpu_bmp_mip_level(const uint8_t* src, int w, int h, int level,
                                        int* out_w, int* out_h)
{
	static struct { const uint8_t* src; int w, h, level, ow, oh; uint8_t* px; } cache[CPU_BMP_MIP_CACHE];
	static int next = 0;
	for (int i = 0; i < CPU_BMP_MIP_CACHE; i++)
		if (cache[i].px != NULL && cache[i].src == src && cache[i].w == w && cache[i].h == h
		    && cache[i].level == level)
		{ *out_w = cache[i].ow; *out_h = cache[i].oh; return cache[i].px; }
	const uint8_t* cur = src;
	uint8_t* owned = NULL;
	int cw = w, ch = h;
	for (int l = 0; l < level; l++)
	{
		int nw = cw / 2, nh = ch / 2;
		uint8_t* d = (uint8_t*) malloc((size_t) nw * nh * 4);
		if (d == NULL) { free(owned); return NULL; }
		for (int y = 0; y < nh; y++)
			for (int x = 0; x < nw; x++)
			{
				const uint8_t* a = cur + ((size_t) (2 * y) * cw + 2 * x) * 4;
				const uint8_t* b = a + (size_t) cw * 4;
				uint8_t* o = d + ((size_t) y * nw + x) * 4;
				for (int k = 0; k < 4; k++)
					o[k] = (uint8_t) ((a[k] + a[4 + k] + b[k] + b[4 + k]) >> 2);
			}
		free(owned);
		owned = d; cur = d; cw = nw; ch = nh;
	}
	int slot = next; next = (next + 1) % CPU_BMP_MIP_CACHE;
	free(cache[slot].px);
	cache[slot].src = src; cache[slot].w = w; cache[slot].h = h; cache[slot].level = level;
	cache[slot].ow = cw; cache[slot].oh = ch; cache[slot].px = owned;
	*out_w = cw; *out_h = ch;
	return owned;
}

// Pick the Flash mip level for a smoothed bitmap fill and swap it into R.
// (ja,jb,jc,jd): d(u,v)/d(device x,y) in source texels.
static void cpu_bmp_apply_mip(RasterCtx* R, double ja, double jb, double jc, double jd)
{
	R->bmp_mip = 0; R->bmp_mip_scale = 1.0;
	if (!R->bmp_smooth) return;
	double lx = sqrt(ja * ja + jb * jb), ly = sqrt(jc * jc + jd * jd);
	double m = lx > ly ? lx : ly;
	if (!(m >= 2.0)) return;
	int level = 0, w = R->bmp_w, h = R->bmp_h;
	while (m >= 2.0 && (w & 1) == 0 && (h & 1) == 0 && w >= 2 && h >= 2)
	{ level++; m *= 0.5; w >>= 1; h >>= 1; }
	if (level == 0) return;
	int ow, oh;
	const uint8_t* px = cpu_bmp_mip_level(R->bmp, R->bmp_w, R->bmp_h, level, &ow, &oh);
	if (px == NULL) return;
	R->bmp = px; R->bmp_w = ow; R->bmp_h = oh;
	R->bmp_mip = level; R->bmp_mip_scale = 1.0 / (double) (1 << level);
}

static uint32_t bmp_sample(const RasterCtx* R, double u, double v)
{
	uint32_t c;
	if (R->bmp_mip > 0) { u *= R->bmp_mip_scale; v *= R->bmp_mip_scale; }
	if (!R->bmp_smooth) {
		// Nearest: a pixel centre on (or within float noise of) a texel
		// boundary takes the UPPER texel (floor of the exact coordinate), as
		// Flash Player does. avm2/pixelbender_dithering (y scale exactly 1.5
		// px/texel, so every third row is a tie) against its Flash Player
		// golden (upstream 5128d3943, limit 32500): ties-to-lower 34301
		// outliers, exact floor 9416, ties-to-upper 9413. (s26 chose
		// ties-to-lower against the old Ruffle-made golden, 8614 vs 20153:
		// Ruffle's GPU nearest sampler rounds these ties down; Flash doesn't.)
		c = bmp_texel(R, (int) floor(u + 1e-6), (int) floor(v + 1e-6));
	} else {
		double fu = u - 0.5, fv = v - 0.5;
		int x0 = (int) floor(fu), y0 = (int) floor(fv);
		double tx = fu - x0, ty = fv - y0;
		uint32_t q[4] = { bmp_texel(R, x0, y0), bmp_texel(R, x0 + 1, y0),
		                  bmp_texel(R, x0, y0 + 1), bmp_texel(R, x0 + 1, y0 + 1) };
		double acc[4] = { 0, 0, 0, 0 };
		double wq[4] = { (1 - tx) * (1 - ty), tx * (1 - ty), (1 - tx) * ty, tx * ty };
		for (int k = 0; k < 4; k++)
			for (int ch = 0; ch < 4; ch++)
				acc[ch] += wq[k] * (double) ((q[k] >> (24 - 8 * ch)) & 0xFF);
		c = 0;
		double rnd = R->bmp_mip > 0 ? 0.0 : 0.5;
		for (int ch = 0; ch < 4; ch++) {
			uint32_t b = (uint32_t) (acc[ch] + rnd); if (b > 255) b = 255;
			c |= b << (24 - 8 * ch);
		}
	}
	if (R->node_alpha < 0.999) {
		uint32_t sa = (uint32_t) (((c >> 24) & 0xFF) * R->node_alpha + 0.5);
		c = (c & 0x00FFFFFFu) | (sa << 24);
	}
	return c;
}

// sRGB EOTF^-1 for linearRGB gradient output (mirror render_webgpu.c fs_main).
static inline double cpu_linear_to_srgb(double c)
{
	if (c <= 0.0031308) return c * 12.92;
	return 1.055 * pow(c, 1.0 / 2.4) - 0.055;
}

// Sample a runtime 256-row RGBA8 ramp at t in [0,1] (hardware-sampler phase,
// clamp-to-edge, manual lerp), optionally converting linear->sRGB. Straight ARGB.
static uint32_t grad_sample_ramp(const uint8_t* ramp, double t, int linear_out)
{
	if (t < 0.0) t = 0.0; else if (t > 1.0) t = 1.0;
	double u = t * 256.0 - 0.5;
	if (u < 0.0) u = 0.0; else if (u > 255.0) u = 255.0;
	int u0 = (int) floor(u), u1 = u0 + 1; if (u1 > 255) u1 = 255;
	double f = u - (double) u0;
	const uint8_t* c0 = ramp + u0 * 4;
	const uint8_t* c1 = ramp + u1 * 4;
	double r = c0[0] * (1.0 - f) + c1[0] * f;
	double g = c0[1] * (1.0 - f) + c1[1] * f;
	double b = c0[2] * (1.0 - f) + c1[2] * f;
	double a = c0[3] * (1.0 - f) + c1[3] * f;
	if (linear_out)
	{
		r = cpu_linear_to_srgb(r / 255.0) * 255.0;
		g = cpu_linear_to_srgb(g / 255.0) * 255.0;
		b = cpu_linear_to_srgb(b / 255.0) * 255.0;
	}
	uint32_t ri = (uint32_t) (r + 0.5), gi = (uint32_t) (g + 0.5);
	uint32_t bi = (uint32_t) (b + 0.5), ai = (uint32_t) (a + 0.5);
	if (ri > 255) ri = 255; if (gi > 255) gi = 255;
	if (bi > 255) bi = 255; if (ai > 255) ai = 255;
	return (ai << 24) | (ri << 16) | (gi << 8) | bi;
}

// ---------------------------------------------------------------------------
// 4x-sample anti-aliasing for BitmapData.draw().
//
// Flash anti-aliases a vector draw() even at stage quality LOW (the
// from_shumway/acid/acid-bitmap-draw_quality_{high,low} goldens are
// md5-identical, and Ruffle marks `_low` known_failure for exactly this).
// Ruffle's draw() goes through its GPU pipeline at 4x MSAA, so this is a CPU
// MSAA: each entry point (one shape / one Graphics fill or stroke path / one
// morph) rasterises into a 4-sample plane covering its own bounding box,
// seeded from the target, and resolves it back once. Coverage is decided per
// sample at the standard Vulkan/D3D 4x positions (the same table the Stage3D
// CPU rasteriser uses, avm2_stage3d.c S3D_SAMPLE_XY); shading stays at the
// pixel centre, as a GPU does without sample-rate shading. Per-call planes keep
// triangles of ONE shape seamless (no conflation across its own tessellation),
// while separate shapes composite one after another, as Flash's do.
// Off by default: only bd_draw turns it on, so the AVM2_CPU_DUMP frame path
// and every other caller are byte-unchanged.
// ---------------------------------------------------------------------------

static int g_cpu_aa = 0;

int avm2_cpu_raster_set_aa(int on)
{
	int prev = g_cpu_aa;
	g_cpu_aa = on != 0;
	return prev;
}

static const double CPU_AA_XY[4][2] = {
	{ 0.375, 0.125 }, { 0.875, 0.375 },
	{ 0.125, 0.625 }, { 0.625, 0.875 },
};

// The open sample plane: (sw x sh x 4) premultiplied samples whose (0,0) is
// target pixel (sx_org, sy_org) of `buf`. raster_tri routes into it when its
// target is `buf`.
static struct {
	uint32_t* samples;
	uint32_t* buf;
	int W, sx_org, sy_org, sw, sh;
} g_aa_plane;

// Open the sample plane for device-pixel bounds [x0,x1) x [y0,y1) (clamped to
// the target). Leaves it closed (aliased path) when AA is off, the box is
// empty, or the allocation fails.
static void cpu_aa_begin(uint32_t* buf, int W, int H,
                         double x0, double y0, double x1, double y1)
{
	g_aa_plane.samples = NULL;
	if (!g_cpu_aa) return;
	// Clamp in double first: a huge or non-finite transform must not reach an
	// int conversion (NaN fails every comparison and is caught by the last test).
	if (x0 < 0.0) x0 = 0.0;
	if (y0 < 0.0) y0 = 0.0;
	if (x1 > (double) W) x1 = (double) W;
	if (y1 > (double) H) y1 = (double) H;
	if (!(x1 > x0 && y1 > y0)) return;
	int ix0 = (int) floor(x0), iy0 = (int) floor(y0);
	int ix1 = (int) ceil(x1), iy1 = (int) ceil(y1);
	if (ix1 <= ix0 || iy1 <= iy0) return;
	int sw = ix1 - ix0, sh = iy1 - iy0;
	uint32_t* p = (uint32_t*) malloc((size_t) sw * (size_t) sh * 4 * sizeof(uint32_t));
	if (p == NULL) return;
	for (int y = 0; y < sh; y++)
	{
		const uint32_t* row = buf + (size_t) (iy0 + y) * W + ix0;
		uint32_t* srow = p + (size_t) y * sw * 4;
		for (int x = 0; x < sw; x++)
			srow[4 * x] = srow[4 * x + 1] = srow[4 * x + 2] = srow[4 * x + 3] = row[x];
	}
	g_aa_plane.samples = p;
	g_aa_plane.buf = buf;
	g_aa_plane.W = W;
	g_aa_plane.sx_org = ix0;
	g_aa_plane.sy_org = iy0;
	g_aa_plane.sw = sw;
	g_aa_plane.sh = sh;
}

// Resolve: per channel, the rounded mean of the 4 samples. A pixel no triangle
// touched has 4 equal samples, so it is written back unchanged.
static void cpu_aa_end(void)
{
	if (g_aa_plane.samples == NULL) return;
	for (int y = 0; y < g_aa_plane.sh; y++)
	{
		uint32_t* row = g_aa_plane.buf + (size_t) (g_aa_plane.sy_org + y) * g_aa_plane.W
		              + g_aa_plane.sx_org;
		const uint32_t* srow = g_aa_plane.samples + (size_t) y * g_aa_plane.sw * 4;
		for (int x = 0; x < g_aa_plane.sw; x++)
		{
			const uint32_t* q = srow + 4 * x;
			if (q[0] == q[1] && q[0] == q[2] && q[0] == q[3])
			{
				row[x] = q[0];
				continue;
			}
			uint32_t out = 0;
			for (int sh = 0; sh < 32; sh += 8)
			{
				uint32_t sum = ((q[0] >> sh) & 0xFF) + ((q[1] >> sh) & 0xFF)
				             + ((q[2] >> sh) & 0xFF) + ((q[3] >> sh) & 0xFF);
				out |= ((sum + 2) >> 2) << sh;
			}
			row[x] = out;
		}
	}
	free(g_aa_plane.samples);
	g_aa_plane.samples = NULL;
}

static inline void cpu_aa_grow_pt(double b[4], double x, double y)
{
	if (x < b[0]) b[0] = x;
	if (y < b[1]) b[1] = y;
	if (x > b[2]) b[2] = x;
	if (y > b[3]) b[3] = y;
}

// Edge ownership for a sample exactly ON an edge: the edge vector (in the
// sign-normalised winding) decides, antisymmetrically, so of two triangles
// sharing an edge exactly one covers the sample — no double blend of a
// translucent fill along its own tessellation.
static inline int cpu_aa_edge_owns(double ex, double ey)
{
	return ey > 0.0 || (ey == 0.0 && ex > 0.0);
}

// Direct3D/Vulkan top-left rule for the single-sample path, in the
// sgn-normalised (screen-clockwise) winding: left edges run upward (ey < 0),
// top edges run rightward (ey == 0, ex > 0).
static inline int cpu_tl_edge_owns(double ex, double ey)
{
	return ey < 0.0 || (ey == 0.0 && ex > 0.0);
}

static void raster_tri_aa(RasterCtx* R,
                          double ax, double ay, double bx, double by,
                          double cx, double cy)
{
	double tx_min = ax < bx ? ax : bx; if (cx < tx_min) tx_min = cx;
	double tx_max = ax > bx ? ax : bx; if (cx > tx_max) tx_max = cx;
	double ty_min = ay < by ? ay : by; if (cy < ty_min) ty_min = cy;
	double ty_max = ay > by ? ay : by; if (cy > ty_max) ty_max = cy;
	int ox = g_aa_plane.sx_org, oy = g_aa_plane.sy_org, sw = g_aa_plane.sw;
	double pxmax = (double) (ox + sw - 1), pymax = (double) (oy + g_aa_plane.sh - 1);
	tx_min = fmax(floor(tx_min) - 1.0, (double) ox);
	ty_min = fmax(floor(ty_min) - 1.0, (double) oy);
	tx_max = fmin(ceil(tx_max), pxmax);
	ty_max = fmin(ceil(ty_max), pymax);
	if (!(tx_max >= tx_min && ty_max >= ty_min)) return;
	int xlo = (int) tx_min, xhi = (int) tx_max;
	int ylo = (int) ty_min, yhi = (int) ty_max;
	double sgnd = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
	if (sgnd == 0.0) return;
	double abs_area = sgnd > 0 ? sgnd : -sgnd;
	double sgn = sgnd > 0 ? 1.0 : -1.0;
	double inv_area = 1.0 / abs_area;
	int own0 = cpu_aa_edge_owns((bx - ax) * sgn, (by - ay) * sgn);
	int own1 = cpu_aa_edge_owns((cx - bx) * sgn, (cy - by) * sgn);
	int own2 = cpu_aa_edge_owns((ax - cx) * sgn, (ay - cy) * sgn);

	for (int py = ylo; py <= yhi; py++)
	{
		uint32_t* srow = g_aa_plane.samples + (size_t) (py - oy) * sw * 4;
		for (int px = xlo; px <= xhi; px++)
		{
			int mask = 0;
			for (int s = 0; s < 4; s++)
			{
				double qx = (double) px + CPU_AA_XY[s][0];
				double qy = (double) py + CPU_AA_XY[s][1];
				double w0 = ((bx - ax) * (qy - ay) - (by - ay) * (qx - ax)) * sgn;
				double w1 = ((cx - bx) * (qy - by) - (cy - by) * (qx - bx)) * sgn;
				double w2 = ((ax - cx) * (qy - cy) - (ay - cy) * (qx - cx)) * sgn;
				if (w0 < 0 || w1 < 0 || w2 < 0) continue;
				if ((w0 == 0 && !own0) || (w1 == 0 && !own1) || (w2 == 0 && !own2))
					continue;
				mask |= 1 << s;
			}
			if (mask == 0) continue;

			uint32_t straight;
			if (R->bmp != NULL)
			{
				double qx = (double) px + 0.5, qy = (double) py + 0.5;
				double w0 = ((bx - ax) * (qy - ay) - (by - ay) * (qx - ax)) * sgn;
				double w1 = ((cx - bx) * (qy - by) - (cy - by) * (qx - bx)) * sgn;
				double w2 = ((ax - cx) * (qy - cy) - (ay - cy) * (qx - cx)) * sgn;
				double aA = w1 * inv_area, aB = w2 * inv_area, aC = w0 * inv_area;
				double sx = aA * R->sx0 + aB * R->sx1 + aC * R->sx2;
				double sy = aA * R->sy0 + aB * R->sy1 + aC * R->sy2;
				straight = bmp_sample(R, R->ia * sx + R->ic * sy + R->itx,
				                      R->ib * sx + R->id * sy + R->ity);
			}
			else if (!R->is_gradient)
				straight = R->solid_argb;
			else
			{
				// Shaded once at the pixel centre (extrapolated when the centre
				// is outside the triangle), as the GPU's per-pixel fragment is.
				double qx = (double) px + 0.5, qy = (double) py + 0.5;
				double w0 = ((bx - ax) * (qy - ay) - (by - ay) * (qx - ax)) * sgn;
				double w1 = ((cx - bx) * (qy - by) - (cy - by) * (qx - bx)) * sgn;
				double w2 = ((ax - cx) * (qy - cy) - (ay - cy) * (qx - cx)) * sgn;
				double aA = w1 * inv_area, aB = w2 * inv_area, aC = w0 * inv_area;
				double sx = aA * R->sx0 + aB * R->sx1 + aC * R->sx2;
				double sy = aA * R->sy0 + aB * R->sy1 + aC * R->sy2;
				double gu = R->ia * sx + R->ic * sy + R->itx;
				double gv = R->ib * sx + R->id * sy + R->ity;
				double t = grad_t(R->style_type, gu, gv, R->focal_z, R->spread);
				uint32_t sampled = R->ramp != NULL
					? grad_sample_ramp(R->ramp, t, R->linear_out)
					: grad_sample(R->style_id, t);
				if (R->node_alpha < 0.999)
				{
					uint32_t sa = (uint32_t) (((sampled >> 24) & 0xFF)
					                          * R->node_alpha + 0.5);
					sampled = (sampled & 0x00FFFFFFu) | (sa << 24);
				}
				straight = sampled;
			}
			uint32_t pm = cpu_premul(straight);
			uint32_t* q = srow + (size_t) (px - ox) * 4;
			for (int s = 0; s < 4; s++)
				if (mask & (1 << s)) q[s] = cpu_blend_over(q[s], pm);
		}
	}
}

static void raster_tri(RasterCtx* R,
                       double ax, double ay, double bx, double by,
                       double cx, double cy)
{
	if (g_aa_plane.samples != NULL && g_aa_plane.buf == R->buf)
	{
		raster_tri_aa(R, ax, ay, bx, by, cx, cy);
		return;
	}
	uint32_t* buf = R->buf;
	int W = R->W, H = R->H;
	double tx_min = ax < bx ? ax : bx; if (cx < tx_min) tx_min = cx;
	double tx_max = ax > bx ? ax : bx; if (cx > tx_max) tx_max = cx;
	double ty_min = ay < by ? ay : by; if (cy < ty_min) ty_min = cy;
	double ty_max = ay > by ? ay : by; if (cy > ty_max) ty_max = cy;
	int xlo = (int) floor(tx_min - 0.5); if (xlo < 0) xlo = 0;
	int xhi = (int) ceil (tx_max - 0.5); if (xhi > W - 1) xhi = W - 1;
	int ylo = (int) floor(ty_min - 0.5); if (ylo < 0) ylo = 0;
	int yhi = (int) ceil (ty_max - 0.5); if (yhi > H - 1) yhi = H - 1;
	if (xhi < xlo || yhi < ylo) return;
	double sgnd = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
	if (sgnd == 0.0) return;
	double abs_area = sgnd > 0 ? sgnd : -sgnd;
	double sgn = sgnd > 0 ? 1.0 : -1.0;
	double inv_area = 1.0 / abs_area;
	// Same top-left ownership as raster_tri_aa / the GPU: a pixel centre
	// exactly on an edge belongs to one of the two triangles sharing it.
	int own0 = cpu_tl_edge_owns((bx - ax) * sgn, (by - ay) * sgn);
	int own1 = cpu_tl_edge_owns((cx - bx) * sgn, (cy - by) * sgn);
	int own2 = cpu_tl_edge_owns((ax - cx) * sgn, (ay - cy) * sgn);

	for (int py = ylo; py <= yhi; py++)
	{
		double qy = (double) py + 0.5;
		uint32_t* row = buf + (size_t) py * W;
		for (int px = xlo; px <= xhi; px++)
		{
			double qx = (double) px + 0.5;
			double w0 = ((bx - ax) * (qy - ay) - (by - ay) * (qx - ax)) * sgn;
			double w1 = ((cx - bx) * (qy - by) - (cy - by) * (qx - bx)) * sgn;
			double w2 = ((ax - cx) * (qy - cy) - (ay - cy) * (qx - cx)) * sgn;
			if (w0 < 0 || w1 < 0 || w2 < 0) continue;
			if ((w0 == 0 && !own0) || (w1 == 0 && !own1) || (w2 == 0 && !own2))
				continue;

			uint32_t straight;
			if (R->bmp != NULL)
			{
				double aA = w1 * inv_area, aB = w2 * inv_area, aC = w0 * inv_area;
				double sx = aA * R->sx0 + aB * R->sx1 + aC * R->sx2;
				double sy = aA * R->sy0 + aB * R->sy1 + aC * R->sy2;
				straight = bmp_sample(R, R->ia * sx + R->ic * sy + R->itx,
				                      R->ib * sx + R->id * sy + R->ity);
			}
			else if (!R->is_gradient)
			{
				straight = R->solid_argb;
			}
			else
			{
				// Barycentric: alphaA = w1, alphaB = w2, alphaC = w0 (action.c
				// RASTER_TRI_GRADIENT ordering). Interpolate shape-local coords,
				// map through the inverted gradient matrix to UV[0,1].
				double aA = w1 * inv_area, aB = w2 * inv_area, aC = w0 * inv_area;
				double sx = aA * R->sx0 + aB * R->sx1 + aC * R->sx2;
				double sy = aA * R->sy0 + aB * R->sy1 + aC * R->sy2;
				double gu = R->ia * sx + R->ic * sy + R->itx;
				double gv = R->ib * sx + R->id * sy + R->ity;
				double t = grad_t(R->style_type, gu, gv, R->focal_z, R->spread);
				uint32_t sampled = R->ramp != NULL
					? grad_sample_ramp(R->ramp, t, R->linear_out)
					: grad_sample(R->style_id, t);
				if (R->node_alpha < 0.999)
				{
					uint32_t sa = (uint32_t) (((sampled >> 24) & 0xFF)
					                          * R->node_alpha + 0.5);
					sampled = (sampled & 0x00FFFFFFu) | (sa << 24);
				}
				straight = sampled;
			}
			row[px] = cpu_blend_over(row[px], cpu_premul(straight));
		}
	}
}

// ---------------------------------------------------------------------------
// Entry point.
// ---------------------------------------------------------------------------
void avm2_cpu_raster_shape(uint32_t* buf, int W, int H, int transparent,
                           uint32_t vert_offset, uint32_t vert_count,
                           double wa, double wb, double wc, double wd,
                           double wtx, double wty, double node_alpha)
{
	(void) transparent;  // blending uses true source alpha; see header note.
	if (buf == NULL || W <= 0 || H <= 0 || vert_count < 3) return;
	if (node_alpha <= 0.0) return;

	const uint32_t (*sd)[4] = cpu_shape_table();
	const float (*cd)[4] = cpu_color_table();
	if (g_cpu_aa)
	{
		double bb[4] = { 1e30, 1e30, -1e30, -1e30 };
		for (uint32_t j = vert_offset; j < vert_offset + vert_count; j++)
		{
			double x = (double) bits_to_f(sd[j][0]), y = (double) bits_to_f(sd[j][1]);
			double d[2] = { (wa * x + wc * y + wtx) / 20.0, (wb * x + wd * y + wty) / 20.0 };
			cpu_aa_grow_pt(bb, d[0], d[1]);
		}
		cpu_aa_begin(buf, W, H, bb[0] - 1.0, bb[1] - 1.0, bb[2] + 1.0, bb[3] + 1.0);
	}
	for (uint32_t t = 0; t + 3 <= vert_count; t += 3)
	{
		uint32_t i0 = vert_offset + t;
		uint32_t style_packed = sd[i0][2];
		uint32_t style_index  = sd[i0][3];
		uint32_t style_type   = style_packed & 0xFFu;

		// Solid (0x00, incl. strokes), gradients (0x10/0x12/0x13) and bitmap
		// fills (0x40-0x43); anything else is skipped.
		int is_grad = ((style_type & 0xF0u) == 0x10u);
		int is_bmp = ((style_type & 0xF0u) == 0x40u);
		if (style_type != 0x00u && !is_grad && !is_bmp) continue;

		// Shape-local twips vertices.
		double sx[3], sy[3], dX[3], dY[3];
		for (int k = 0; k < 3; k++)
		{
			uint32_t j = i0 + (uint32_t) k;
			sx[k] = (double) bits_to_f(sd[j][0]);
			sy[k] = (double) bits_to_f(sd[j][1]);
			// world (local twips -> target twips), then /20 -> device pixels.
			dX[k] = (wa * sx[k] + wc * sy[k] + wtx) / 20.0;
			dY[k] = (wb * sx[k] + wd * sy[k] + wty) / 20.0;
		}

		RasterCtx R;
		R.buf = buf; R.W = W; R.H = H;
		R.node_alpha = node_alpha;
		R.ramp = NULL; R.linear_out = 0;   // static path: use gradient_data row
		R.bmp = NULL; R.bmp_mip = 0;

		if (is_bmp)
		{
			uint32_t bid = style_index & 0xFFFFu;
			uint32_t mid = (style_index >> 16) & 0xFFFFu;
			const uint8_t* bp; uint32_t bw, bh;
			int _ok = ng_getBitmapByIndex(bid, &bp, &bw, &bh);
#ifdef SWF_AVM2
			// AVM2 never runs defineBitmap: the style id indexes the
			// embedded-bitmap table in emission order. Root movie only --
			// resolve_shape_geom keeps a loaded child's bitmap-fill shapes
			// (movie-local ids) out of the walk.
			if (!_ok)
			{
				bp = avm2_cpu_raster_embedded_rgba(bid, &bw, &bh);
				_ok = bp != NULL;
			}
#endif
			if (!_ok || bw == 0 || bh == 0) continue;
			R.bmp = bp; R.bmp_w = (int) bw; R.bmp_h = (int) bh;
			R.bmp_repeat = (style_type == 0x40u || style_type == 0x42u);
			R.bmp_smooth = (style_type == 0x40u || style_type == 0x41u);
			R.is_gradient = 0;
			R.sx0 = sx[0]; R.sy0 = sy[0];
			R.sx1 = sx[1]; R.sy1 = sy[1];
			R.sx2 = sx[2]; R.sy2 = sy[2];
			const float* m = cpu_uninv_mat_table() + (size_t) mid * 16;
			double _ia = m[0], _ib = m[1], _ic = m[4], _id = m[5];
			double _itx = m[12], _ity = m[13];
			double _det = _ia * _id - _ib * _ic;
			if (_det == 0.0) continue;
			double _inv = 1.0 / _det;
			R.ia =  _id * _inv;  R.ib = -_ib * _inv;
			R.ic = -_ic * _inv;  R.id =  _ia * _inv;
			R.itx = (_ic * _ity - _id * _itx) * _inv;
			R.ity = (_ib * _itx - _ia * _ity) * _inv;
			// texels per device pixel: B (bitmap<-shape) * 20 * inv(W).
			{
				double wdet = wa * wd - wb * wc;
				R.bmp_mip = 0; R.bmp_mip_scale = 1.0;
				if (wdet != 0.0)
				{
					double k = 20.0 / wdet;
					double sxx = wd * k, sxy = -wb * k, syx = -wc * k, syy = wa * k;
					cpu_bmp_apply_mip(&R, R.ia * sxx + R.ic * sxy, R.ib * sxx + R.id * sxy,
					                  R.ia * syx + R.ic * syy, R.ib * syx + R.id * syy);
				}
			}
			raster_tri(&R, dX[0], dY[0], dX[1], dY[1], dX[2], dY[2]);
			continue;
		}

		if (!is_grad)
		{
			uint32_t id = style_index & 0xFFFFu;
			double r = cd[id][0], g = cd[id][1];
			double b = cd[id][2], a = cd[id][3] * node_alpha;
			R.is_gradient = 0;
			R.solid_argb = (f2b(a) << 24) | (f2b(r) << 16) | (f2b(g) << 8) | f2b(b);
			raster_tri(&R, dX[0], dY[0], dX[1], dY[1], dX[2], dY[2]);
			continue;
		}

		// Gradient.
		uint32_t id = style_index & 0xFFFFu;
		uint32_t style_upper = (style_index >> 16) & 0xFFFFu;
		R.is_gradient = 1;
		R.style_type = style_type;
		R.style_id = id;
		R.spread = (style_packed >> 8) & 0x3u;
		R.focal_z = (style_type == 0x13u)
		            ? ((double) style_upper - 32768.0) / 16384.0 : 0.0;
		R.sx0 = sx[0]; R.sy0 = sy[0];
		R.sx1 = sx[1]; R.sy1 = sy[1];
		R.sx2 = sx[2]; R.sy2 = sy[2];

		// INVERT_2D_AFFINE(uninv_mat_data + id*16) — verbatim from action.c.
		const float* m = cpu_uninv_mat_table() + (size_t) id * 16;
		double _ia = m[0],  _ib = m[1];
		double _ic = m[4],  _id = m[5];
		double _itx = m[12], _ity = m[13];
		double _det = _ia * _id - _ib * _ic;
		if (_det == 0.0)
		{
			R.ia = R.ib = R.ic = R.id = R.itx = R.ity = 0.0;
		}
		else
		{
			double _inv = 1.0 / _det;
			R.ia =  _id * _inv;  R.ib = -_ib * _inv;
			R.ic = -_ic * _inv;  R.id =  _ia * _inv;
			R.itx = (_ic * _ity - _id * _itx) * _inv;
			R.ity = (_ib * _itx - _ia * _ity) * _inv;
		}
		raster_tri(&R, dX[0], dY[0], dX[1], dY[1], dX[2], dY[2]);
	}
	cpu_aa_end();
}

// T4 Part B — rasterize an explicit runtime triangle list with a fill
// descriptor (see avm2_cpu_raster.h). Solid or runtime-ramp gradient; reuses the
// shared raster_tri coverage + shading.
void avm2_cpu_raster_tris(uint32_t* buf, int W, int H, int transparent,
                          const float* xy_twips, uint32_t vert_count,
                          const Avm2GfxFill* fill,
                          double wa, double wb, double wc, double wd,
                          double wtx, double wty, double node_alpha)
{
	(void) transparent;
	if (buf == NULL || W <= 0 || H <= 0 || xy_twips == NULL || fill == NULL) return;
	if (vert_count < 3 || node_alpha <= 0.0) return;

	RasterCtx R;
	R.buf = buf; R.W = W; R.H = H;
	R.node_alpha = node_alpha;
	R.ramp = NULL; R.linear_out = 0; R.bmp = NULL; R.bmp_mip = 0;

	if (fill->kind == 2)
	{
		R.is_gradient = 1;
		R.style_type = fill->grad_type;
		R.style_id = 0;
		R.spread = fill->spread;
		R.focal_z = (fill->grad_type == 0x13) ? fill->focal : 0.0;
		R.ramp = fill->ramp;
		R.linear_out = fill->interp == 1;
		R.ia = fill->inv2d[0]; R.ib = fill->inv2d[1];
		R.ic = fill->inv2d[2]; R.id = fill->inv2d[3];
		R.itx = fill->inv2d[4]; R.ity = fill->inv2d[5];
	}
	else
	{
		double a = (double) fill->a * node_alpha;
		R.is_gradient = 0;
		R.solid_argb = (f2b(a) << 24) | (f2b(fill->r) << 16)
		             | (f2b(fill->g) << 8) | f2b(fill->b);
	}

	if (g_cpu_aa)
	{
		double bb[4] = { 1e30, 1e30, -1e30, -1e30 };
		for (uint32_t j = 0; j < vert_count; j++)
		{
			double x = xy_twips[j * 2], y = xy_twips[j * 2 + 1];
			cpu_aa_grow_pt(bb, (wa * x + wc * y + wtx) / 20.0, (wb * x + wd * y + wty) / 20.0);
		}
		cpu_aa_begin(buf, W, H, bb[0] - 1.0, bb[1] - 1.0, bb[2] + 1.0, bb[3] + 1.0);
	}
	for (uint32_t t = 0; t + 3 <= vert_count; t += 3)
	{
		double sx[3], sy[3], dX[3], dY[3];
		for (int k = 0; k < 3; k++)
		{
			sx[k] = xy_twips[(t + k) * 2];
			sy[k] = xy_twips[(t + k) * 2 + 1];
			dX[k] = (wa * sx[k] + wc * sy[k] + wtx) / 20.0;
			dY[k] = (wb * sx[k] + wd * sy[k] + wty) / 20.0;
		}
		if (R.is_gradient)
		{
			R.sx0 = sx[0]; R.sy0 = sy[0]; R.sx1 = sx[1]; R.sy1 = sy[1];
			R.sx2 = sx[2]; R.sy2 = sy[2];
		}
		raster_tri(&R, dX[0], dY[0], dX[1], dY[1], dX[2], dY[2]);
	}
	cpu_aa_end();
}

// T6 — rasterize a DefineMorphShape at placement `ratio` (0..1). Each START
// vertex (shape_data[vert_offset + n]) is paired 1:1 with its END vertex
// (morph_end_shape_data[morph_end_offset + n]); position = lerp(start, end,
// ratio). SOLID fills lerp colour too: color_data[low16] (start) ->
// morph_end_color_data[high16] (end). Gradient / stroke morph is deferred (see
// SWFRecomp-CC-history:SWFRecompDocs/plans/avm2-vector-rendering-plan.md T6 RESULT) — those triangles are skipped.
// Mirrors avm2_cpu_raster_shape's coverage + store path (the CPU twin of the
// GPU avm2_render_morph).
void avm2_cpu_raster_morph(uint32_t* buf, int W, int H, int transparent,
                           uint32_t vert_offset, uint32_t vert_count,
                           uint32_t morph_end_offset, double ratio,
                           double wa, double wb, double wc, double wd,
                           double wtx, double wty, double node_alpha)
{
	(void) transparent;
	if (buf == NULL || W <= 0 || H <= 0 || vert_count < 3) return;
	if (node_alpha <= 0.0) return;
	if (ratio < 0.0) ratio = 0.0; else if (ratio > 1.0) ratio = 1.0;
	// Ruffle core/src/display_object/morph_shape.rs weights: b weights END, a weights START (a+b=1).
	double b_w = ratio, a_w = 1.0 - ratio;

	const uint32_t (*sd)[4] = cpu_shape_table();
	const float (*cd)[4] = cpu_color_table();
	const float (*med)[2] = cpu_morph_end_shape_table();
	const float (*mecd)[4] = cpu_morph_end_color_table();
	// Rare in draw(): the plane simply spans the whole target.
	cpu_aa_begin(buf, W, H, 0.0, 0.0, (double) W, (double) H);
	for (uint32_t t = 0; t + 3 <= vert_count; t += 3)
	{
		uint32_t i0 = vert_offset + t;
		uint32_t style_packed = sd[i0][2];
		uint32_t style_index  = sd[i0][3];
		uint32_t style_type   = style_packed & 0xFFu;

		// Solid morph only this tranche (gradient/stroke morph deferred).
		if (style_type != 0x00u) continue;

		double dX[3], dY[3];
		for (int k = 0; k < 3; k++)
		{
			uint32_t sj = i0 + (uint32_t) k;
			uint32_t ej = morph_end_offset + t + (uint32_t) k;
			double sxs = (double) bits_to_f(sd[sj][0]);
			double sys = (double) bits_to_f(sd[sj][1]);
			double sxe = (double) med[ej][0];
			double sye = (double) med[ej][1];
			// Ruffle lerp_twips: round(start*a + end*b) to integer twips.
			double sx = floor(sxs * a_w + sxe * b_w + 0.5);
			double sy = floor(sys * a_w + sye * b_w + 0.5);
			dX[k] = (wa * sx + wc * sy + wtx) / 20.0;
			dY[k] = (wb * sx + wd * sy + wty) / 20.0;
		}

		// Ruffle lerp_color: (a*start + b*end) as u8 — TRUNCATION, per channel.
		// color_data / morph_end_color_data hold the u8 SWF colour / 255.
		uint32_t sid = style_index & 0xFFFFu;
		uint32_t eid = (style_index >> 16) & 0xFFFFu;
		uint32_t sr = f2b(cd[sid][0]), er = f2b(mecd[eid][0]);
		uint32_t sg = f2b(cd[sid][1]), eg = f2b(mecd[eid][1]);
		uint32_t sb = f2b(cd[sid][2]), eb = f2b(mecd[eid][2]);
		uint32_t sa = f2b(cd[sid][3]), ea = f2b(mecd[eid][3]);
		uint32_t cr = (uint32_t) (a_w * sr + b_w * er);
		uint32_t cg = (uint32_t) (a_w * sg + b_w * eg);
		uint32_t cb = (uint32_t) (a_w * sb + b_w * eb);
		uint32_t ca = (uint32_t) (a_w * sa + b_w * ea);
		// node_alpha scales the (straight) alpha, matching the solid shape path.
		uint32_t a_out = f2b((double) ca / 255.0 * node_alpha);

		RasterCtx R;
		R.buf = buf; R.W = W; R.H = H;
		R.node_alpha = node_alpha;
		R.ramp = NULL; R.linear_out = 0; R.bmp = NULL; R.bmp_mip = 0;
		R.is_gradient = 0;
		R.solid_argb = (a_out << 24) | (cr << 16) | (cg << 8) | cb;
		raster_tri(&R, dX[0], dY[0], dX[1], dY[1], dX[2], dY[2]);
	}
	cpu_aa_end();
}

// ---------------------------------------------------------------------------
// s27 w2-draw-cx-text: CPU TextField box (background + 1px border) for
// BitmapData.draw(), shared by AVM2 (avm2_bitmap.c text_raster_core / the
// draw walk) and AVM1 (action.c rasterizeMovieClipToBitmap). See the header.
// Device-font rule (Ruffle draw_device_text_box, core/src/display_object/edit_text.rs:2845-2910, the
// same snapping avm2_render_textbox's device arm uses): the transformed corners
// are rounded to whole pixels, the background fills [x0,x0+w) x [y0,y0+h), and
// the border is four independent 1px lines whose bottom-right corner pixel no
// line inks. A non-axis-aligned box is filled by pixel-centre coverage of the
// transformed quad (its border is not drawn: no corpus row needs it).
// ---------------------------------------------------------------------------
static void cpu_box_px(uint32_t* buf, int W, int H, int transparent,
                       int x, int y, uint32_t src_pm)
{
	if (x < 0 || y < 0 || x >= W || y >= H) return;
	size_t off = (size_t) y * (size_t) W + (size_t) x;
	uint32_t o = cpu_blend_over(buf[off], src_pm);
	if (!transparent) o |= 0xFF000000u;
	buf[off] = o;
}

void avm2_cpu_raster_textbox(uint32_t* buf, int W, int H, int transparent,
                             double ma, double mb, double mc, double md,
                             double mtx, double mty,
                             double x, double y, double w, double h,
                             int has_bg, uint32_t bg_rgb,
                             int has_border, uint32_t border_rgb,
                             double node_alpha)
{
	if (buf == NULL || W <= 0 || H <= 0 || node_alpha <= 0.0) return;
	if (!has_bg && !has_border) return;
	if (!isfinite(ma) || !isfinite(mb) || !isfinite(mc) || !isfinite(md)
	    || !isfinite(mtx) || !isfinite(mty)) return;
	uint32_t a8 = f2b(node_alpha);
	uint32_t bg_pm = cpu_premul((a8 << 24) | (bg_rgb & 0xFFFFFFu));
	uint32_t bc_pm = cpu_premul((a8 << 24) | (border_rgb & 0xFFFFFFu));
	const double EPS = 1e-9;
	if (fabs(mb) < EPS && fabs(mc) < EPS && ma > 0.0 && md > 0.0)
	{
		double fx0 = ma * x + mtx, fy0 = md * y + mty;
		double fx1 = ma * (x + w) + mtx, fy1 = md * (y + h) + mty;
		int iw = (int) nearbyint(fx1 - fx0), ih = (int) nearbyint(fy1 - fy0);
		int x0 = (int) nearbyint(fx0), y0 = (int) nearbyint(fy0);
		if (has_bg)
		{
			int ya = y0 < 0 ? 0 : y0, yb = y0 + ih > H ? H : y0 + ih;
			int xa = x0 < 0 ? 0 : x0, xb = x0 + iw > W ? W : x0 + iw;
			for (int py = ya; py < yb; py++)
				for (int px = xa; px < xb; px++)
					cpu_box_px(buf, W, H, transparent, px, py, bg_pm);
		}
		if (has_border)
		{
			for (int px = x0; px <= x0 + iw; px++)          // top (keeps TR)
				cpu_box_px(buf, W, H, transparent, px, y0, bc_pm);
			for (int px = x0; px < x0 + iw; px++)           // bottom (no BR)
				cpu_box_px(buf, W, H, transparent, px, y0 + ih, bc_pm);
			for (int py = y0 + 1; py <= y0 + ih; py++)      // left (keeps BL)
				cpu_box_px(buf, W, H, transparent, x0, py, bc_pm);
			for (int py = y0 + 1; py < y0 + ih; py++)       // right (no BR)
				cpu_box_px(buf, W, H, transparent, x0 + iw, py, bc_pm);
		}
		return;
	}
	if (!has_bg) return;
	double det = ma * md - mb * mc;
	if (det == 0.0) return;
	double ia = md / det, ib = -mb / det, ic = -mc / det, id = ma / det;
	double cxs[4] = { x, x + w, x, x + w }, cys[4] = { y, y, y + h, y + h };
	double minx = 1e30, miny = 1e30, maxx = -1e30, maxy = -1e30;
	for (int k = 0; k < 4; k++)
	{
		double px = ma * cxs[k] + mc * cys[k] + mtx;
		double py = mb * cxs[k] + md * cys[k] + mty;
		if (px < minx) minx = px;
		if (px > maxx) maxx = px;
		if (py < miny) miny = py;
		if (py > maxy) maxy = py;
	}
	int px0 = (int) floor(minx), px1 = (int) ceil(maxx);
	int py0 = (int) floor(miny), py1 = (int) ceil(maxy);
	if (px0 < 0) px0 = 0;
	if (py0 < 0) py0 = 0;
	if (px1 > W) px1 = W;
	if (py1 > H) py1 = H;
	for (int py = py0; py < py1; py++)
		for (int px = px0; px < px1; px++)
		{
			double ex = px + 0.5 - mtx, ey = py + 0.5 - mty;
			double lx = ia * ex + ic * ey, ly = ib * ex + id * ey;
			if (lx < x || lx >= x + w || ly < y || ly >= y + h) continue;
			cpu_box_px(buf, W, H, transparent, px, py, bg_pm);
		}
}
