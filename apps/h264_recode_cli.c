/*
 * h264_recode: convert an Annex-B Main-profile (CABAC) H.264 file to
 * Baseline (CAVLC) losslessly. Host/target test bench for h264_recode.c:
 *
 *   h264_recode [-n loops] [--no-deblock] [--split] in.h264 [out.h264]
 *
 * --split is for timing only: without a decoder there are no samples for the
 * cuts, so those macroblocks stay grey in the output.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include "h264_recode.h"

static double now(void)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	return tv.tv_sec + tv.tv_usec / 1e6;
}

static const uint8_t *next_sc(const uint8_t *p, const uint8_t *e)
{
	for (; p + 3 <= e; p++)
		if (p[2] > 1)
			p += 2;
		else if (!p[0] && !p[1] && p[2] == 1)
			return p;
	return e;
}

int main(int argc, char **argv)
{
	const char *in = NULL, *outname = NULL;
	struct h264_recode *r = h264_recode_open();
	const struct h264_recode_stats *st;
	int loops = 1, i, w, h, rc = 0;
	uint8_t *buf, *out;
	long size, omax;
	FILE *f, *of = NULL;
	double t = 0;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-n") && i + 1 < argc)
			loops = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--no-deblock"))
			h264_recode_set_no_deblock(r, 1);
		else if (!strcmp(argv[i], "--split"))
			h264_recode_set_split(r, 1);
		else if (!in)
			in = argv[i];
		else
			outname = argv[i];
	}
	if (!in || !(f = fopen(in, "rb"))) {
		fprintf(stderr, "usage: h264_recode [-n loops] [--no-deblock] [--split] in.h264 [out.h264]\n");
		return 2;
	}
	fseek(f, 0, SEEK_END);
	size = ftell(f);
	rewind(f);
	buf = malloc(size);
	omax = size * 3 + 65536;
	if (omax > 4 << 20)
		omax = 4 << 20;
	out = malloc(omax);
	if (!buf || !out || fread(buf, 1, size, f) != (size_t)size)
		return 2;
	fclose(f);
	if (outname && !(of = fopen(outname, "wb")))
		return 2;

	for (i = 0; i < loops; i++) {
		const uint8_t *e = buf + size, *p = next_sc(buf, e);

		while (p < e) {
			const uint8_t *q = next_sc(p + 3, e);
			double t0 = now();
			int n = h264_recode_nal(r, p + 3, q - p - 3, out, omax);
			int k = 0, parts = 1;

			if (n == H264_RECODE_PICTURE) {
				parts = h264_recode_strips(r);
				h264_recode_flip(r);
			}
			for (; k < parts; k++) {
				if (n == H264_RECODE_PICTURE || k)
					n = h264_recode_strip(r, k, NULL, out,
							      omax);
				if (n > 0 && of && i == 0)
					fwrite(out, 1, n, of);
			}
			t += now() - t0;
			if (n < 0 && !rc) {
				fprintf(stderr, "NAL type %d at %ld: error %d%s%s\n",
					p[3] & 31, (long)(p - buf), n,
					n == H264_RECODE_EUNSUP ? ": " : "",
					n == H264_RECODE_EUNSUP ?
					h264_recode_unsupported(r) : "");
				rc = 1;
			}
			p = q;
		}
	}
	if (of)
		fclose(of);
	st = h264_recode_get_stats(r);
	h264_recode_size(r, &w, &h);
	printf("%dx%d slices %u (I %u, passthrough %u) dropped B %u ref-B %u weighted %u corrupt %u clamped %u pcm %u\n",
	       w, h, st->slices, st->i_slices, st->passthrough, st->dropped_b,
	       st->dropped_ref_b, st->weighted, st->corrupt, st->clamped,
	       st->pcm_mbs);
	printf("bytes %lu -> %lu (%.1f%%) mbs %lu (skipped %lu) time %.1f ms, %.2f ms/slice\n",
	       st->bytes_in, st->bytes_out,
	       st->bytes_in ? 100.0 * st->bytes_out / st->bytes_in : 0.0,
	       st->mbs, st->skipped_mbs, t * 1e3,
	       st->slices ? t * 1e3 / st->slices : 0.0);
	h264_recode_close(r);
	free(buf);
	free(out);
	return rc;
}
