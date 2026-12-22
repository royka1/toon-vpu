/*
 * H.264 Main-profile (CABAC) -> Baseline-profile (CAVLC) entropy recoder.
 * See h264_recode.h for what this is and why.
 *
 * Scope: progressive 4:2:0 8-bit I and P slices. Disposable B pictures are
 * dropped (nothing references them, so what remains still decodes exactly).
 * Not convertible, because Baseline has no equivalent syntax: interlaced
 * coding, the 8x8 transform (High profile) and explicit weighted prediction.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "h264_recode.h"
#include "h264_recode_tab.h"

#define likely(x)	__builtin_expect(!!(x), 1)
#define unlikely(x)	__builtin_expect(!!(x), 0)

/* ---- CABAC engine tables (H.264 tables 9-44, 9-45) ----------------------
 * A context is one byte: (pStateIdx << 1) | valMPS. */
static const uint8_t lps_range[64][4] = {
	{128,176,208,240},{128,167,197,227},{128,158,187,216},{123,150,178,205},
	{116,142,169,195},{111,135,160,185},{105,128,152,175},{100,122,144,166},
	{ 95,116,137,158},{ 90,110,130,150},{ 85,104,123,142},{ 81, 99,117,135},
	{ 77, 94,111,128},{ 73, 89,105,122},{ 69, 85,100,116},{ 66, 80, 95,110},
	{ 62, 76, 90,104},{ 59, 72, 86, 99},{ 56, 69, 81, 94},{ 53, 65, 77, 89},
	{ 51, 62, 73, 85},{ 48, 59, 69, 80},{ 46, 56, 66, 76},{ 43, 53, 63, 72},
	{ 41, 50, 59, 69},{ 39, 48, 56, 65},{ 37, 45, 54, 62},{ 35, 43, 51, 59},
	{ 33, 41, 48, 56},{ 32, 39, 46, 53},{ 30, 37, 43, 50},{ 29, 35, 41, 48},
	{ 27, 33, 39, 45},{ 26, 31, 37, 43},{ 24, 30, 35, 41},{ 23, 28, 33, 39},
	{ 22, 27, 32, 37},{ 21, 26, 30, 35},{ 20, 24, 29, 33},{ 19, 23, 27, 31},
	{ 18, 22, 26, 30},{ 17, 21, 25, 28},{ 16, 20, 23, 27},{ 15, 19, 22, 25},
	{ 14, 18, 21, 24},{ 14, 17, 20, 23},{ 13, 16, 19, 22},{ 12, 15, 18, 21},
	{ 12, 14, 17, 20},{ 11, 14, 16, 19},{ 11, 13, 15, 18},{ 10, 12, 15, 17},
	{ 10, 12, 14, 16},{  9, 11, 13, 15},{  9, 11, 12, 14},{  8, 10, 12, 14},
	{  8,  9, 11, 13},{  7,  9, 11, 12},{  7,  9, 10, 12},{  7,  8, 10, 11},
	{  6,  8,  9, 11},{  6,  7,  9, 10},{  6,  7,  8,  9},{  2,  2,  2,  2},
};
static const uint8_t trans_lps[64] = {
	 0, 0, 1, 2, 2, 4, 4, 5, 6, 7, 8, 9, 9,11,11,12,
	13,13,15,15,16,16,18,18,19,19,21,21,22,22,23,24,
	24,25,26,26,27,27,28,29,29,30,30,30,31,32,32,33,
	33,33,34,34,35,35,35,36,36,36,37,37,37,38,38,63,
};
static uint8_t next_lps[128];
static uint8_t lps_q[4][128];		/* lps_range by quantised range, context */

/* codeNum for coded_block_pattern me(v), Intra4x4 / Inter (table 9-4) */
static const uint8_t cbp_intra[48] = {
	 3,29,30,17,31,18,37, 8,32,38,19, 9,20,10,11, 2,
	16,33,34,21,35,22,39, 4,36,40,23, 5,24, 6, 7, 1,
	41,42,43,25,44,26,46,12,45,47,27,13,28,14,15, 0,
};
static const uint8_t cbp_inter[48] = {
	 0, 2, 3, 7, 4, 8,17,13, 5,18, 9,14,10,15,16,11,
	 1,32,33,36,34,37,44,40,35,45,38,41,39,42,43,19,
	 6,24,25,20,26,21,46,28,27,47,22,29,23,30,31,12,
};

/* 4x4 block index -> position in a 5-wide neighbour cache */
#define C5(x, y)	(((y) + 1) * 5 + (x) + 1)
static const uint8_t blk5[16] = {
	C5(0,0), C5(1,0), C5(0,1), C5(1,1), C5(2,0), C5(3,0), C5(2,1), C5(3,1),
	C5(0,2), C5(1,2), C5(0,3), C5(1,3), C5(2,2), C5(3,2), C5(2,3), C5(3,3),
};

struct bw {			/* MSB-first bit writer */
	uint32_t *p;
	uint32_t acc;
	int left;		/* free bits in acc, 1..32 */
	uint32_t *base, *end;
};

struct br {			/* header bit reader */
	const uint8_t *p;
	int pos, bits;
};

#define NB_AVAIL	1
#define NB_SKIP		2
#define NB_INTRA	4
#define NB_I4x4		8
#define NB_UNAVAIL_NZ	64

/* An ARM926 pays dearly for library calls on a few odd bytes: keep everything
 * that is copied or cleared per macroblock word aligned and word sized. */
typedef uint32_t __attribute__((may_alias)) word;

static inline void clear4(void *p)
{
	word *w = p;

	w[0] = 0; w[1] = 0; w[2] = 0; w[3] = 0;
}

struct mv {
	int16_t x, y;
} __attribute__((aligned(4)));

static inline int same_mv(struct mv a, struct mv b)
{
	return a.x == b.x && a.y == b.y;
}

struct nb {			/* what later MBs need from one MB's edge */
	uint8_t flags;
	uint8_t cbp;		/* luma | chroma << 4 */
	uint8_t cmode;		/* intra_chroma_pred_mode != 0 */
	uint8_t dc;		/* DC coded_block_flag: 1 luma, 2 Cb, 4 Cr */
	uint8_t nz[4];
	uint8_t nzc[4];		/* Cb[2], Cr[2] */
	uint16_t mvd[4];	/* |mvd| clamped to 64: x | y << 8 */
	int8_t refi[2];		/* ref_idx per 8x8; -1 intra, -2 unavailable */
	int8_t pad[2];
	int8_t i4m[4];		/* Intra4x4PredMode; -1 forces DC prediction */
	struct mv mv[4];
};

struct nbc {			/* corner neighbour: just one 4x4 block */
	int ref;
	struct mv mv;
};

enum { MB_SKIP, MB_INTER, MB_I4, MB_I16, MB_PCM };
enum { PART_ANY, PART_TOP, PART_BOTTOM, PART_LEFT, PART_RIGHT };
enum { B_DC = 0, B_LUMA = 1, B_CDC = 17, B_CAC = 19, B_COUNT = 27 };

struct blk {			/* n levels, highest frequency first ... */
	int16_t lev[16];
	uint8_t pos[16];	/* ... but positions lowest first */
};

struct part {
	uint8_t x, y, w, h, shape;
	int8_t ref, pad[2];
	struct mv mvd, mv;
};

struct mb {			/* one parsed macroblock */
	uint8_t kind, type, cbp, cmode, dc, nparts;
	uint8_t sub[4];
	int8_t ref[4];
	uint8_t i4code[16];	/* 8 = as predicted, else rem_intra4x4_pred_mode */
	int xmin, xmax;		/* pixels its vectors reach, from its left edge */
	const uint8_t *pcm;
	struct part part[16];
	union {
		uint8_t n[B_COUNT];
		word n_words[8];
	};
	uint8_t nC[B_COUNT];
	uint8_t slot[B_COUNT];	/* index into b[] if n[] is not 0 */
	int nslots;
	struct blk b[B_COUNT];
};

struct mvcache {
	union {
		int8_t ref[30];
		word ref_words[8];
	};
	struct mv mv[30];
};

struct ctxdiff {		/* what a changed neighbourhood changes */
	struct mv mvd[16];
	int8_t ref[4];		/* output ref_idx */
	uint8_t i4code[16];
	uint8_t nC[B_COUNT];
};

#define MAX_FIX		1024	/* I_PCM macroblocks per strip */
#define MAX_NAL		128	/* slices per picture */
#define STRIP_WORDS	(160 * 1024)
#define MB_WORDS	1024	/* more than one macroblock can take */
#define MIN_OVERLAP	4
#define NO_STRIP	0xff
struct pcmfix {
	int end;		/* byte offset in buf just after the samples */
	uint8_t col, row;
};

struct nalpos {
	int start, bytes;	/* start in words */
};

/* A finished strip, on its way out while the next picture is recoded */
struct outstrip {
	uint32_t *buf;
	int nnal, nfix, dx;	/* dx: pixels right of the strip before it */
	struct nalpos nal[MAX_NAL];
	struct pcmfix fix[MAX_FIX];
};

/* How a macroblock in a strip differs from the original, for its neighbours */
enum { ST_SAME, ST_PCM, ST_MOVED };

struct mvedge {			/* ST_MOVED: its real refs and vectors */
	int8_t refi[2], pad[2];
	struct mv mv[4];
};

struct strip {
	int x, mbw;		/* in macroblocks */
	int lo, hi;		/* pixels (full picture) that are exact */
	struct bw w;
	int skip_run, qp, open;
	int nref;		/* num_ref_idx_active */
	int8_t map[32][3];	/* input ref_idx, WHERE_* -> output ref_idx */
	unsigned list[32];
	uint8_t left_st, tl_st, top_st[H264_RECODE_MAX_MBW];
	struct mvedge left_mv, top_mv[H264_RECODE_MAX_MBW];
	struct nbc tl_mv;
	uint32_t *buf;
	int used, nnal, nfix;
	struct nalpos nal[MAX_NAL];
	struct pcmfix fix[MAX_FIX];
};

struct sps {
	uint8_t valid, profile, level, log2_max_frame_num, poc_type,
		log2_max_poc_lsb, delta_pic_order_always_zero, num_ref_frames,
		gaps, crop;
	int mbw, mbh;
	int offset_non_ref, offset_top_bottom, ncycle;
	int offset_ref[255];
	unsigned crop_l, crop_r, crop_t, crop_b;
};

struct pps {
	uint8_t valid, sps_id, cabac, pic_order_present, weighted_pred,
		deblock_ctl, constrained_intra, redundant_pic_cnt, t8x8;
	int nref0, nref1, qp, qs, chroma_qp;
};

struct h264_recode {
	const uint8_t *pend;	/* end of the slice being decoded */
	uint8_t ctx[C2C_NCTX + 4];

	struct bw w;

	/* per-MB neighbour caches */
	uint8_t nz[28] __attribute__((aligned(4)));
	uint8_t nzc[2][12] __attribute__((aligned(4)));
	uint16_t mvd[26] __attribute__((aligned(4)));
	int8_t i4[28];
	struct mvcache mc;
	struct mb m;
	struct nb left;
	struct nb top[H264_RECODE_MAX_MBW];

	int last_dqp, qp, nref, pslice;
	int inter_i4m;		/* i4m of inter MBs (constrained_intra_pred) */
	unsigned next_mb;
	int slice_done;
	int no_deblock;

	/* split mode */
	int split;		/* allowed by the caller */
	int nstrips;		/* 1: pictures are left whole */
	int window;		/* num_ref_frames in the output */
	uint8_t cover[H264_RECODE_MAX_MBW][2];	/* strips showing a column */
	struct strip *strip;
	struct outstrip *out;
	int sps_id;
	int pic_open, need_idr, idr, idr_id;
	unsigned pic_fn;	/* frame_num in the input */
	unsigned cnt, poc;	/* of strip 0 in the output */
	struct { unsigned fn, cnt; } refs[17];
	int nrefs;		/* most recent first */
	unsigned list[32];	/* cnt of strip 0 per input ref_idx */
	int nlist, maxref;
	struct {
		unsigned slice_type, pps_id;
		int ref_idc, qp_delta, qp, idc, alpha, beta;
	} sh;

	int bad;		/* illegal syntax element seen in this slice */
	const char *unsup;
	int cur_w, cur_h, vis_w, vis_h;
	int too_big, have_pps, needs_pps;	/* h264_recode_needed() */
	int complete;

	uint8_t *in;		/* unescaped input */
	int in_max;
	uint32_t *rbsp;		/* output before escaping */
	int rbsp_words;

	struct sps sps[32];
	struct pps pps[256];
	struct h264_recode_stats st;
};

static const struct nb nb_none = {
	.cbp = 0x0f,
	.nz = {NB_UNAVAIL_NZ, NB_UNAVAIL_NZ, NB_UNAVAIL_NZ, NB_UNAVAIL_NZ},
	.nzc = {NB_UNAVAIL_NZ, NB_UNAVAIL_NZ, NB_UNAVAIL_NZ, NB_UNAVAIL_NZ},
	.refi = {-2, -2},
	.i4m = {-1, -1, -1, -1},
};

