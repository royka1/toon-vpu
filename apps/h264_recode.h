/*
 * H.264 Main-profile (CABAC) -> Baseline-profile (CAVLC) entropy recoder.
 *
 * The CodaDX6 firmware rejects any PPS with entropy_coding_mode_flag=1: it
 * has no CABAC decoder. CABAC and CAVLC are however just two codings of the
 * same syntax elements, so an I/P Main-profile picture can be re-coded as
 * Baseline without touching a single pixel, motion vector or coefficient.
 * The result decodes bit-identically and needs no dequant/IDCT/MC here, which
 * is what makes it affordable on the Toon's 310 MHz ARM926.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#ifndef H264_RECODE_H
#define H264_RECODE_H

#include <stdint.h>

#define H264_RECODE_MAX_MBW	120	/* 1920 pixels */
#define H264_RECODE_MAX_STRIPS	4

/* h264_recode_nal() result when not a byte count */
enum {
	H264_RECODE_PICTURE	=  1,	/* split mode: fetch the strips now */
	H264_RECODE_DROPPED	=  0,	/* nothing to feed (B picture, SEI, ...) */
	H264_RECODE_ECORRUPT	= -1,	/* damaged slice: resync at the next IDR */
	H264_RECODE_ENOSPC	= -2,	/* output buffer too small */
	H264_RECODE_EUNSUP	= -3,	/* see h264_recode_unsupported() */
};

struct h264_recode_stats {
	unsigned slices, i_slices, passthrough;
	unsigned dropped_b;		/* disposable B slices left out */
	unsigned dropped_ref_b;		/* B slices used as reference: drift */
	unsigned weighted;		/* slices with real explicit weights: drift */
	unsigned corrupt;
	unsigned clamped;		/* levels beyond CAVLC's escape range (QP ~0) */
	unsigned pcm_mbs;
	unsigned pcm_fixes;		/* split mode: MBs copied from the strip before */
	unsigned long bytes_in, bytes_out, mbs, skipped_mbs;
};

struct h264_recode;

struct h264_recode *h264_recode_open(void);
void h264_recode_close(struct h264_recode *r);

/* Force disable_deblocking_filter_idc=1: faster on the VPU, but drifts. */
void h264_recode_set_no_deblock(struct h264_recode *r, int on);

/*
 * Recode one NAL unit. `nal` points at the NAL header byte (no start code).
 * On success returns the number of bytes stored at `out`, start code included.
 */
int h264_recode_nal(struct h264_recode *r, const uint8_t *nal, int len,
		    uint8_t *out, int out_max);

/*
 * After an SPS and a PPS: 1 if the CodaDX6 can't decode this stream as it is
 * (CABAC, High profile, or too large), 0 if it can, -1 if not known yet.
 */
int h264_recode_needed(const struct h264_recode *r);

/* Whether the last slice was also the last of its picture; -1: can't tell
 * (CAVLC slices are passed on unread). */
int h264_recode_complete(const struct h264_recode *r);

/*
 * Split mode: pictures too large for the decoder are cut into overlapping
 * vertical strips, each a picture of its own within one Baseline stream (all
 * strips share the SPS/PPS and the decoder instance). h264_recode_nal() then
 * returns H264_RECODE_PICTURE once a whole input picture has been parsed. After
 * h264_recode_flip(), for each strip, left to right, the caller must
 *
 *   n = h264_recode_strip(r, k, k ? &decoded_strip[k - 1] : NULL, out, max);
 *
 * and decode those n bytes before asking for the next one: samples that can no
 * longer be predicted across the cut are taken from the strip before it.
 *
 * Another thread may recode the next picture meanwhile, as long as it doesn't
 * flip (or pass in a new SPS) before the last strip has been fetched.
 *
 * Pictures the decoder can take whole are passed on as without split mode, and
 * h264_recode_strips() is 1. Ask after each SPS.
 */
struct h264_recode_pic {
	const uint8_t *y, *cb, *cr;
	int stride, cstride;
};

struct h264_recode_geometry {
	/* both in pixels of the full picture */
	int x, w;		/* what the strip covers */
	int show_x, show_w;	/* the part of that to put on screen */
};

void h264_recode_set_split(struct h264_recode *r, int on);
int h264_recode_strips(const struct h264_recode *r);
void h264_recode_strip_geometry(const struct h264_recode *r, int k,
				struct h264_recode_geometry *g);
void h264_recode_flip(struct h264_recode *r);
int h264_recode_strip(struct h264_recode *r, int k,
		      const struct h264_recode_pic *prev, uint8_t *out,
		      int out_max);

/* Split mode: pictures were left out, so start afresh at the next I picture
 * (which goes out as an IDR picture). Otherwise wait for an IDR yourself. */
void h264_recode_resync(struct h264_recode *r);

/* Coded and visible size from the last SPS (0 if none seen yet). */
void h264_recode_size(const struct h264_recode *r, int *w, int *h);
void h264_recode_visible(const struct h264_recode *r, int *w, int *h);

const char *h264_recode_unsupported(const struct h264_recode *r);
const struct h264_recode_stats *h264_recode_get_stats(const struct h264_recode *r);

#endif
