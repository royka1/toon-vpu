/*
 * Live H.264 input for the CodaDX6: reads an Annex B byte stream from a
 * descriptor, recodes it to what the VPU can decode (see h264_recode.h) and
 * hands it over picture by picture. When the Toon can't keep up it skips to
 * the most recent I picture instead of falling behind.
 *
 * Reading and recoding run in threads of their own, so that they use the time
 * the caller sleeps waiting for the VPU.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#ifndef H264_FEED_H
#define H264_FEED_H

#include "h264_recode.h"

struct h264_feed;

struct h264_feed_format {
	int strips;			/* pictures to decode per input picture */
	int width, height;		/* visible size of the input */
	int coded_w, coded_h;		/* size of what the VPU decodes */
	struct h264_recode_geometry strip[H264_RECODE_MAX_STRIPS];
	unsigned char headers[256];	/* SPS and PPS */
	int headers_len;
};

struct h264_feed_stats {
	unsigned pictures;		/* handed over */
	unsigned skipped;		/* left out to keep up */
	unsigned lost;			/* left out after an error */
	unsigned recode_ms;		/* CPU time spent recoding */
	unsigned lag_ms;		/* arrival to handing over, summed */
	unsigned queued;		/* bytes waiting now */
};

enum {
	H264_FEED_PICTURE = 1,
	H264_FEED_NONE = 0,		/* nothing yet */
	H264_FEED_EOF = -1,
	H264_FEED_CHANGED = -2,		/* new picture format: start all over */
	H264_FEED_EUNSUP = -3,		/* see h264_feed_error() */
};

/* `head` is data already read from `fd`. Frees nothing, closes nothing: made
 * for a process that restarts itself after each session. */
struct h264_feed *h264_feed_start(int fd, const void *head, int head_len);

/* Wait for the SPS and PPS; H264_FEED_PICTURE once `fmt` has been filled in. */
int h264_feed_get_format(struct h264_feed *f, struct h264_feed_format *fmt,
			 int timeout_ms);

/*
 * While hidden (the initial state) pictures are only collected, from the last
 * I picture on, and none are recoded. Showing then starts at that I picture.
 * Don't call this while holding a picture.
 */
void h264_feed_show(struct h264_feed *f, int on);

/* Wait for a picture. It stays available until h264_feed_put(). */
int h264_feed_get(struct h264_feed *f, int timeout_ms);
void h264_feed_put(struct h264_feed *f);

/* The data to decode for strip k of the picture; decode each before asking for
 * the next, which needs it as `prev` (NULL for k = 0). Negative on failure. */
int h264_feed_strip(struct h264_feed *f, int k,
		    const struct h264_recode_pic *prev,
		    const unsigned char **data);

/* The decoder has lost its reference pictures: continue at an I picture. */
void h264_feed_resync(struct h264_feed *f);

const char *h264_feed_error(const struct h264_feed *f);
long h264_feed_idle_ms(struct h264_feed *f);	/* since data last arrived */
void h264_feed_get_stats(struct h264_feed *f, struct h264_feed_stats *st);

#endif