static const struct nb nb_pcm = {
	.flags = NB_AVAIL | NB_INTRA,
	.nz = {16, 16, 16, 16},
	.nzc = {16, 16, 16, 16},
	.refi = {-1, -1},
	.i4m = {2, 2, 2, 2},
};

static const struct nbc nbc_none = { .ref = -2 };

static int unsup(struct h264_recode *r, const char *why)
{
	r->unsup = why;
	return H264_RECODE_EUNSUP;
}

/* ---- bit writer ---------------------------------------------------------- */

static inline uint32_t be32(uint32_t v)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	return __builtin_bswap32(v);
#else
	return v;
#endif
}

/* n <= 31 */
static inline void put(struct bw *w, int n, uint32_t v)
{
	int left = w->left;

	if (likely(n < left)) {
		w->acc = (w->acc << n) | v;
		w->left = left - n;
	} else {
		n -= left;
		*w->p++ = be32((w->acc << left) | (v >> n));
		w->acc = v;
		w->left = 32 - n;
	}
}

static inline void put_ue(struct bw *w, unsigned v)
{
	int n;

	v++;
	n = 31 - __builtin_clz(v);
	if (unlikely(n > 15)) {
		put(w, n, 0);
		put(w, n + 1, v);
	} else {
		put(w, 2 * n + 1, v);
	}
}

static inline void put_se(struct bw *w, int v)
{
	put_ue(w, v > 0 ? 2 * v - 1 : -2 * v);
}

static void bw_init(struct bw *w, uint32_t *buf, int words)
{
	w->p = w->base = buf;
	w->end = buf + words;
	w->acc = 0;
	w->left = 32;
}

static int bw_bits(const struct bw *w)
{
	return (int)(w->p - w->base) * 32 + 32 - w->left;
}

static void bw_align0(struct bw *w)
{
	int n = -bw_bits(w) & 7;

	if (n)
		put(w, n, 0);
}

/* rbsp_trailing_bits; returns the byte length */
static int bw_finish(struct bw *w)
{
	int bytes;

	put(w, 1, 1);
	bw_align0(w);
	bytes = bw_bits(w) / 8;
	if (w->left < 32)
		*w->p = be32(w->acc << w->left);
	return bytes;
}

/* ---- header bit reader --------------------------------------------------- */

static unsigned get1(struct br *b)
{
	unsigned v;

	if (b->pos >= b->bits) {
		b->pos++;
		return 0;
	}
	v = (b->p[b->pos >> 3] >> (7 - (b->pos & 7))) & 1;
	b->pos++;
	return v;
}

static unsigned getn(struct br *b, int n)
{
	unsigned v = 0;

	while (n--)
		v = (v << 1) | get1(b);
	return v;
}

static unsigned get_ue(struct br *b)
{
	int n = 0;

	while (!get1(b))
		if (++n > 31 || b->pos > b->bits)
			return 0xffffffffu;
	return n ? (1u << n) - 1 + getn(b, n) : 0;
}

static int get_se(struct br *b)
{
	unsigned v = get_ue(b);

	return v & 1 ? (int)((v + 1) >> 1) : -(int)(v >> 1);
}

static int br_overrun(const struct br *b)
{
	return b->pos > b->bits;
}

/* ---- CABAC engine ---------------------------------------------------------
 * `val` holds the 9-bit offset window plus `bits` not yet consumed bits below
 * it, so renormalising only moves `bits`; 16 more are appended when it goes
 * negative.
 *
 * On ARM the four state words live in fixed registers for this whole file, so
 * no function has to load or store them. The gain on an ARM926 is small (about
 * 2% overall). h264_recode_nal(), the only entry point that gets here, saves
 * and restores them for its caller. */
#if defined(__arm__) && !defined(__thumb__) && !defined(__clang__)
register uint32_t eng_range __asm__("r5");
register uint32_t eng_val __asm__("r6");
register int eng_bits __asm__("r7");
register const uint8_t *eng_p __asm__("r8");
#define ENGINE_IN_REGS	1
#else
static __thread uint32_t eng_range, eng_val;
static __thread int eng_bits;
static __thread const uint8_t *eng_p;
#endif

#define REFILL()	do { if (eng_bits < 0) { \
				eng_val = (eng_val << 16) | (eng_p[0] << 8) | \
					  eng_p[1]; \
				eng_p += 2; eng_bits += 16; } } while (0)

#define BIN(bin, sp) do { \
	uint32_t s_ = *(sp), q_, sc_; \
	q_ = ((const uint8_t *)lps_q - 512)[((eng_range >> 6) << 7) + s_]; \
	eng_range -= q_; \
	sc_ = eng_range << eng_bits; \
	if (likely(eng_val < sc_)) { \
		*(sp) = s_ < 124 ? s_ + 2 : s_; \
		(bin) = s_ & 1; \
		if (eng_range < 256) { \
			eng_range <<= 1; eng_bits--; REFILL(); } \
	} else { \
		int n_ = __builtin_clz(q_) - 23; \
		eng_val -= sc_; \
		*(sp) = next_lps[s_]; \
		(bin) = (s_ & 1) ^ 1; \
		eng_range = q_ << n_; eng_bits -= n_; \
		REFILL(); \
	} } while (0)

#define BYPASS(bin) do { \
	uint32_t sc_; \
	eng_bits--; REFILL(); \
	sc_ = eng_range << eng_bits; \
	if (eng_val >= sc_) { eng_val -= sc_; (bin) = 1; } \
	else (bin) = 0; } while (0)

static void cabac_start(const uint8_t *p)
{
	eng_val = (p[0] << 16) | (p[1] << 8) | p[2];
	eng_p = p + 3;
	eng_bits = 15;
	eng_range = 510;
}

static __attribute__((noinline)) int bin_at(uint8_t *sp)
{
	int b;

	BIN(b, sp);
	return b;
}
#define bin(r, c)	bin_at((r)->ctx + (c))

static inline int terminate(void)
{
	eng_range -= 2;
	if (eng_val >= eng_range << eng_bits)
		return 1;
	if (eng_range < 256) {
		eng_range <<= 1;
		eng_bits--;
		REFILL();
	}
	return 0;
}

static void ctx_setup(struct h264_recode *r, int table, int qp)
{
	const int8_t (*t)[2] = ctx_init[table];
	int i;

	if (qp < 0) qp = 0;
	if (qp > 51) qp = 51;
	for (i = 0; i < C2C_NCTX; i++) {
		int s = ((t[i][0] * qp) >> 4) + t[i][1];

		if (s < 1) s = 1;
		if (s > 126) s = 126;
		r->ctx[i] = s <= 63 ? (63 - s) << 1 : ((s - 64) << 1) | 1;
	}
}

/* ---- residual blocks ------------------------------------------------------ */

enum { CAT_I16DC, CAT_I16AC, CAT_L4x4, CAT_CDC, CAT_CAC };

static const uint8_t sig_off[5] = { 0, 15, 29, 44, 47 };
static const uint8_t abs_off[5] = { 0, 10, 20, 30, 39 };
static const uint8_t cat_max[5] = { 16, 15, 16, 4, 15 };
static const uint8_t nc_table[17] = { 0,0,1,1,2,2,2,2,3,3,3,3,3,3,3,3,3 };

/* Read the levels of a block whose coded_block_flag was 1, highest frequency
 * first (which is also CAVLC's order). Returns total_coeff. */
static int read_block(struct h264_recode *r, int cat, struct blk *o)
{
	uint8_t *sig = r->ctx + 105 + sig_off[cat];
	uint8_t *abs_ctx = r->ctx + 227 + abs_off[cat];
	int last = cat_max[cat] - 1;
	int eq1 = 1, gt1 = 0, gtmax = cat == CAT_CDC ? 3 : 4;
	int n = 0, i, k, b;

	for (i = 0; i < last; i++) {
		BIN(b, sig + i);
		if (b) {
			o->pos[n++] = i;
			BIN(b, sig + 61 + i);		/* last_significant */
			if (b)
				goto mapped;
		}
	}
	o->pos[n++] = last;
mapped:
	for (k = 0; k < n; k++) {
		int mag = 1;

		BIN(b, abs_ctx + (gt1 ? 0 : eq1));
		if (!b) {
			if (eq1 < 4)
				eq1++;
		} else {
			uint8_t *sp = abs_ctx + 5 + (gt1 < gtmax ? gt1 : gtmax);

			gt1++;
			for (mag = 2; mag < 15; mag++) {
				BIN(b, sp);
				if (!b)
					break;
			}
			if (mag == 15) {
				int e = 0;

				for (;;) {
					BYPASS(b);
					if (!b || e > 14)
						break;
					mag += 1 << e++;
				}
				while (e--) {
					BYPASS(b);
					mag += b << e;
				}
			}
		}
		BYPASS(b);
		if (unlikely(mag > 32767))
			mag = 32767;
		o->lev[k] = b ? -mag : mag;
	}
	return n;
}

static inline void put_code(struct bw *w, uint32_t c)
{
	put(w, c & 0xff, c >> 8);
}

/* Write one block as CAVLC. nC < 0 means chroma DC; maxc is its size. */
static void put_levels(struct h264_recode *r, struct bw *wp, const struct blk *o,
		       int n, int nC, int maxc)
{
	const uint32_t *tok = nC < 0 ? cdc_coeff_token : coeff_token[nc_table[nC]];
	int i, t1, sl, zeros;
	struct bw local = *wp, *w = &local;	/* stays in registers */

	for (t1 = 0; t1 < n && t1 < 3; t1++)
		if (o->lev[t1] != 1 && o->lev[t1] != -1)
			break;
	put_code(w, tok[4 * n + t1]);
	if (t1) {
		uint32_t s = 0;

		for (i = 0; i < t1; i++)
			s = (s << 1) | (o->lev[i] < 0);
		put(w, t1, s);
	}

	sl = n > 10 && t1 < 3;
	for (i = t1; i < n; i++) {
		int l = o->lev[i], a = l < 0 ? -l : l;
		int code = 2 * a - 2 + (l < 0);

		if (i == t1 && t1 < 3)
			code -= 2;
		if (sl == 0) {
			if (code < 14) {
				put(w, code + 1, 1);
			} else if (code < 30) {
				put(w, 19, (1 << 4) | (code - 14));
			} else {
				code -= 30;
				if (code > 4095) {
					code = 4095 - (~code & 1);
					r->st.clamped++;
				}
				put(w, 28, (1 << 12) | code);
			}
			sl = 1;
			if (a > 3)
				sl = 2;
		} else {
			if (code < 15 << sl) {
				put(w, (code >> sl) + 1 + sl,
				    (1 << sl) | (code & ((1 << sl) - 1)));
			} else {
				code -= 15 << sl;
				if (code > 4095) {
					code = 4095 - (~code & 1);
					r->st.clamped++;
				}
				put(w, 28, (1 << 12) | code);
			}
			if (sl < 6 && a > 3 << (sl - 1))
				sl++;
		}
	}

	zeros = o->pos[n - 1] + 1 - n;
	if (n < maxc) {
		put_code(w, nC < 0 ? cdc_total_zeros[n - 1][zeros]
				   : total_zeros[n - 1][zeros]);
		for (i = n - 1; i > 0 && zeros > 0; i--) {
			int run = o->pos[i] - o->pos[i - 1] - 1;

			put_code(w, run_before[zeros < 7 ? zeros - 1 : 6][run]);
			zeros -= run;
		}
	}
	wp->p = w->p;
	wp->acc = w->acc;
	wp->left = w->left;
}

static inline void put_block(struct h264_recode *r, struct bw *w,
			     const struct blk *o, int n, int nC, int maxc)
{
	if (n)
		put_levels(r, w, o, n, nC, maxc);
	else
		put_code(w, (nC < 0 ? cdc_coeff_token :
				      coeff_token[nc_table[nC]])[0]);
}

static inline int calc_nc(int a, int b)
{
	int s = a + b;

	return s < 64 ? (s + 1) >> 1 : s & 31;
}

static int new_block(struct h264_recode *r, int cat, int b)
{
	struct mb *m = &r->m;

	m->slot[b] = m->nslots;
	return m->n[b] = read_block(r, cat, &m->b[m->nslots++]);
}

/* Block b with its own coded_block_flag. nz points into a neighbour cache of
 * the given stride; mask hides "unavailable" from inter macroblocks. */
static inline void block(struct h264_recode *r, int cat, int b, uint8_t *nz,
			 int stride, int mask)
{
	int l = nz[-1], t = nz[-stride], n = 0;

	r->m.nC[b] = calc_nc(l, t);
	if (bin(r, 85 + 4 * cat + ((l & mask) != 0) + 2 * ((t & mask) != 0)))
		n = new_block(r, cat, b);
	*nz = n;
}

/* ---- motion vector prediction ----------------------------------------------
 * Only needed when a picture is cut into strips: there the real vectors have
 * to be known, because a macroblock at a cut loses neighbours. */

#define M6(x, y)	(((y) + 1) * 6 + (x) + 1)

static inline int median(int a, int b, int c)
{
	int lo = a < b ? a : b, hi = a < b ? b : a;

	return c < lo ? lo : c > hi ? hi : c;
}

/* ref: -2 unavailable, -1 intra. C must already be replaced by D if needed. */
static struct mv mvp_median(int ref, int ra, struct mv a, int rb, struct mv b,
			    int rc, struct mv c)
{
	int n = (ra == ref) + (rb == ref) + (rc == ref);
	struct mv p;

	if (n == 1)
		return ra == ref ? a : rb == ref ? b : c;
	if (n == 0 && rb == -2 && rc == -2)
		return a;	/* {0,0} if A is unavailable or intra */
	p.x = median(a.x, b.x, c.x);
	p.y = median(a.y, b.y, c.y);
	return p;
}

static struct mv mvp_part(const struct mvcache *c, const struct part *q)
{
	int i = M6(q->x, q->y), ref = q->ref;
	int ra = c->ref[i - 1], rb = c->ref[i - 6];
	int ci = c->ref[i - 6 + q->w] == -2 ? i - 7 : i - 6 + q->w;
	int rc = c->ref[ci];

	switch (q->shape) {
	case PART_TOP:
		if (rb == ref)
			return c->mv[i - 6];
		break;
	case PART_BOTTOM:
	case PART_LEFT:
		if (ra == ref)
			return c->mv[i - 1];
		break;
	case PART_RIGHT:
		if (rc == ref)
			return c->mv[ci];
		break;
	}
	return mvp_median(ref, ra, c->mv[i - 1], rb, c->mv[i - 6], rc, c->mv[ci]);
}

static void mvcache_set(struct mvcache *c, const struct part *q)
{
	int x, y, i = M6(q->x, q->y);

	for (y = 0; y < q->h; y++, i += 6)
		for (x = 0; x < q->w; x++) {
			c->ref[i + x] = q->ref;
			c->mv[i + x] = q->mv;
		}
}

static void mvcache_init(struct mvcache *c, const struct nb *l, const struct nb *t,
			 const struct nbc *tr, const struct nbc *tl)
{
	int i;

	{
		word *w = c->ref_words;		/* all -2: unavailable */

		w[0] = w[1] = w[2] = w[3] = 0xfefefefe;
		w[4] = w[5] = w[6] = w[7] = 0xfefefefe;
	}
	for (i = 0; i < 4; i++) {
		c->ref[M6(-1, i)] = l->refi[i >> 1];
		c->mv[M6(-1, i)] = l->mv[i];
		c->ref[M6(i, -1)] = t->refi[i >> 1];
		c->mv[M6(i, -1)] = t->mv[i];
	}
	c->ref[M6(4, -1)] = tr->ref;
	c->mv[M6(4, -1)] = tr->mv;
	c->ref[M6(-1, -1)] = tl->ref;
	c->mv[M6(-1, -1)] = tl->mv;
}

static struct mv mvp_16x16(int ref, const struct nb *l, const struct nb *t,
			   const struct nbc *tr, const struct nbc *tl)
{
	const struct nbc *c = tr->ref == -2 ? tl : tr;

	return mvp_median(ref, l->refi[0], l->mv[0], t->refi[0], t->mv[0],
			  c->ref, c->mv);
}

static struct mv mvp_skip(const struct nb *l, const struct nb *t,
			  const struct nbc *tr, const struct nbc *tl)
{
	static const struct mv zero;

	if (l->refi[0] == -2 || t->refi[0] == -2 ||
	    (l->refi[0] == 0 && !(l->mv[0].x | l->mv[0].y)) ||
	    (t->refi[0] == 0 && !(t->mv[0].x | t->mv[0].y)))
		return zero;
	return mvp_16x16(0, l, t, tr, tl);
}

/* ---- macroblock parser ---------------------------------------------------- */

static int read_mvd(struct h264_recode *r, int ctx, int amvd)
{
	int inc = amvd < 3 ? 0 : amvd > 32 ? 2 : 1;
	int mvd = 1, b, c;

	BIN(b, &r->ctx[ctx + inc]);
	if (!b)
		return 0;
	c = ctx + 3;
	while (mvd < 9) {
		BIN(b, &r->ctx[c]);
		if (!b)
			break;
		if (mvd < 4)
			c++;
		mvd++;
	}
	if (mvd == 9) {
		int k = 3;

		for (;;) {
			BYPASS(b);
			if (!b || k > 15)
				break;
			mvd += 1 << k++;
		}
		while (k--) {
			BYPASS(b);
			mvd += b << k;
		}
	}
	BYPASS(b);
	return b ? -mvd : mvd;
}

/* One partition of w x h blocks at (x, y) */
static void do_mvd(struct h264_recode *r, int x, int y, int w, int h, int shape)
{
	struct part *q = &r->m.part[r->m.nparts++];
	int p = C5(x, y), s = r->mvd[p - 1] + r->mvd[p - 5], i;
	int dx = read_mvd(r, 40, s & 0xff);
	int dy = read_mvd(r, 47, s >> 8);
	int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
	uint16_t v, *m = &r->mvd[p];

	q->mvd.x = dx;
	q->mvd.y = dy;
	q->x = x; q->y = y; q->w = w; q->h = h;
	q->shape = shape;
	q->ref = r->m.ref[(y & 2) + (x >> 1)];
	v = (ax > 64 ? 64 : ax) | (ay > 64 ? 64 : ay) << 8;
	for (; h--; m += 5)
		for (i = 0; i < w; i++)
			m[i] = v;
}

static int read_ref(struct h264_recode *r, int a, int b)
{
	int ctx = (a > 0) + 2 * (b > 0), ref = 0;

	if (r->nref < 2)
		return 0;
	while (bin(r, 54 + ctx)) {
		ctx = (ctx >> 2) + 4;
		if (++ref >= 32)
			break;
	}
	r->bad |= ref >= r->maxref;
	return ref;
}

/* Returns 0 = I_NxN, 1..24 = I_16x16_*, 25 = I_PCM */
static int read_intra_type(struct h264_recode *r, int base, int inc, int islice)
{
	int t;

	if (!bin(r, base + inc))
		return 0;
	if (terminate())
		return 25;
	if (islice)
		base += 2;
	t = 1 + 12 * bin(r, base + 1);
	if (bin(r, base + 2))
		t += 4 + 4 * bin(r, base + 2 + islice);
	t += 2 * bin(r, base + 3 + islice);
	t += bin(r, base + 3 + 2 * islice);
	return t;
}

static int read_cbp(struct h264_recode *r, const struct nb *l, const struct nb *t)
{
	int a = l->cbp, b = t->cbp, c, ac = a >> 4, bc = b >> 4;

	c  = bin(r, 73 + !(a & 2) + 2 * !(b & 4));
	c |= bin(r, 73 + !(c & 1) + 2 * !(b & 8)) << 1;
	c |= bin(r, 73 + !(a & 8) + 2 * !(c & 1)) << 2;
	c |= bin(r, 73 + !(c & 4) + 2 * !(c & 2)) << 3;
	if (bin(r, 77 + (ac != 0) + 2 * (bc != 0)))
		c |= 16 << bin(r, 81 + (ac == 2) + 2 * (bc == 2));
	return c;
}

static int read_dqp(struct h264_recode *r)
{
	int ctx = r->last_dqp != 0, v = 0;

	while (bin(r, 60 + ctx)) {
		ctx = 2 + (ctx >> 1);
		if (++v > 104) {
			r->bad = 1;
			break;
		}
	}
	return v & 1 ? (v + 1) >> 1 : -(v >> 1);
}

static int read_pcm(struct h264_recode *r)
{
	/* EncodeFlush emits exactly the 9-bit window the decoder already
	 * holds, so the samples start at the next byte boundary after it. */
	const uint8_t *p = eng_p - (eng_bits >> 3);

	if (p + 384 > r->pend)
		return -1;
	r->m.pcm = p;
	cabac_start(p + 384);
	return 0;
}

static void read_inter(struct h264_recode *r, const struct nb *l,
		       const struct nb *t)
{
	struct mb *m = &r->m;
	uint16_t *c = r->mvd;
	int8_t *ref = m->ref;
	int i;

	m->xmin = m->xmax = 0;
	c[1] = t->mvd[0]; c[2] = t->mvd[1];
	c[3] = t->mvd[2]; c[4] = t->mvd[3];
	c[5] = l->mvd[0]; c[10] = l->mvd[1];
	c[15] = l->mvd[2]; c[20] = l->mvd[3];

	switch (m->type) {
	case 0:					/* 16x16 */
		memset(ref, read_ref(r, l->refi[0], t->refi[0]), 4);
		do_mvd(r, 0, 0, 4, 4, PART_ANY);
		break;
	case 1:					/* 16x8 */
		ref[0] = ref[1] = read_ref(r, l->refi[0], t->refi[0]);
		ref[2] = ref[3] = read_ref(r, l->refi[1], ref[0]);
		do_mvd(r, 0, 0, 4, 2, PART_TOP);
		do_mvd(r, 0, 2, 4, 2, PART_BOTTOM);
		break;
	case 2:					/* 8x16 */
		ref[0] = ref[2] = read_ref(r, l->refi[0], t->refi[0]);
		ref[1] = ref[3] = read_ref(r, ref[0], t->refi[1]);
		do_mvd(r, 0, 0, 2, 4, PART_LEFT);
		do_mvd(r, 2, 0, 2, 4, PART_RIGHT);
		break;
	default:				/* 8x8 */
		for (i = 0; i < 4; i++) {
			int s = 0;

			if (!bin(r, 21)) {
				s = 1;
				if (bin(r, 22))
					s = 3 - bin(r, 23);
			}
			m->sub[i] = s;
		}
		ref[0] = read_ref(r, l->refi[0], t->refi[0]);
		ref[1] = read_ref(r, ref[0], t->refi[1]);
		ref[2] = read_ref(r, l->refi[1], ref[0]);
		ref[3] = read_ref(r, ref[2], ref[1]);
		for (i = 0; i < 4; i++) {
			int x = (i & 1) * 2, y = i & 2;

			switch (m->sub[i]) {
			case 0:
				do_mvd(r, x, y, 2, 2, PART_ANY);
				break;
			case 1:
				do_mvd(r, x, y, 2, 1, PART_ANY);
				do_mvd(r, x, y + 1, 2, 1, PART_ANY);
				break;
			case 2:
				do_mvd(r, x, y, 1, 2, PART_ANY);
				do_mvd(r, x + 1, y, 1, 2, PART_ANY);
				break;
			default:
				do_mvd(r, x, y, 1, 1, PART_ANY);
				do_mvd(r, x + 1, y, 1, 1, PART_ANY);
				do_mvd(r, x, y + 1, 1, 1, PART_ANY);
				do_mvd(r, x + 1, y + 1, 1, 1, PART_ANY);
				break;
			}
		}
	}
}

/* Parse one non-skipped macroblock into r->m. The edges it leaves for its
 * neighbours stay in the caches until publish(). */
static int macroblock(struct h264_recode *r, int pslice, const struct nb *l,
		      const struct nb *t)
{
	struct mb *m = &r->m;
	int type, intra, i16 = 0, cbp, i, mask;

	m->nparts = 0;
	m->cmode = m->dc = 0;
	if (pslice) {
		if (bin(r, 14))
			type = 5 + read_intra_type(r, 17, 0, 0);
		else if (!bin(r, 15))
			type = 3 * bin(r, 16);
		else
			type = 2 - bin(r, 17);
		intra = type >= 5;
		if (intra)
			type -= 5;
	} else {
		int inc = ((l->flags & (NB_AVAIL | NB_I4x4)) == NB_AVAIL) +
			  ((t->flags & (NB_AVAIL | NB_I4x4)) == NB_AVAIL);

		type = read_intra_type(r, 3, inc, 1);
		intra = 1;
	}
	m->type = type;

	if (!intra) {
		m->kind = MB_INTER;
		read_inter(r, l, t);
	} else if (type == 25) {
		m->kind = MB_PCM;
		m->cbp = 0x2f;
		m->dc = 7;
		r->last_dqp = 0;
		r->st.pcm_mbs++;
		return read_pcm(r);
	} else {
		i16 = type != 0;
		m->kind = i16 ? MB_I16 : MB_I4;
		if (!i16)
			for (i = 0; i < 16; i++) {
				int v = 8;		/* "as predicted" */

				if (!bin(r, 68)) {
					v = bin(r, 69);
					v |= bin(r, 69) << 1;
					v |= bin(r, 69) << 2;
				}
				m->i4code[i] = v;
			}
		if (bin(r, 64 + l->cmode + t->cmode)) {
			m->cmode = 1;
			if (bin(r, 67))
				m->cmode = 2 + bin(r, 67);
		}
		memset(r->mvd, 0, sizeof(r->mvd));
	}

	if (i16) {
		static const uint8_t cc[3] = { 0, 16, 32 };

		cbp = (type >= 13 ? 15 : 0) | cc[((type - 1) >> 2) % 3];
	} else {
		cbp = read_cbp(r, l, t);
	}
	m->cbp = cbp;

	mask = intra ? 0x7f : 0x1f;
	clear4(r->nz);
	clear4(r->nz + 12);		/* overlaps: 28 bytes */
	clear4(r->nzc[0]);
	((word *)r->nzc)[4] = ((word *)r->nzc)[5] = 0;
	clear4(m->n_words);
	clear4(m->n_words + 4);
	m->nslots = 0;
	if (!cbp && !i16) {
		r->last_dqp = 0;
		return 0;
	}

	{
		uint8_t *nz = r->nz;
		int q;

		r->last_dqp = read_dqp(r);
		q = r->qp + r->last_dqp;
		r->qp = q < 0 ? q + 52 : q > 51 ? q - 52 : q;
		r->bad |= (unsigned)r->qp > 51;

		memcpy(nz + 1, t->nz, 4);
		nz[5] = l->nz[0]; nz[10] = l->nz[1];
		nz[15] = l->nz[2]; nz[20] = l->nz[3];

		if (i16) {
			int a = l->flags & NB_AVAIL ? l->dc & 1 : 1;
			int b = t->flags & NB_AVAIL ? t->dc & 1 : 1;

			m->nC[B_DC] = calc_nc(nz[5], nz[1]);
			if (bin(r, 85 + a + 2 * b)) {
				new_block(r, CAT_I16DC, B_DC);
				m->dc = 1;
			}
			if (cbp & 15)
				for (i = 0; i < 16; i++)
					block(r, CAT_I16AC, B_LUMA + i,
					      nz + blk5[i], 5, mask);
		} else {
			for (i = 0; i < 16; i++) {
				if (!(cbp >> (i >> 2) & 1)) {
					i |= 3;
					continue;
				}
				block(r, CAT_L4x4, B_LUMA + i, nz + blk5[i], 5,
				      mask);
			}
		}
	}

	if (cbp >> 4) {
		for (i = 0; i < 2; i++) {
			int f = 2 << i;
			int a = l->flags & NB_AVAIL ? (l->dc & f) != 0 : intra;
			int b = t->flags & NB_AVAIL ? (t->dc & f) != 0 : intra;

			if (bin(r, 85 + 12 + a + 2 * b)) {
				new_block(r, CAT_CDC, B_CDC + i);
				m->dc |= f;
			}
		}
	}
	if (cbp >> 4 == 2) {
		for (i = 0; i < 2; i++) {
			uint8_t *c = r->nzc[i];
			int b = B_CAC + 4 * i;

			c[1] = t->nzc[2 * i]; c[2] = t->nzc[2 * i + 1];
			c[3] = l->nzc[2 * i]; c[6] = l->nzc[2 * i + 1];
			block(r, CAT_CAC, b, c + 4, 3, mask);
			block(r, CAT_CAC, b + 1, c + 5, 3, mask);
			block(r, CAT_CAC, b + 2, c + 7, 3, mask);
			block(r, CAT_CAC, b + 3, c + 8, 3, mask);
		}
	}
	return 0;
}

static inline void add_reach(struct mb *m, const struct part *q)
{
	int x = 4 * q->x + (q->mv.x >> 2), e = x + 4 * q->w;

	if (q->mv.x & 3) {		/* six-tap filter */
		x -= 2;
		e += 3;
	}
	if (x < m->xmin)
		m->xmin = x;
	if (e > m->xmax)
		m->xmax = e;
}

/* Real vectors and intra modes of the parsed macroblock (split mode only) */
static void reconstruct(struct h264_recode *r, const struct nb *l,
			const struct nb *t, const struct nbc *tr,
			const struct nbc *tl)
{
	struct mb *m = &r->m;
	int i;

	if (m->kind == MB_SKIP) {
		static const struct part whole = { .w = 4, .h = 4 };

		m->part[0] = whole;
		m->part[0].mv = mvp_skip(l, t, tr, tl);
		m->type = 0;
		m->nparts = 1;
		m->xmin = m->xmax = 0;
		add_reach(m, &m->part[0]);
	} else if (m->kind == MB_INTER && m->type == 0) {
		struct mv p = mvp_16x16(m->ref[0], l, t, tr, tl);

		m->part[0].mv.x = p.x + m->part[0].mvd.x;
		m->part[0].mv.y = p.y + m->part[0].mvd.y;
		add_reach(m, &m->part[0]);
	} else if (m->kind == MB_INTER) {
		mvcache_init(&r->mc, l, t, tr, tl);
		for (i = 0; i < m->nparts; i++) {
			struct part *q = &m->part[i];
			struct mv p = mvp_part(&r->mc, q);

			q->mv.x = p.x + q->mvd.x;
			q->mv.y = p.y + q->mvd.y;
			mvcache_set(&r->mc, q);
			add_reach(m, q);
		}
	} else if (m->kind == MB_I4) {
		int8_t *c = r->i4;

		for (i = 0; i < 4; i++) {
			c[C5(i, -1)] = t->i4m[i];
			c[C5(-1, i)] = l->i4m[i];
		}
		for (i = 0; i < 16; i++) {
			int p = blk5[i], a = c[p - 1], b = c[p - 5];
			int pred = a < b ? a : b, v = m->i4code[i];

			if (pred < 0)
				pred = 2;
			c[p] = v == 8 ? pred : v + (v >= pred);
		}
	}
}

/* Store what the neighbours to the right and below need */
static void publish(struct h264_recode *r, struct nb *t)
{
	struct nb *left = &r->left;
	const struct mb *m = &r->m;
	int i;

	if (m->kind == MB_SKIP || m->kind == MB_PCM) {
		int pcm = m->kind == MB_PCM;

		word *w = (word *)left;

		for (i = 0; i < 6; i++)
			w[i] = 0;
		left->flags = pcm ? NB_AVAIL | NB_INTRA : NB_AVAIL | NB_SKIP;
		if (pcm) {
			left->cbp = 0x2f;
			left->dc = 7;
			memset(left->nz, 16, 8);
			memset(left->refi, -1, 2);
		}
		if (r->nstrips > 1) {
			static const struct mv zero;
			struct mv v = pcm ? zero : m->part[0].mv;

			for (i = 0; i < 4; i++) {
				left->i4m[i] = pcm ? 2 : r->inter_i4m;
				left->mv[i] = v;
			}
		}
		*t = *left;
		return;
	}

	t->flags = left->flags = NB_AVAIL | (m->kind != MB_INTER ? NB_INTRA : 0) |
				 (m->kind == MB_I4 ? NB_I4x4 : 0);
	t->cbp = left->cbp = m->cbp;
	t->cmode = left->cmode = m->cmode != 0;
	t->dc = left->dc = m->dc;
	memcpy(t->nz, r->nz + C5(0,3), 4);
	left->nz[0] = r->nz[C5(3,0)]; left->nz[1] = r->nz[C5(3,1)];
	left->nz[2] = r->nz[C5(3,2)]; left->nz[3] = r->nz[C5(3,3)];
	t->nzc[0] = r->nzc[0][7]; t->nzc[1] = r->nzc[0][8];
	t->nzc[2] = r->nzc[1][7]; t->nzc[3] = r->nzc[1][8];
	left->nzc[0] = r->nzc[0][5]; left->nzc[1] = r->nzc[0][8];
	left->nzc[2] = r->nzc[1][5]; left->nzc[3] = r->nzc[1][8];
	memcpy(t->mvd, r->mvd + C5(0,3), 8);
	left->mvd[0] = r->mvd[C5(3,0)]; left->mvd[1] = r->mvd[C5(3,1)];
	left->mvd[2] = r->mvd[C5(3,2)]; left->mvd[3] = r->mvd[C5(3,3)];
	if (m->kind == MB_INTER) {
		t->refi[0] = m->ref[2]; t->refi[1] = m->ref[3];
		left->refi[0] = m->ref[1]; left->refi[1] = m->ref[3];
	} else {
		memset(t->refi, -1, 2);
		memset(left->refi, -1, 2);
	}
	if (r->nstrips == 1)
		return;
	if (m->kind == MB_INTER) {
		int v = r->inter_i4m;

		if (m->type == 0) {
			struct mv mv = m->part[0].mv;

			for (i = 0; i < 4; i++)
				t->mv[i] = left->mv[i] = mv;
		} else {
			for (i = 0; i < 4; i++) {
				t->mv[i] = r->mc.mv[M6(i, 3)];
				left->mv[i] = r->mc.mv[M6(3, i)];
			}
		}
		for (i = 0; i < 4; i++)
			t->i4m[i] = left->i4m[i] = v;
	} else {
		static const struct mv zero;

		for (i = 0; i < 4; i++) {
			int a = 2, b = 2;

			if (m->kind == MB_I4) {
				a = r->i4[C5(i, 3)];
				b = r->i4[C5(3, i)];
			}
			t->i4m[i] = a;
			left->i4m[i] = b;
			t->mv[i] = left->mv[i] = zero;
		}
	}
}

/* ---- macroblock writer ---------------------------------------------------- */

static void put_residual(struct h264_recode *r, struct bw *w, int cbp,
			 const uint8_t *nC)
{
	const struct mb *m = &r->m;
	int i, i16 = m->kind == MB_I16;

	if (i16)
		put_block(r, w, &m->b[m->slot[B_DC]], m->n[B_DC], nC[B_DC],
			  16);
	for (i = B_LUMA; i < B_LUMA + 16; i++) {
		if (!(cbp >> ((i - B_LUMA) >> 2) & 1)) {
			i += 3;
			continue;
		}
		put_block(r, w, &m->b[m->slot[i]], m->n[i], nC[i], 16 - i16);
	}
	if (cbp >> 4)
		for (i = B_CDC; i < B_CDC + 2; i++)
			put_block(r, w, &m->b[m->slot[i]], m->n[i], -1, 4);
	if (cbp >> 4 == 2)
		for (i = B_CAC; i < B_CAC + 8; i++)
			put_block(r, w, &m->b[m->slot[i]], m->n[i], nC[i], 15);
}

static void put_pcm(struct h264_recode *r, struct strip *s, const uint8_t *p)
{
	struct bw *w = &s->w;
	int i;

	put_ue(w, 25 + 5 * r->pslice);
	bw_align0(w);
	for (i = 0; i < 384; i++)
		put(w, 8, p ? p[i] : 128);
}

/* Write r->m to a strip. ref: output ref_idx per 8x8; d: what to code
 * differently from the input because the neighbours are not the same. */
static void put_mb(struct h264_recode *r, struct strip *s, const int8_t *ref,
		   const struct ctxdiff *d)
{
	const struct mb *m = &r->m;
	struct bw *w = &s->w;
	const uint8_t *nC = d ? d->nC : m->nC;
	int cbp = m->cbp, i;

	if (r->pslice) {
		put_ue(w, s->skip_run);
		s->skip_run = 0;
	}
	if (m->kind == MB_PCM) {
		put_pcm(r, s, m->pcm);
		return;
	}
	if (m->kind == MB_INTER || m->kind == MB_SKIP) {
		int type = m->type, n = m->nparts;

		put_ue(w, type);
		if (type == 3)
			for (i = 0; i < 4; i++)
				put_ue(w, m->sub[i]);
		if (s->nref > 1) {
			static const uint8_t cnt[4] = { 1, 2, 2, 4 };

			for (i = 0; i < cnt[type]; i++) {
				int v = ref[type == 1 ? 2 * i : i];

				if (s->nref == 2)
					put(w, 1, v ^ 1);
				else
					put_ue(w, v);
			}
		}
		for (i = 0; i < n; i++) {
			struct mv v = d ? d->mvd[i] : m->part[i].mvd;

			put_se(w, v.x);
			put_se(w, v.y);
		}
	} else {
		put_ue(w, m->type + 5 * r->pslice);
		if (m->kind == MB_I4)
			for (i = 0; i < 16; i++) {
				int v = d ? d->i4code[i] : m->i4code[i];

				put(w, v == 8 ? 1 : 4, v == 8 ? 1 : v);
			}
		put_ue(w, m->cmode);
	}
	if (m->kind != MB_I16) {
		/* A macroblock without residual inherits the QP of the one
		 * before it, and that sets its deblocking strength. If the cut
		 * changed that, claim an (empty) residual to send a QP. */
		if (!cbp && s->qp != r->qp)
			cbp = 1;
		put_ue(w, m->kind == MB_I4 ? cbp_intra[cbp] : cbp_inter[cbp]);
		if (!cbp)
			return;
	}
	i = r->qp - s->qp;
	put_se(w, i > 25 ? i - 52 : i < -26 ? i + 52 : i);
	s->qp = r->qp;
	put_residual(r, w, cbp, nC);
}

/* ---- strips ----------------------------------------------------------------
 * A strip is a picture of its own, so macroblocks at its left and right edge
 * lose neighbours. Everything that is predicted from those (vectors, intra
 * modes, coefficient counts, QP) is re-derived so the decoder still arrives at
 * the original values.
 *
 * Pixels on the far side of a cut:
 * - in reference pictures they exist in the neighbouring strip's picture,
 *   which is just another reference for the decoder. Point there, with the
 *   vector shifted by the distance between the strips.
 * - for intra prediction in the first column they were just decoded as part of
 *   the strip to the left. The macroblock becomes I_PCM and the caller of
 *   h264_recode_strip() lends us the samples.
 * Neither is exact right at the edge of a strip (no deblocking across it, and
 * the copied samples are deblocked already), hence the overlap. */

enum { WHERE_OWN, WHERE_RIGHT, WHERE_LEFT };
#define SREF(ref, where)	((ref) | (where) << 5)

/* Which strip's reference picture has pixels x0..x1 of the full picture? */
static int find_ref(const struct h264_recode *r, const struct strip *s, int ref,
		    int c, int x0, int x1)
{
	int k = s - r->strip, where, best = WHERE_OWN, least = 1 << 30;

	/* What is inexact anyway may as well stay in its own strip. */
	if ((c == 0 || c >= s->mbw - 2) && x0 >= s->x * 16 &&
	    x1 <= (s->x + s->mbw) * 16)
		return WHERE_OWN;
	for (where = WHERE_OWN; where <= WHERE_LEFT; where++) {
		const struct strip *o = s + (where == WHERE_RIGHT) -
					(where == WHERE_LEFT);
		int miss = 0;

		if ((where == WHERE_RIGHT && k == r->nstrips - 1) ||
		    (where == WHERE_LEFT && k == 0) || s->map[ref][where] < 0)
			continue;
		if (x0 < o->lo)
			miss += o->lo - x0;
		if (x1 > o->hi)
			miss += x1 - o->hi;
		if (!miss)
			return where;
		if (miss < least) {
			least = miss;
			best = where;
		}
	}
	return best;
}

/* Choose references for all partitions; q gets a copy with sref and vectors as
 * the decoder will see them. Returns nonzero if any left its own strip. */
static int find_refs(const struct h264_recode *r, const struct strip *s, int c,
		     struct part *out)
{
	const struct mb *m = &r->m;
	int n = m->nparts, i, j, moved = 0;

	for (i = 0; i < n; i = j) {
		int x0 = 1 << 30, x1 = -(1 << 30), where, dx;

		/* sub-partitions of one 8x8 share their reference */
		for (j = i; j < n; j++) {
			const struct part *q = &m->part[j];
			int x = (s->x + c) * 16 + 4 * q->x + (q->mv.x >> 2);
			int f = (q->mv.x & 3) != 0;

			if (j > i && (m->type != 3 ||
				      (q->x >> 1) != (m->part[i].x >> 1) ||
				      (q->y >> 1) != (m->part[i].y >> 1)))
				break;
			if (x - 2 * f < x0)
				x0 = x - 2 * f;
			if (x + 4 * q->w + 3 * f > x1)
				x1 = x + 4 * q->w + 3 * f;
		}
		where = find_ref(r, s, m->part[i].ref, c, x0, x1);
		moved |= where;
		dx = where == WHERE_RIGHT ? s[0].x - s[1].x :
		     where == WHERE_LEFT ? s[0].x - s[-1].x : 0;
		for (; i < j; i++) {
			out[i] = m->part[i];
			out[i].ref = SREF(m->part[i].ref, where);
			out[i].mv.x += 64 * dx;
		}
	}
	return moved;
}

/* Neighbour as seen from inside a strip */
static const struct nb *strip_nb(const struct nb *n, int gone, int st,
				 const struct mvedge *e, struct nb *tmp)
{
	if (gone || !(n->flags & NB_AVAIL))
		return &nb_none;
	if (st == ST_PCM)
		return &nb_pcm;
	if (st == ST_SAME)
		return n;
	*tmp = *n;
	memcpy(tmp->refi, e->refi, sizeof(e->refi));
	memcpy(tmp->mv, e->mv, sizeof(e->mv));
	return tmp;
}

static struct nbc strip_nbc(const struct nbc *n, int gone, int st, int ref,
			    struct mv mv)
{
	struct nbc o = *n;

	if (gone || n->ref == -2) {
		o = nbc_none;
	} else if (st == ST_PCM) {
		o.ref = -1;
		o.mv.x = o.mv.y = 0;
	} else if (st == ST_MOVED) {
		o.ref = ref;
		o.mv = mv;
	}
	return o;
}

static int put_strip_mb_slow(struct h264_recode *r, struct strip *s, int c, int row,
			const struct nb *l, const struct nb *t,
			const struct nbc *tr, const struct nbc *tl)
{
	struct mb *m = &r->m;
	struct ctxdiff d;
	struct part part[16];
	const struct nb *sl, *st;
	struct nb tmpl, tmpt;
	struct nbc str, stl, tl_mv = s->tl_mv;
	int last = c == s->mbw - 1, tl_st = s->tl_st, moved = 0, i;
	int inter = m->kind == MB_SKIP || m->kind == MB_INTER;
	int left_st = s->left_st, top_st = s->top_st[c];

	/* the state of the row above is consumed left to right */
	s->tl_st = top_st;
	if (top_st == ST_MOVED) {
		s->tl_mv.ref = s->top_mv[c].refi[1];
		s->tl_mv.mv = s->top_mv[c].mv[3];
	}

	if ((m->kind == MB_I4 || m->kind == MB_I16) && c == 0 &&
	    (l->flags & NB_AVAIL)) {
		struct pcmfix *f;

		if (s->nfix == MAX_FIX)
			return H264_RECODE_ENOSPC;
		if (r->pslice) {
			put_ue(&s->w, s->skip_run);
			s->skip_run = 0;
		}
		put_pcm(r, s, NULL);
		f = &s->fix[s->nfix++];
		f->end = (uint8_t *)s->w.base - (uint8_t *)s->buf +
			 bw_bits(&s->w) / 8;
		f->col = c;
		f->row = row;
		r->st.pcm_fixes++;
		s->left_st = s->top_st[c] = ST_PCM;
		return 0;
	}

	if (m->kind == MB_SKIP) {
		clear4(m->n_words);
		clear4(m->n_words + 4);
	}
	if (inter) {
		for (i = 0; i < 4 && m->kind == MB_INTER; i++)
			if (s->map[m->ref[i]][WHERE_OWN] < 0)
				return unsup(r, "refers too many pictures back; set the encoder to 1 reference frame");
		moved = find_refs(r, s, c, part);
	}
	for (i = 0; i < 4; i++)
		d.ref[i] = m->kind == MB_INTER ? s->map[m->ref[i]][WHERE_OWN] : 0;

	if (!(moved || (c == 0 && (l->flags & NB_AVAIL)) ||
	      (last && tr->ref != -2) || left_st || top_st || tl_st ||
	      (!last && s->top_st[c + 1]) ||
	      (s->qp != r->qp && !m->cbp && m->kind != MB_I16))) {
		/* nothing around this macroblock changed */
		if (m->kind == MB_SKIP)
			s->skip_run++;
		else
			put_mb(r, s, d.ref, NULL);
		s->left_st = s->top_st[c] = ST_SAME;
		return 0;
	}

	sl = strip_nb(l, c == 0, left_st, &s->left_mv, &tmpl);
	st = strip_nb(t, 0, top_st, &s->top_mv[c], &tmpt);
	str = strip_nbc(tr, last, last ? 0 : s->top_st[c + 1],
			s->top_mv[c + 1].refi[0], s->top_mv[c + 1].mv[0]);
	stl = strip_nbc(tl, c == 0, tl_st, tl_mv.ref, tl_mv.mv);
	s->left_st = s->top_st[c] = moved ? ST_MOVED : ST_SAME;

	if (m->kind == MB_SKIP && !moved && s->qp == r->qp) {
		struct mv p = mvp_skip(sl, st, &str, &stl);

		if (same_mv(p, part[0].mv)) {
			s->skip_run++;
			return 0;
		}
	}
	if (inter) {
		struct mvcache mc;
		int n = m->nparts;

		mvcache_init(&mc, sl, st, &str, &stl);
		for (i = 0; i < n; i++) {
			const struct part *q = &part[i];
			struct mv p = mvp_part(&mc, q);

			d.mvd[i].x = q->mv.x - p.x;
			d.mvd[i].y = q->mv.y - p.y;
			mvcache_set(&mc, q);
		}
		for (i = 0; i < 4; i++) {
			int ref = mc.ref[M6((i & 1) * 2, i & 2)];

			d.ref[i] = s->map[ref & 31][ref >> 5];
		}
		if (moved) {
			struct mvedge *e = &s->top_mv[c];

			for (i = 0; i < 4; i++) {
				e->refi[i >> 1] = mc.ref[M6(i, 3)];
				e->mv[i] = mc.mv[M6(i, 3)];
			}
			e = &s->left_mv;
			for (i = 0; i < 4; i++) {
				e->refi[i >> 1] = mc.ref[M6(3, i)];
				e->mv[i] = mc.mv[M6(3, i)];
			}
		}
	} else if (m->kind == MB_I4) {
		int8_t e[25];

		memcpy(e, r->i4, 25);
		for (i = 0; i < 4; i++) {
			e[C5(i, -1)] = st->i4m[i];
			e[C5(-1, i)] = sl->i4m[i];
		}
		for (i = 0; i < 16; i++) {
			int p = blk5[i], a = e[p - 1], b = e[p - 5];
			int pred = a < b ? a : b, v = e[p];

			if (pred < 0)
				pred = 2;
			d.i4code[i] = v == pred ? 8 : v - (v > pred);
		}
	}

	{
		uint8_t nz[25], nzc[9];

		memset(nz, 0, 25);
		memcpy(nz + 1, st->nz, 4);
		for (i = 0; i < 4; i++)
			nz[C5(-1, i)] = sl->nz[i];
		d.nC[B_DC] = calc_nc(nz[C5(-1, 0)], nz[C5(0, -1)]);
		for (i = 0; i < 16; i++) {
			int p = blk5[i];

			d.nC[B_LUMA + i] = calc_nc(nz[p - 1], nz[p - 5]);
			nz[p] = m->n[B_LUMA + i];
		}
		for (i = 0; i < 8; i++) {
			static const uint8_t blk3[4] = { 4, 5, 7, 8 };
			int p = blk3[i & 3], j = i >> 2;

			if (!(i & 3)) {
				nzc[1] = st->nzc[2 * j];
				nzc[2] = st->nzc[2 * j + 1];
				nzc[3] = sl->nzc[2 * j];
				nzc[6] = sl->nzc[2 * j + 1];
			}
			d.nC[B_CAC + i] = calc_nc(nzc[p - 1], nzc[p - 3]);
			nzc[p] = m->n[B_CAC + i];
		}
	}
	put_mb(r, s, d.ref, &d);
	return 0;
}

static inline int put_strip_mb(struct h264_recode *r, struct strip *s, int c,
			       int row, const struct nb *l, const struct nb *t,
			       const struct nbc *tr, const struct nbc *tl)
{
	const struct mb *m = &r->m;
	int x = (s->x + c) * 16;

	/* Nearly all macroblocks: away from the cuts, nothing changed around
	 * them and their references are in their own strip. */
	if (c && c < s->mbw - 1 &&
	    !(s->left_st | s->top_st[c] | s->tl_st | s->top_st[c + 1]) &&
	    (m->kind > MB_INTER ||
	     (x + m->xmin >= s->lo && x + m->xmax <= s->hi)) &&
	    (s->qp == r->qp || m->cbp || m->kind == MB_I16)) {
		int8_t ref[4];

		if (m->kind == MB_INTER) {
			int a = ref[0] = s->map[m->ref[0]][WHERE_OWN];
			int b = ref[1] = s->map[m->ref[1]][WHERE_OWN];

			a |= ref[2] = s->map[m->ref[2]][WHERE_OWN];
			b |= ref[3] = s->map[m->ref[3]][WHERE_OWN];
			if ((a | b) < 0)
				return put_strip_mb_slow(r, s, c, row, l, t,
							 tr, tl);
		}
		put_mb(r, s, ref, NULL);
		return 0;
	}
	return put_strip_mb_slow(r, s, c, row, l, t, tr, tl);
}

static void strip_header(struct h264_recode *r, struct strip *s, int first_mb);

/* A skipped macroblock: a third to nine tenths of a P picture */
static int split_skip(struct h264_recode *r, const uint8_t *cover, int x,
		      int row, const struct nb *l, struct nb *t,
		      const struct nb *top, const struct nbc *tl,
		      const struct nbc *tr)
{
	struct mv v = mvp_skip(l, top, tr, tl);
	struct nb *left = &r->left;
	word *w = (word *)left, i4m = 0x01010101u * (uint8_t)r->inter_i4m;
	int k, x0 = 16 * x + (v.x >> 2) - 2, rc;

	for (k = 0; k < 2 && cover[k] != NO_STRIP; k++) {
		struct strip *s = &r->strip[cover[k]];
		int c = x - s->x;

		if (likely(s->open && c && c < s->mbw - 1 &&
			   !(s->left_st | s->top_st[c] | s->tl_st |
			     s->top_st[c + 1]) &&
			   x0 >= s->lo && x0 + 21 <= s->hi && s->qp == r->qp)) {
			s->skip_run++;
			continue;
		}
		if (!s->open)
			strip_header(r, s, row * s->mbw + c);
		reconstruct(r, l, top, tr, tl);
		rc = put_strip_mb_slow(r, s, c, row, l, top, tr, tl);
		if (rc < 0)
			return rc;
	}

	left->flags = NB_AVAIL | NB_SKIP;
	left->cbp = left->cmode = left->dc = 0;
	w[1] = w[2] = w[3] = w[4] = w[5] = 0;
	w[6] = i4m;
	left->mv[0] = left->mv[1] = left->mv[2] = left->mv[3] = v;
	*t = *left;
	return 0;
}

static int slice_data(struct h264_recode *r, const struct sps *sps,
		      unsigned first_mb)
{
	unsigned mbw = sps->mbw, nmb = mbw * sps->mbh, mb = first_mb;
	unsigned x = mb % mbw, row = mb / mbw;
	int split = r->nstrips > 1, k, rc;
	struct nbc tl = nbc_none, tr = nbc_none, next_tl;

	_Static_assert(sizeof(struct nb) == 44 && offsetof(struct nb, i4m) == 24,
		       "split_skip() fills struct nb by words");
	r->last_dqp = 0;
	r->bad = 0;
	for (;;) {
		const struct nb *l = x && mb > first_mb ? &r->left : &nb_none;
		const struct nb *t = mb >= first_mb + mbw ? &r->top[x] : &nb_none;
		int skip;

		if (unlikely(mb >= nmb || eng_p > r->pend + 8))
			return H264_RECODE_ECORRUPT;

		skip = r->pslice &&
		       bin(r, 11 + ((l->flags & (NB_AVAIL | NB_SKIP)) == NB_AVAIL) +
			       ((t->flags & (NB_AVAIL | NB_SKIP)) == NB_AVAIL));
		if (skip) {
			r->m.kind = MB_SKIP;
			r->m.cbp = 0;
			r->last_dqp = 0;
			r->st.skipped_mbs++;
		} else if (macroblock(r, r->pslice, l, t) < 0 || r->bad) {
			return H264_RECODE_ECORRUPT;
		}

		if (!split) {
			struct strip *s = r->strip;

			if (skip) {
				s->skip_run++;
			} else {
				put_mb(r, s, r->m.ref, NULL);
				if (unlikely(s->w.end - s->w.p < MB_WORDS))
					return H264_RECODE_ENOSPC;
			}
			publish(r, &r->top[x]);
			goto next;
		}

		tr.ref = -2;
		if (x + 1 < mbw && mb + 1 >= first_mb + mbw) {
			tr.ref = r->top[x + 1].refi[0];
			tr.mv = r->top[x + 1].mv[0];
		}
		next_tl.ref = t->refi[1];
		next_tl.mv = t->mv[3];
		if (skip) {
			rc = split_skip(r, r->cover[x], x, row, l, &r->top[x],
					t, &tl, &tr);
			if (rc < 0)
				return rc;
		} else {
			reconstruct(r, l, t, &tr, &tl);
			for (k = 0; k < 2 && r->cover[x][k] != NO_STRIP; k++) {
				struct strip *s = &r->strip[r->cover[x][k]];
				int c = x - s->x;

				if (!s->open)
					strip_header(r, s, row * s->mbw + c);
				rc = put_strip_mb(r, s, c, row, l, t, &tr, &tl);
				if (rc < 0)
					return rc;
				if (unlikely(s->w.end - s->w.p < MB_WORDS))
					return H264_RECODE_ENOSPC;
			}
			publish(r, &r->top[x]);
		}
		tl = next_tl;
next:
		mb++;
		if (++x == mbw) {
			x = 0;
			row++;
			tl.ref = -2;
		}
		if (terminate())
			break;
	}
	r->st.mbs += mb - first_mb;
	r->next_mb = mb;
	r->complete = mb == nmb;
	for (k = 0; k < r->nstrips; k++) {
		struct strip *s = &r->strip[k];

		if (s->skip_run)
			put_ue(&s->w, s->skip_run);
		s->skip_run = 0;
	}
	return 0;
}

#define VPU_MAX_MBW	45
#define VPU_MAX_MBS	1620
#define VPU_MAX_DPB_MBS	8100
#define STRIP_LOG2_FN	8
#define STRIP_LOG2_POC	8

/* ---- parameter sets ------------------------------------------------------- */

/* rbsp (bytes long) -> Annex-B NAL at out */
static int emit(const uint32_t *rbsp, int bytes, uint8_t *out, int out_max)
{
	const uint8_t *s = (const uint8_t *)rbsp, *e = s + bytes;
	uint8_t *d = out;
	int zeros = 0;

	if (out_max < bytes + bytes / 2 + 8)
		return H264_RECODE_ENOSPC;
	*d++ = 0; *d++ = 0; *d++ = 0; *d++ = 1;
	while (s < e) {
		uint8_t c = *s++;

		if (zeros == 2) {
			if (c <= 3)
				*d++ = 3;
			zeros = 0;
		}
		*d++ = c;
		zeros = c ? 0 : zeros + 1;
	}
	return d - out;
}

static int skip_scaling_list(struct br *b, int n)
{
	int last = 8, next = 8, i, flat = 1;

	for (i = 0; i < n; i++) {
		if (next)
			next = (last + get_se(b) + 256) & 255;
		if (i == 0 && next == 0)
			return 0;	/* default (non-flat) matrix */
		if (next)
			last = next;
		if (last != 16)
			flat = 0;
	}
	return flat;
}

/* Decide how to cut pictures of this size up, if at all. The firmware takes
 * at most 45 macroblocks per row, 1620 per picture, and refuses more
 * reference frames than fit in 8100 macroblocks. */
static int setup_strips(struct h264_recode *r, const struct sps *s)
{
	int maxw = VPU_MAX_MBS / s->mbh, k, n = 1, w = s->mbw;

	if (maxw > VPU_MAX_MBW)
		maxw = VPU_MAX_MBW;
	if (r->split && s->mbw > maxw) {
		do {
			n++;
			w = (s->mbw + (n - 1) * MIN_OVERLAP + n - 1) / n;
		} while (w > maxw && n < H264_RECODE_MAX_STRIPS);
		if (w > maxw)
			return unsup(r, "picture too large to decode in strips");
		/* one more, so that the last use of a strip's neighbours in
		 * the previous picture comes before they leave the window */
		k = n * (s->num_ref_frames ? s->num_ref_frames : 1);
		r->window = VPU_MAX_DPB_MBS / (w * s->mbh);
		if (r->window > 16)
			r->window = 16;
		if (r->window > k + 1)
			r->window = k + 1;
		/* Encoders often announce more references than they use, so
		 * only complain (in put_strip_mb) when one is out of reach. */
		if (r->window < n + 1)
			return unsup(r, "picture too large to decode in strips");
	}
	if (n == r->nstrips && w == r->strip[0].mbw &&
	    s->mbw * 16 == r->cur_w && s->mbh * 16 == r->cur_h)
		return 0;

	r->pic_open = 0;
	r->need_idr = 1;
	r->nstrips = 1;
	for (k = 0; k < n; k++) {
		struct strip *t = &r->strip[k];

		if (n > 1 && !t->buf)
			t->buf = malloc(STRIP_WORDS * 4);
		if (n > 1 && !r->out[k].buf)
			r->out[k].buf = malloc(STRIP_WORDS * 4);
		if (n > 1 && (!t->buf || !r->out[k].buf))
			return H264_RECODE_ENOSPC;
		t->mbw = w;
		t->x = n > 1 ? (k * (s->mbw - w) + (n - 1) / 2) / (n - 1) : 0;
		/* The real picture edges behave as in the original. */
		t->lo = k ? (t->x + 1) * 16 : -(1 << 20);
		t->hi = k < n - 1 ? (t->x + w - 2) * 16 : 1 << 20;
	}
	r->nstrips = n;
	for (k = 0; k < s->mbw; k++) {
		int a = 0;

		while (k >= r->strip[a].x + w)
			a++;
		r->cover[k][0] = a;
		r->cover[k][1] = a + 1 < n && k >= r->strip[a + 1].x ? a + 1
								     : NO_STRIP;
	}
	return 0;
}

static int do_sps(struct h264_recode *r, struct br *b, uint8_t *out, int max)
{
	struct sps s;
	struct bw *w = &r->w;
	unsigned id, v;
	int i;

	memset(&s, 0, sizeof(s));
	s.profile = getn(b, 8);
	getn(b, 8);
	s.level = getn(b, 8);
	id = get_ue(b);
	if (id > 31)
		return H264_RECODE_ECORRUPT;
	r->sps[id].valid = 0;
	if (s.profile == 100 || s.profile == 110 || s.profile == 122 ||
	    s.profile == 244 || s.profile == 44) {
		if (get_ue(b) != 1)
			return unsup(r, "chroma format is not 4:2:0");
		if (get_ue(b) || get_ue(b))
			return unsup(r, "bit depth is not 8");
		get1(b);
		if (get1(b))
			for (i = 0; i < 8; i++)
				if (get1(b) && !skip_scaling_list(b, i < 6 ? 16 : 64))
					return unsup(r, "custom scaling matrices");
	}
	s.log2_max_frame_num = (v = get_ue(b)) + 4;
	if (v > 12)
		return H264_RECODE_ECORRUPT;
	s.poc_type = v = get_ue(b);
	if (v > 2)
		return H264_RECODE_ECORRUPT;
	if (v == 0) {
		s.log2_max_poc_lsb = (v = get_ue(b)) + 4;
		if (v > 12)
			return H264_RECODE_ECORRUPT;
	} else if (v == 1) {
		s.delta_pic_order_always_zero = get1(b);
		s.offset_non_ref = get_se(b);
		s.offset_top_bottom = get_se(b);
		s.ncycle = v = get_ue(b);
		if (v > 255)
			return H264_RECODE_ECORRUPT;
		for (i = 0; i < s.ncycle; i++)
			s.offset_ref[i] = get_se(b);
	}
	s.num_ref_frames = v = get_ue(b);
	if (v > 16)
		return H264_RECODE_ECORRUPT;
	s.gaps = get1(b);
	s.mbw = get_ue(b) + 1;
	s.mbh = get_ue(b) + 1;
	if (!get1(b))
		return unsup(r, "interlaced coding");
	get1(b);
	s.crop = get1(b);
	if (s.crop) {
		s.crop_l = get_ue(b); s.crop_r = get_ue(b);
		s.crop_t = get_ue(b); s.crop_b = get_ue(b);
	}
	if (br_overrun(b) || s.mbw < 1 || s.mbh < 1 || s.mbh > 256 ||
	    (s.crop_l | s.crop_r | s.crop_t | s.crop_b) > 4096)
		return H264_RECODE_ECORRUPT;
	r->too_big = s.mbw > VPU_MAX_MBW || s.mbw * s.mbh > VPU_MAX_MBS;
	if (s.mbw > H264_RECODE_MAX_MBW)
		return unsup(r, "picture too wide");
	r->unsup = NULL;
	i = setup_strips(r, &s);
	if (i < 0)
		return i;
	s.valid = 1;
	r->sps[id] = s;
	r->sps_id = id;
	r->cur_w = s.mbw * 16;
	r->cur_h = s.mbh * 16;
	r->vis_w = r->cur_w - 2 * (s.crop_l + s.crop_r);
	r->vis_h = r->cur_h - 2 * (s.crop_t + s.crop_b);
	if (r->nstrips > 1) {
		/* strips are numbered by strip_header() */
		s.log2_max_frame_num = STRIP_LOG2_FN;
		s.poc_type = 0;
		s.log2_max_poc_lsb = STRIP_LOG2_POC;
		s.num_ref_frames = r->window;
		s.gaps = 0;
		s.mbw = r->strip[0].mbw;
		s.crop_l = s.crop_r = 0;
	}

	put(w, 8, 0x67);
	put(w, 8, 66);
	put(w, 8, 0xc0);		/* constraint_set0/1: Baseline and Main */
	put(w, 8, s.level);
	put_ue(w, id);
	put_ue(w, s.log2_max_frame_num - 4);
	put_ue(w, s.poc_type);
	if (s.poc_type == 0) {
		put_ue(w, s.log2_max_poc_lsb - 4);
	} else if (s.poc_type == 1) {
		put(w, 1, s.delta_pic_order_always_zero);
		put_se(w, s.offset_non_ref);
		put_se(w, s.offset_top_bottom);
		put_ue(w, s.ncycle);
		for (i = 0; i < s.ncycle; i++)
			put_se(w, s.offset_ref[i]);
	}
	put_ue(w, s.num_ref_frames);
	put(w, 1, s.gaps);
	put_ue(w, s.mbw - 1);
	put_ue(w, s.mbh - 1);
	put(w, 2, 3);			/* frame_mbs_only, direct_8x8_inference */
	put(w, 1, s.crop);
	if (s.crop) {
		put_ue(w, s.crop_l); put_ue(w, s.crop_r);
		put_ue(w, s.crop_t); put_ue(w, s.crop_b);
	}
	/* Replace the VUI by just a bitstream_restriction saying "no picture
	 * reordering" (true once B pictures are gone), so the decoder outputs
	 * every picture at once instead of filling its DPB first. */
	put(w, 1, 1);
	put(w, 8, 0);			/* aspect .. pic_struct all absent */
	put(w, 1, 1);			/* bitstream_restriction_flag */
	put(w, 1, 1);
	put_ue(w, 0);
	put_ue(w, 0);
	put_ue(w, 12);
	put_ue(w, 12);
	put_ue(w, 0);			/* max_num_reorder_frames */
	put_ue(w, s.num_ref_frames ? s.num_ref_frames : 1);
	return emit(r->rbsp, bw_finish(w), out, max);
}

static int do_pps(struct h264_recode *r, struct br *b, int end, uint8_t *out,
		  int max)
{
	struct pps p;
	struct bw *w = &r->w;
	unsigned id, sid;
	int cqp2;

	memset(&p, 0, sizeof(p));
	id = get_ue(b);
	sid = get_ue(b);
	if (id > 255 || sid > 31)
		return H264_RECODE_ECORRUPT;
	r->pps[id].valid = 0;
	p.sps_id = sid;
	p.cabac = get1(b);
	p.pic_order_present = get1(b);
	r->have_pps = 1;
	r->needs_pps = p.cabac;
	if (get_ue(b))
		return unsup(r, "slice groups");
	p.nref0 = get_ue(b) + 1;
	p.nref1 = get_ue(b) + 1;
	p.weighted_pred = get1(b);
	getn(b, 2);
	p.qp = get_se(b) + 26;
	p.qs = get_se(b) + 26;
	p.chroma_qp = get_se(b);
	p.deblock_ctl = get1(b);
	p.constrained_intra = get1(b);
	p.redundant_pic_cnt = get1(b);
	if (br_overrun(b) || p.nref0 < 1 || p.nref0 > 32)
		return H264_RECODE_ECORRUPT;
	if (b->pos < end) {
		r->needs_pps = 1;	/* a High profile PPS */
		p.t8x8 = get1(b);
		if (get1(b))
			return unsup(r, "custom scaling matrices");
		cqp2 = get_se(b);
		if (cqp2 != p.chroma_qp)
			return unsup(r, "separate Cr QP offset");
	}
	if (p.t8x8)
		return unsup(r, "8x8 transform (High profile); set the camera to Main or Baseline");
	p.valid = 1;
	r->pps[id] = p;
	if (r->nstrips > 1)
		p.pic_order_present = p.redundant_pic_cnt = 0;

	put(w, 8, 0x68);
	put_ue(w, id);
	put_ue(w, sid);
	put(w, 1, 0);			/* CAVLC */
	put(w, 1, p.pic_order_present);
	put_ue(w, 0);
	put_ue(w, p.nref0 - 1);
	put_ue(w, 0);
	put(w, 3, 0);			/* no weighted prediction */
	put_se(w, p.qp - 26);
	put_se(w, p.qs - 26);
	put_se(w, p.chroma_qp);
	put(w, 1, 1);			/* deblocking control always present */
	put(w, 1, p.constrained_intra);
	put(w, 1, p.redundant_pic_cnt);
	return emit(r->rbsp, bw_finish(w), out, max);
}

/* ---- slices --------------------------------------------------------------- */

#define COPY_UE(v)	do { (v) = get_ue(b); \
			     if ((v) > 0x1ffff) return H264_RECODE_ECORRUPT; \
			     put_ue(w, v); } while (0)
#define COPY_SE(v)	do { (v) = get_se(b); put_se(w, v); } while (0)

/* The reference list of a strip: the input's, each entry followed by the same
 * picture's neighbouring strips as far as they are still in the window. */
static void strip_refs(struct h264_recode *r, struct strip *s, unsigned cnt)
{
	int k = s - r->strip, i, where;

	memset(s->map, -1, sizeof(s->map));
	s->nref = 0;
	for (i = 0; i < r->nlist; i++)
		for (where = WHERE_OWN; where <= WHERE_LEFT; where++) {
			int j = k + (where == WHERE_RIGHT) - (where == WHERE_LEFT);
			unsigned ref = r->list[i] + j;

			if (j < 0 || j >= r->nstrips ||
			    (int)(cnt - ref) > r->window ||
			    (where && s->nref + r->nlist - i > 32))
				continue;
			s->map[i][where] = s->nref;
			s->list[s->nref++] = ref;
		}
}

/* Slice header of a strip, whose first macroblock is first_mb */
static void strip_header(struct h264_recode *r, struct strip *s, int first_mb)
{
	struct bw *w = &s->w;
	int k = s - r->strip, i, idr = r->idr && !k;
	unsigned cnt = r->cnt + (r->sh.ref_idc ? k : 0), pred;

	bw_init(w, s->buf + s->used, STRIP_WORDS - s->used);
	s->open = 1;
	s->skip_run = 0;
	s->qp = r->sh.qp;
	s->left_st = s->tl_st = ST_SAME;

	put(w, 8, r->sh.ref_idc << 5 | (idr ? 5 : 1));
	put_ue(w, first_mb);
	put_ue(w, r->sh.slice_type);
	put_ue(w, r->sh.pps_id);
	put(w, STRIP_LOG2_FN, cnt & ((1 << STRIP_LOG2_FN) - 1));
	if (idr)
		put_ue(w, r->idr_id);
	put(w, STRIP_LOG2_POC, (r->poc + 2 * k) & ((1 << STRIP_LOG2_POC) - 1));
	if (r->pslice) {
		strip_refs(r, s, cnt);
		put(w, 1, 1);
		put_ue(w, s->nref - 1);
		put(w, 1, 1);
		for (i = 0, pred = cnt; i < s->nref; i++) {
			unsigned ref = s->list[i];
			int d = pred - ref;

			if (d == 0)
				d = 1 << STRIP_LOG2_FN;
			put_ue(w, d < 0);
			put_ue(w, (d < 0 ? -d : d) - 1);
			pred = ref;
		}
		put_ue(w, 3);
	}
	if (r->sh.ref_idc)
		put(w, idr ? 2 : 1, 0);		/* sliding window */
	put_se(w, r->sh.qp_delta);
	put_ue(w, r->sh.idc);
	if (r->sh.idc != 1) {
		put_se(w, r->sh.alpha);
		put_se(w, r->sh.beta);
	}
}

/* RefPicList0 of the input, expressed as output picture counts */
static int ref_list_init(struct h264_recode *r)
{
	int i;

	r->nlist = r->nrefs < r->nref ? r->nrefs : r->nref;
	for (i = 0; i < r->nlist; i++)
		r->list[i] = r->refs[i].cnt;
	return r->nlist ? 0 : -1;
}

/* One ref_pic_list_modification: put short-term picture pic_num at idx */
static int ref_list_move(struct h264_recode *r, int idx, unsigned fn)
{
	unsigned cnt, prev;
	int i;

	for (i = 0; i < r->nrefs && r->refs[i].fn != fn; i++)
		;
	if (i == r->nrefs || idx >= r->nref)
		return -1;
	cnt = r->refs[i].cnt;
	/* insert, dropping a later duplicate */
	for (i = idx, prev = cnt; i < r->nlist; i++) {
		unsigned t = r->list[i];

		r->list[i] = prev;
		prev = t;
		if (t == cnt)
			break;
	}
	if (i == r->nlist && r->nlist < r->nref)
		r->list[r->nlist++] = prev;
	return 0;
}

/* Slice bookkeeping of split mode. Pictures are only handed out whole. */
static int split_begin(struct h264_recode *r, unsigned first_mb, unsigned fn,
		       int idr)
{
	int k;

	if (r->pic_open && (first_mb != r->next_mb || fn != r->pic_fn)) {
		r->pic_open = 0;		/* slices are missing */
		r->need_idr = 1;
	}
	if (r->pic_open)
		return 0;
	if (first_mb)
		r->need_idr = 1;
	if (first_mb || (r->need_idr && r->pslice))
		return H264_RECODE_DROPPED;
	/* An I picture will do to start from; send it as an IDR picture. */
	r->idr = idr || r->need_idr;
	if (r->idr) {
		r->nrefs = 0;
		r->cnt = r->poc = 0;
		r->idr_id ^= 1;
		r->need_idr = 0;
	}
	r->pic_fn = fn;
	r->pic_open = 1;
	for (k = 0; k < r->nstrips; k++) {
		struct strip *s = &r->strip[k];

		s->used = s->nnal = s->nfix = s->open = 0;
		bw_init(&s->w, s->buf, STRIP_WORDS);
	}
	return 1;
}

static int split_end(struct h264_recode *r, int rc, const struct sps *s)
{
	int k, i;

	if (rc < 0) {
		r->pic_open = 0;
		r->need_idr = 1;
		return rc;
	}
	for (k = 0; k < r->nstrips; k++) {
		struct strip *t = &r->strip[k];

		if (!t->open)
			continue;
		if (t->nnal == MAX_NAL)
			return split_end(r, H264_RECODE_ENOSPC, s);
		t->nal[t->nnal].start = t->used;
		t->nal[t->nnal].bytes = bw_finish(&t->w);
		t->used += (t->nal[t->nnal++].bytes + 3) / 4;
		t->open = 0;
	}
	if (r->next_mb < (unsigned)(s->mbw * s->mbh))
		return H264_RECODE_DROPPED;
	r->pic_open = 0;
	if (r->sh.ref_idc) {
		int max = s->num_ref_frames ? s->num_ref_frames : 1;

		for (i = max - 1; i > 0; i--)
			r->refs[i] = r->refs[i - 1];
		r->refs[0].fn = r->pic_fn;
		r->refs[0].cnt = r->cnt;
		r->nrefs += r->nrefs < max;
		r->cnt += r->nstrips;
	}
	r->poc += 2 * r->nstrips;
	return H264_RECODE_PICTURE;
}

static int do_slice(struct h264_recode *r, int hdr, struct br *b, int end,
		    uint8_t *out, int max)
{
	int type = hdr & 31, ref_idc = hdr >> 5 & 3;
	const struct sps *s;
	const struct pps *p;
	struct bw *w = &r->w;
	unsigned first_mb, slice_type, pps_id, v, fn;
	int pslice, cabac_idc = 0, qp, sv, i, split = r->nstrips > 1, rc;

	first_mb = get_ue(b);
	slice_type = get_ue(b);
	pps_id = get_ue(b);
	if (slice_type > 9 || pps_id > 255)
		return H264_RECODE_ECORRUPT;
	p = &r->pps[pps_id];
	s = &r->sps[p->sps_id];
	if (!p->valid || !s->valid)
		return r->unsup ? H264_RECODE_EUNSUP : H264_RECODE_DROPPED;
	if (first_mb >= (unsigned)(s->mbw * s->mbh))
		return H264_RECODE_ECORRUPT;

	switch (slice_type % 5) {
	case 0: pslice = 1; break;
	case 2: pslice = 0; break;
	case 1:
		if (ref_idc)
			r->st.dropped_ref_b++;
		else
			r->st.dropped_b++;
		return H264_RECODE_DROPPED;
	default:
		return unsup(r, "SP/SI slices");
	}

	put(w, 8, hdr);
	put_ue(w, first_mb);
	put_ue(w, slice_type);
	put_ue(w, pps_id);
	fn = getn(b, s->log2_max_frame_num);
	put(w, s->log2_max_frame_num, fn);
	r->pslice = pslice;
	r->inter_i4m = p->constrained_intra ? -1 : 2;
	if (split) {
		if (s != &r->sps[r->sps_id])
			return H264_RECODE_ECORRUPT;
		if (!p->cabac)
			return unsup(r, "CAVLC stream too wide for the decoder; set the camera to Main profile");
		rc = split_begin(r, first_mb, fn, type == 5);
		if (rc < 0 || (!rc && !r->pic_open))
			return rc;
	}
	if (type == 5)
		COPY_UE(v);
	if (s->poc_type == 0) {
		put(w, s->log2_max_poc_lsb, getn(b, s->log2_max_poc_lsb));
		if (p->pic_order_present)
			COPY_SE(sv);
	} else if (s->poc_type == 1 && !s->delta_pic_order_always_zero) {
		COPY_SE(sv);
		if (p->pic_order_present)
			COPY_SE(sv);
	}
	if (p->redundant_pic_cnt) {
		COPY_UE(v);
		if (v)
			return H264_RECODE_DROPPED;
	}
	r->nref = r->maxref = p->nref0;
	if (pslice) {
		v = get1(b);
		put(w, 1, v);
		if (v) {
			COPY_UE(v);
			r->nref = r->maxref = v + 1;
			if (v > 31)
				return H264_RECODE_ECORRUPT;
		}
		if (split && ref_list_init(r) < 0)
			return H264_RECODE_ECORRUPT;
		v = get1(b);			/* ref_pic_list_modification */
		put(w, 1, v);
		if (v) {
			unsigned pred = fn;

			for (i = 0; i < 67; i++) {
				unsigned op;

				COPY_UE(op);
				if (op == 3)
					break;
				if (op > 3)
					return H264_RECODE_ECORRUPT;
				COPY_UE(v);
				if (!split)
					continue;
				if (op == 2)
					return unsup(r, "long-term reference frames");
				pred += op ? v + 1 : -(v + 1);
				pred &= (1u << s->log2_max_frame_num) - 1;
				if (ref_list_move(r, i, pred) < 0)
					return H264_RECODE_ECORRUPT;
			}
		}
		if (p->weighted_pred) {		/* pred_weight_table: dropped */
			int ld, cd, real = 0;

			ld = 1 << (get_ue(b) & 7);
			cd = 1 << (get_ue(b) & 7);
			for (i = 0; i < r->nref; i++) {
				if (get1(b)) {
					real |= get_se(b) != ld;
					real |= get_se(b) != 0;
				}
				if (get1(b)) {
					real |= get_se(b) != cd;
					real |= get_se(b) != 0;
					real |= get_se(b) != cd;
					real |= get_se(b) != 0;
				}
			}
			r->st.weighted += real;
		}
	}
	if (ref_idc) {				/* dec_ref_pic_marking */
		if (type == 5) {
			put(w, 2, getn(b, 2));
		} else {
			v = get1(b);
			put(w, 1, v);
			if (v && split)
				return unsup(r, "adaptive reference marking");
			for (i = 0; v && i < 67; i++) {
				unsigned op, a;

				COPY_UE(op);
				if (!op)
					break;
				if (op > 6)
					return H264_RECODE_ECORRUPT;
				if (op != 5)
					COPY_UE(a);
				if (op == 3)
					COPY_UE(a);
			}
		}
	}
	if (p->cabac && pslice) {
		cabac_idc = get_ue(b) + 1;
		if (cabac_idc < 1 || cabac_idc > 3)
			return H264_RECODE_ECORRUPT;
	}
	COPY_SE(sv);
	qp = p->qp + sv;
	{
		unsigned idc = 0;
		int alpha = 0, beta = 0;

		if (p->deblock_ctl) {
			idc = get_ue(b);
			if (idc != 1) {
				alpha = get_se(b);
				beta = get_se(b);
			}
		}
		if (r->no_deblock)
			idc = 1;
		put_ue(w, idc);
		if (idc != 1) {
			put_se(w, alpha);
			put_se(w, beta);
		}
		r->sh.idc = idc;
		r->sh.alpha = alpha;
		r->sh.beta = beta;
	}
	r->sh.slice_type = slice_type;
	r->sh.pps_id = pps_id;
	r->sh.ref_idc = ref_idc;
	r->sh.qp_delta = sv;
	r->sh.qp = r->qp = qp;
	if (br_overrun(b) || qp < 0 || qp > 51)
		return H264_RECODE_ECORRUPT;

	if (split && pslice)
		r->maxref = r->nlist;
	r->st.slices++;
	r->st.i_slices += !pslice;
	if (p->cabac) {
		b->pos = (b->pos + 7) & ~7;
		ctx_setup(r, cabac_idc, qp);
		cabac_start(b->p + (b->pos >> 3));
		if (!split) {
			r->strip[0].w = *w;
			r->strip[0].skip_run = 0;
			r->strip[0].qp = qp;
			r->strip[0].nref = r->nref;
		}
		rc = slice_data(r, s, first_mb);
		r->slice_done = 1;
		if (split)
			return rc;
		if (rc < 0)
			return rc;
		*w = r->strip[0].w;
	} else {
		/* Already CAVLC: only the header changed, so shift the
		 * macroblock data into its new bit position. */
		const uint8_t *q;

		r->st.passthrough++;
		while (b->pos & 7 && b->pos < end)
			put(w, 1, get1(b));
		q = b->p + (b->pos >> 3);
		if ((w->end - w->p) * 4 < (end - b->pos) / 8 + 16)
			return H264_RECODE_ENOSPC;
		for (; b->pos + 16 <= end; b->pos += 16, q += 2)
			put(w, 16, q[0] << 8 | q[1]);
		while (b->pos < end)
			put(w, 1, get1(b));
	}
	return emit(r->rbsp, bw_finish(w), out, max);
}

/* ---- API ------------------------------------------------------------------ */

struct h264_recode *h264_recode_open(void)
{
	struct h264_recode *r = calloc(1, sizeof(*r));
	int i;

	if (!r)
		return NULL;
	r->strip = calloc(H264_RECODE_MAX_STRIPS, sizeof(*r->strip));
	r->out = calloc(H264_RECODE_MAX_STRIPS, sizeof(*r->out));
	if (!r->strip || !r->out) {
		h264_recode_close(r);
		return NULL;
	}
	r->nstrips = 1;
	for (i = 0; i < 128; i++) {
		int st = i >> 1, mps = i & 1;

		next_lps[i] = trans_lps[st] << 1 | (st ? mps : !mps);
		lps_q[0][i] = lps_range[st][0];
		lps_q[1][i] = lps_range[st][1];
		lps_q[2][i] = lps_range[st][2];
		lps_q[3][i] = lps_range[st][3];
	}
	return r;
}

void h264_recode_close(struct h264_recode *r)
{
	int k;

	if (!r)
		return;
	for (k = 0; k < H264_RECODE_MAX_STRIPS; k++) {
		if (r->strip)
			free(r->strip[k].buf);
		if (r->out)
			free(r->out[k].buf);
	}
	free(r->strip);
	free(r->out);
	free(r->in);
	free(r->rbsp);
	free(r);
}

void h264_recode_set_no_deblock(struct h264_recode *r, int on)
{
	r->no_deblock = on;
}

void h264_recode_set_split(struct h264_recode *r, int on)
{
	r->split = on;
}

int h264_recode_strips(const struct h264_recode *r)
{
	return r->nstrips;
}

void h264_recode_strip_geometry(const struct h264_recode *r, int k,
				struct h264_recode_geometry *g)
{
	const struct strip *s = &r->strip[k];

	g->x = s->x * 16;
	g->w = s->mbw * 16;
	g->show_x = 0;
	g->show_w = r->cur_w;
	if (r->nstrips == 1)
		return;
	/* The right end of a strip is the least exact part, so change over
	 * in the middle of the overlap. */
	if (k)
		g->show_x = (s->x + (s[-1].x + s->mbw - s->x) / 2) * 16;
	if (k < r->nstrips - 1)
		g->show_w = (s[1].x + (s->x + s->mbw - s[1].x) / 2) * 16;
	g->show_w -= g->show_x;
}

void h264_recode_flip(struct h264_recode *r)
{
	int k, i;

	for (k = 0; k < r->nstrips; k++) {
		struct strip *s = &r->strip[k];
		struct outstrip *o = &r->out[k];
		uint32_t *buf = o->buf;

		o->buf = s->buf;
		s->buf = buf;
		o->nnal = s->nnal;
		o->nfix = s->nfix;
		o->dx = k ? (s->x - s[-1].x) * 16 : 0;
		memcpy(o->nal, s->nal, s->nnal * sizeof(s->nal[0]));
		memcpy(o->fix, s->fix, s->nfix * sizeof(s->fix[0]));
		s->nnal = s->nfix = 0;
		for (i = 0; i < o->nnal; i++)
			r->st.bytes_out += o->nal[i].bytes + 4;
	}
}

int h264_recode_strip(struct h264_recode *r, int k,
		      const struct h264_recode_pic *prev, uint8_t *out,
		      int out_max)
{
	struct outstrip *o = &r->out[k];
	int i, y, len = 0;

	for (i = 0; prev && i < o->nfix; i++) {
		const struct pcmfix *f = &o->fix[i];
		uint8_t *d = (uint8_t *)o->buf + f->end - 384;
		int x = o->dx + f->col * 16, row = f->row * 16;
		const uint8_t *p = prev->y + row * prev->stride + x;

		for (y = 0; y < 16; y++, d += 16, p += prev->stride)
			memcpy(d, p, 16);
		x /= 2; row /= 2;
		p = prev->cb + row * prev->cstride + x;
		for (y = 0; y < 8; y++, d += 8, p += prev->cstride)
			memcpy(d, p, 8);
		p = prev->cr + row * prev->cstride + x;
		for (y = 0; y < 8; y++, d += 8, p += prev->cstride)
			memcpy(d, p, 8);
	}
	for (i = 0; i < o->nnal; i++) {
		int n = emit(o->buf + o->nal[i].start, o->nal[i].bytes,
			     out + len, out_max - len);

		if (n < 0)
			return n;
		len += n;
	}
	return len;
}

#define IN_SLACK	8192

static int unescape(struct h264_recode *r, const uint8_t *s, int len)
{
	const uint8_t *e = s + len;
	uint8_t *d;
	int zeros = 0;

	/* The slice end is checked once per macroblock, so leave room for the
	 * most a damaged one can make the CABAC engine read past it. */
	if (len + IN_SLACK > r->in_max) {
		uint8_t *n = realloc(r->in, len + len / 2 + IN_SLACK);

		if (!n)
			return -1;
		r->in = n;
		r->in_max = len + len / 2 + IN_SLACK;
	}
	d = r->in;
	while (s < e) {
		uint8_t c = *s++;

		if (zeros == 2) {
			zeros = 0;
			if (c == 3)
				continue;
		}
		*d++ = c;
		zeros = c ? 0 : zeros + 1;
	}
	memset(d, 0, 16);
	return d - r->in;
}

int h264_recode_nal(struct h264_recode *r, const uint8_t *nal, int len,
		    uint8_t *out, int out_max)
{
	struct br b;
	int type, n, end, rc, words;

	while (len > 0 && !nal[len - 1])	/* trailing_zero_8bits */
		len--;
	if (len < 2)
		return H264_RECODE_DROPPED;
	type = nal[0] & 31;
	if (type != 1 && type != 5 && type != 7 && type != 8)
		return H264_RECODE_DROPPED;

	n = unescape(r, nal, len);
	if (n < 2)
		return H264_RECODE_ENOSPC;

	/* CAVLC runs ~5-20% larger; PCM macroblocks can double a tiny slice */
	words = n / 2 + 4096;
	if (words > r->rbsp_words) {
		uint32_t *w = realloc(r->rbsp, words * 4);

		if (!w)
			return H264_RECODE_ENOSPC;
		r->rbsp = w;
		r->rbsp_words = words;
	}
	bw_init(&r->w, r->rbsp, r->rbsp_words);

	/* position of the rbsp_stop_one_bit */
	end = n * 8 - 1 - __builtin_ctz(r->in[n - 1] | 0x100);
	b.p = r->in;
	b.pos = 8;
	b.bits = end;

	r->st.bytes_in += len + 4;
	if (type == 7)
		rc = do_sps(r, &b, out, out_max);
	else if (type == 8)
		rc = do_pps(r, &b, end, out, out_max);
	else {
		r->pend = r->in + n;
		r->slice_done = 0;
		r->complete = -1;
#ifdef ENGINE_IN_REGS
		{
			uint32_t s5 = eng_range, s6 = eng_val;
			int s7 = eng_bits;
			const uint8_t *s8 = eng_p;

			rc = do_slice(r, nal[0], &b, end, out, out_max);
			eng_range = s5; eng_val = s6;
			eng_bits = s7; eng_p = s8;
		}
#else
		rc = do_slice(r, nal[0], &b, end, out, out_max);
#endif
		if (r->nstrips > 1 && (rc < 0 || r->slice_done))
			rc = split_end(r, rc, &r->sps[r->sps_id]);
	}
	if (rc > 0 && rc != H264_RECODE_PICTURE)
		r->st.bytes_out += rc;
	else if (rc == H264_RECODE_ECORRUPT)
		r->st.corrupt++;
	return rc;
}

int h264_recode_complete(const struct h264_recode *r)
{
	return r->complete;
}

int h264_recode_needed(const struct h264_recode *r)
{
	if (r->too_big || (r->have_pps && r->needs_pps))
		return 1;
	return r->have_pps && r->cur_w ? 0 : -1;
}

void h264_recode_resync(struct h264_recode *r)
{
	r->pic_open = 0;
	r->need_idr = 1;
}

void h264_recode_size(const struct h264_recode *r, int *w, int *h)
{
	*w = r->cur_w;
	*h = r->cur_h;
}

void h264_recode_visible(const struct h264_recode *r, int *w, int *h)
{
	*w = r->vis_w;
	*h = r->vis_h;
}

const char *h264_recode_unsupported(const struct h264_recode *r)
{
	return r->unsup;
}

const struct h264_recode_stats *h264_recode_get_stats(const struct h264_recode *r)
{
	return &r->st;
}
