/*
 * Live H.264 input for the CodaDX6; see h264_feed.h.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "h264_feed.h"

#define READ_SIZE	(32 * 1024)
#define MAX_NAL_BYTES	(768 * 1024)
#define MAX_QUEUED	(1536 * 1024)
#define OUT_BYTES	(768 * 1024)
#define MAX_SETS	10	/* parameter sets */
#define LATE_MS		300	/* behind: go to a newer I picture if any */
#define LATE_DISP_MS	100	/* leave out pictures nothing refers to */

struct nal {
	struct nal *next;
	long t;
	int len;
	uint8_t type;
	uint8_t first;		/* first slice of a picture */
	uint8_t intra;		/* I slice */
	uint8_t disposable;
	uint8_t resync;		/* pictures are missing before this one */
	uint8_t data[];
};

struct h264_feed {
	struct h264_recode *r;
	int fd;
	pthread_mutex_t lock;
	pthread_cond_t cond;

	/* all below under `lock`, except where noted */
	struct nal *head, **tail;
	int queued;
	int drop;		/* input side: until the next I picture */
	int show, eof, changed, unsup;
	int want_resync;
	unsigned epoch;		/* pictures started before are of no use */
	long last_data;

	struct h264_feed_format fmt;
	int have_fmt;
	int in_sets, in_slices;	/* seen on the input side */

	int full;		/* a picture is ready or being decoded */
	long full_t;
	struct h264_feed_stats st;

	/* recoder thread only */
	struct { int len; uint8_t d[256]; } sets[MAX_SETS];
	int nsets, have_sps, have_pps;
	uint8_t *back;
	int back_len;
	/* the picture handed over */
	uint8_t *front;
	int front_len;

	/* reader thread only */
	uint8_t *in;
	int in_len, in_max;
};

static long mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
}

static long thread_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
	return ts.tv_sec * 1000000L + ts.tv_nsec / 1000;
}

/* The condition uses the wall clock, as uClibc and old glibc on 2.6 kernels
 * can't be relied on for another; callers loop on mono_ms(). */
static void wait_ms(struct h264_feed *f, int ms)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_nsec += (ms % 1000) * 1000000L;
	ts.tv_sec += ms / 1000 + ts.tv_nsec / 1000000000;
	ts.tv_nsec %= 1000000000;
	pthread_cond_timedwait(&f->cond, &f->lock, &ts);
}

/* ---- queue ---------------------------------------------------------------- */

static struct nal *unlink_head(struct h264_feed *f)
{
	struct nal *n = f->head;

	f->head = n->next;
	if (!f->head)
		f->tail = &f->head;
	f->queued -= n->len;
	return n;
}

/* Remove the slices before `to` (NULL: all), keeping parameter sets. */
static void drop_slices(struct h264_feed *f, const struct nal *to)
{
	struct nal **p = &f->head, *n;

	while ((n = *p) && n != to) {
		if (n->type > 5) {
			p = &n->next;
			continue;
		}
		f->st.skipped += n->first && f->show;
		f->queued -= n->len;
		*p = n->next;
		free(n);
	}
	if (!n)
		f->tail = p;
}

static unsigned peek_ue(const uint8_t *p, int len, int *pos)
{
	int zeros = 0, i;
	unsigned v = 1;

	while (*pos < len * 8 && !(p[*pos >> 3] >> (7 - (*pos & 7)) & 1)) {
		zeros++;
		++*pos;
	}
	++*pos;
	for (i = 0; i < zeros && i < 31 && *pos < len * 8; i++, ++*pos)
		v = v << 1 | (p[*pos >> 3] >> (7 - (*pos & 7)) & 1);
	return v - 1;
}

/* Whether decoding can start at this slice. Strips are given IDR pictures of
 * their own at any I picture; whole pictures are passed on as they are. */
static int is_start(const struct h264_feed *f, const struct nal *n)
{
	return n->first && (n->type == 5 ||
			    (n->intra && f->have_fmt && f->fmt.strips > 1));
}

static void push_nal(struct h264_feed *f, const uint8_t *p, int len)
{
	int type = p[0] & 31, pos = 8;
	struct nal *n;

	while (len > 0 && !p[len - 1])		/* of a 4-byte start code */
		len--;
	if (len < 2)
		return;
	if (type != 1 && type != 5 && type != 7 && type != 8)
		return;
	n = malloc(sizeof(*n) + len);
	if (!n)
		return;
	memset(n, 0, sizeof(*n));
	n->t = mono_ms();
	n->len = len;
	n->type = type;
	if (type <= 5) {
		n->first = peek_ue(p, len, &pos) == 0;
		n->intra = peek_ue(p, len, &pos) % 5 == 2;
		n->disposable = !(p[0] & 0x60);
	}
	memcpy(n->data, p, len);

	pthread_mutex_lock(&f->lock);
	if (type == 8)
		f->in_sets = 1;
	if (type <= 5) {
		int start = is_start(f, n);

		if (f->in_sets && !f->in_slices) {
			f->in_slices = 1;
			pthread_cond_broadcast(&f->cond);
		}

		if (f->queued > MAX_QUEUED && !f->drop) {
			drop_slices(f, NULL);
			f->drop = 1;
		}
		if (start && !f->show)
			drop_slices(f, NULL);
		if (start && (f->drop || !f->show)) {
			f->drop = 0;
			n->resync = 1;
		}
		if (f->drop) {
			f->st.skipped += n->first && f->show;
			pthread_mutex_unlock(&f->lock);
			free(n);
			return;
		}
	}
	*f->tail = n;
	f->tail = &n->next;
	f->queued += len;
	pthread_cond_broadcast(&f->cond);
	pthread_mutex_unlock(&f->lock);
}

/* ---- reader --------------------------------------------------------------- */

/* Take complete NAL units out of f->in; scan from `from` on. */
static int split_nals(struct h264_feed *f, int from)
{
	uint8_t *b = f->in;
	int start = -1, i = from, len = f->in_len;

	/* f->in begins with a start code once the first has been found */
	if (len >= 3 && !b[0] && !b[1] && b[2] == 1)
		start = 3;
	if (i < (start < 0 ? 0 : start))
		i = start < 0 ? 0 : start;
	while (i + 2 < len) {
		if (b[i + 2] > 1) {
			i += 3;
		} else if (!b[i] && !b[i + 1] && b[i + 2] == 1) {
			if (start >= 0 && i > start)
				push_nal(f, b + start, i - start);
			start = i += 3;
		} else {
			i++;
		}
	}
	if (start > 3) {
		memmove(b, b + start - 3, len - start + 3);
		f->in_len -= start - 3;
		i -= start - 3;
	} else if (start < 0 && len > 2) {
		memmove(b, b + len - 2, 2);
		f->in_len = 2;
		i = 0;
	}
	return i;
}

static int take_input(struct h264_feed *f, int n, int scan)
{
	f->in_len += n;
	scan = split_nals(f, scan);
	if (f->in_len > MAX_NAL_BYTES) {
		f->in_len = 0;
		scan = 0;
		h264_feed_resync(f);
	}
	return scan;
}

static void *reader_main(void *arg)
{
	struct h264_feed *f = arg;
	int scan = take_input(f, 0, 0);

	for (;;) {
		int n;

		n = recv(f->fd, f->in + f->in_len, READ_SIZE, 0);
		if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
			/* a receive timeout; the caller watches idle_ms */
			if (errno == EAGAIN)
				usleep(10000);
			continue;
		}
		if (n <= 0) {
			if (f->in_len > 3 && !f->in[0] && !f->in[1] &&
			    f->in[2] == 1)
				push_nal(f, f->in + 3, f->in_len - 3);
			break;
		}
		pthread_mutex_lock(&f->lock);
		f->last_data = mono_ms();
		pthread_mutex_unlock(&f->lock);
		scan = take_input(f, n, scan);
	}
	pthread_mutex_lock(&f->lock);
	f->eof = 1;
	pthread_cond_broadcast(&f->cond);
	pthread_mutex_unlock(&f->lock);
	return NULL;
}

/* ---- recoder -------------------------------------------------------------- */

/* A parameter set. Encoders repeat them before every IDR picture; the decoder
 * only needs them once, and restarts from scratch when they change. */
static void do_header(struct h264_feed *f, struct nal *n)
{
	uint8_t out[512];
	int i, rc;

	if (n->len > (int)sizeof(f->sets[0].d))
		return;
	for (i = 0; i < f->nsets; i++)
		if (f->sets[i].len == n->len &&
		    !memcmp(f->sets[i].d, n->data, n->len))
			return;
	if (f->have_fmt || f->nsets == MAX_SETS) {
		pthread_mutex_lock(&f->lock);
		f->changed = 1;
		pthread_cond_broadcast(&f->cond);
		pthread_mutex_unlock(&f->lock);
		return;
	}
	rc = h264_recode_nal(f->r, n->data, n->len, out, sizeof(out));
	if (rc == H264_RECODE_EUNSUP) {
		pthread_mutex_lock(&f->lock);
		f->unsup = 1;
		pthread_cond_broadcast(&f->cond);
		pthread_mutex_unlock(&f->lock);
	}
	if (rc <= 0 || f->fmt.headers_len + rc > (int)sizeof(f->fmt.headers))
		return;
	f->sets[f->nsets].len = n->len;
	memcpy(f->sets[f->nsets++].d, n->data, n->len);
	memcpy(f->fmt.headers + f->fmt.headers_len, out, rc);
	f->fmt.headers_len += rc;
	if (n->type == 7)
		f->have_sps = 1;
	else
		f->have_pps = 1;
}

/* All parameter sets are in, as slices follow; with the lock held. */
static void set_format(struct h264_feed *f)
{
	struct h264_feed_format *m = &f->fmt;
	int k;

	m->strips = h264_recode_strips(f->r);
	h264_recode_visible(f->r, &m->width, &m->height);
	h264_recode_size(f->r, &m->coded_w, &m->coded_h);
	for (k = 0; k < m->strips; k++)
		h264_recode_strip_geometry(f->r, k, &m->strip[k]);
	if (m->strips > 1)
		m->coded_w = m->strip[0].w;
	f->have_fmt = 1;
	pthread_cond_broadcast(&f->cond);
}

/* The next NAL unit worth recoding; called with the lock held. */
static struct nal *next_nal(struct h264_feed *f)
{
	for (;;) {
		struct nal *n = f->head, *m;
		long late;

		if (!f->have_fmt && f->have_sps && f->have_pps &&
		    f->in_slices && (!n || n->type <= 5))
			set_format(f);
		if (f->eof && (!n || !f->show))
			return NULL;
		if (!n || (n->type <= 5 && (!f->show || !f->have_fmt))) {
			/* parameter sets may follow slices */
			for (m = n; m && m->type <= 5; m = m->next)
				;
			if (m && !f->have_fmt)
				drop_slices(f, m);
			else if (f->eof)
				return NULL;
			else
				wait_ms(f, 200);
			continue;
		}
		if (n->type > 5 || !n->first)
			return unlink_head(f);
		late = mono_ms() - n->t;
		if (late > LATE_MS) {
			for (m = n->next; m && !is_start(f, m); m = m->next)
				;
			if (m) {
				drop_slices(f, m);
				m->resync = 1;
				continue;
			}
		}
		if (n->disposable && late > LATE_DISP_MS) {
			for (m = n->next; m && !m->first; m = m->next)
				;
			if (m) {
				drop_slices(f, m);
				continue;
			}
		}
		return unlink_head(f);
	}
}

/* The picture in `back` is complete: hand it over when there's room. */
static void hand_over(struct h264_feed *f, unsigned epoch, long t)
{
	uint8_t *p;

	pthread_mutex_lock(&f->lock);
	while (f->full && epoch == f->epoch)
		wait_ms(f, 200);
	if (epoch == f->epoch) {
		if (f->fmt.strips > 1)
			h264_recode_flip(f->r);
		p = f->front;
		f->front = f->back;
		f->back = p;
		f->front_len = f->back_len;
		f->full = 1;
		f->full_t = t;
		pthread_cond_broadcast(&f->cond);
	}
	pthread_mutex_unlock(&f->lock);
	f->back_len = 0;
}

static void *recoder_main(void *arg)
{
	struct h264_feed *f = arg;
	int wait_start = 1;
	unsigned epoch = 0;
	long us = 0, t = 0;

	/* Let the thread that drives the VPU and the screen go first. On Linux
	 * this changes just the calling thread. */
	setpriority(PRIO_PROCESS, 0, getpriority(PRIO_PROCESS, 0) + 3);

	for (;;) {
		struct nal *n;
		long t0;
		int rc, done;
		unsigned now;

		pthread_mutex_lock(&f->lock);
		n = next_nal(f);
		if (n && f->want_resync) {
			f->want_resync = 0;
			wait_start = 1;
			h264_recode_resync(f->r);
		}
		now = f->epoch;
		pthread_mutex_unlock(&f->lock);
		if (!n)
			break;
		if (n->type > 5) {
			do_header(f, n);
			free(n);
			continue;
		}
		if (n->resync) {
			wait_start = 1;
			h264_recode_resync(f->r);
		}
		if (n->first) {
			if (f->back_len)	/* its end went unnoticed */
				hand_over(f, epoch, t);
			epoch = now;
			t = n->t;
		}
		if (!f->have_fmt || (wait_start && !is_start(f, n))) {
			free(n);
			continue;
		}
		wait_start = 0;

		t0 = thread_us();
		rc = h264_recode_nal(f->r, n->data, n->len,
				     f->back + f->back_len,
				     OUT_BYTES - f->back_len);
		us += thread_us() - t0;
		free(n);

		pthread_mutex_lock(&f->lock);
		f->st.recode_ms += us / 1000;
		us %= 1000;
		if (rc == H264_RECODE_EUNSUP)
			f->unsup = 1;
		if (rc < 0)
			f->st.lost++;
		if (f->unsup)
			pthread_cond_broadcast(&f->cond);
		pthread_mutex_unlock(&f->lock);

		if (rc < 0) {
			f->back_len = 0;
			wait_start = 1;
			h264_recode_resync(f->r);
			continue;
		}
		if (f->fmt.strips > 1) {
			done = rc == H264_RECODE_PICTURE;
		} else {
			f->back_len += rc;
			done = rc && h264_recode_complete(f->r) == 1;
		}
		if (done)
			hand_over(f, epoch, t);
	}
	pthread_mutex_lock(&f->lock);
	f->eof = 2;
	pthread_cond_broadcast(&f->cond);
	pthread_mutex_unlock(&f->lock);
	return NULL;
}

/* ---- API ------------------------------------------------------------------ */

struct h264_feed *h264_feed_start(int fd, const void *head, int head_len)
{
	struct h264_feed *f = calloc(1, sizeof(*f));
	pthread_attr_t attr;
	pthread_t t;

	if (!f)
		return NULL;
	f->fd = fd;
	f->tail = &f->head;
	f->drop = 1;
	f->last_data = mono_ms();
	pthread_mutex_init(&f->lock, NULL);
	pthread_cond_init(&f->cond, NULL);
	f->r = h264_recode_open();
	f->in_max = MAX_NAL_BYTES + READ_SIZE;
	if (head_len > f->in_max)
		head_len = f->in_max;
	f->in = malloc(f->in_max);
	f->front = malloc(OUT_BYTES);
	f->back = malloc(OUT_BYTES);
	if (!f->r || !f->in || !f->front || !f->back)
		return NULL;
	h264_recode_set_split(f->r, 1);
	memcpy(f->in, head, head_len);
	f->in_len = head_len;

	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 128 * 1024);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&t, &attr, reader_main, f) ||
	    pthread_create(&t, &attr, recoder_main, f))
		return NULL;
	return f;
}

static int feed_status(const struct h264_feed *f)
{
	if (f->unsup)
		return H264_FEED_EUNSUP;
	if (f->changed)
		return H264_FEED_CHANGED;
	return f->eof == 2 ? H264_FEED_EOF : H264_FEED_NONE;
}

int h264_feed_get_format(struct h264_feed *f, struct h264_feed_format *fmt,
			 int timeout_ms)
{
	long end = mono_ms() + timeout_ms, left;
	int rc;

	pthread_mutex_lock(&f->lock);
	while (!f->have_fmt && !feed_status(f) && (left = end - mono_ms()) > 0)
		wait_ms(f, left);
	rc = f->have_fmt ? H264_FEED_PICTURE : feed_status(f);
	if (f->have_fmt)
		*fmt = f->fmt;
	pthread_mutex_unlock(&f->lock);
	return rc;
}

/* not between h264_feed_get() and h264_feed_put() */
void h264_feed_show(struct h264_feed *f, int on)
{
	pthread_mutex_lock(&f->lock);
	if (f->show && !on) {
		drop_slices(f, NULL);
		f->drop = 1;
		f->epoch++;
		f->full = 0;
	}
	f->show = on;
	pthread_cond_broadcast(&f->cond);
	pthread_mutex_unlock(&f->lock);
}

int h264_feed_get(struct h264_feed *f, int timeout_ms)
{
	long end = mono_ms() + timeout_ms, left;
	int rc;

	pthread_mutex_lock(&f->lock);
	while (!f->full && !feed_status(f) && (left = end - mono_ms()) > 0)
		wait_ms(f, left);
	rc = f->full ? H264_FEED_PICTURE : feed_status(f);
	if (f->full) {
		f->st.pictures++;
		f->st.lag_ms += mono_ms() - f->full_t;
	}
	pthread_mutex_unlock(&f->lock);
	return rc;
}

void h264_feed_put(struct h264_feed *f)
{
	pthread_mutex_lock(&f->lock);
	f->full = 0;
	pthread_cond_broadcast(&f->cond);
	pthread_mutex_unlock(&f->lock);
}

int h264_feed_strip(struct h264_feed *f, int k,
		    const struct h264_recode_pic *prev,
		    const unsigned char **data)
{
	*data = f->front;
	if (f->fmt.strips == 1)
		return f->front_len;
	return h264_recode_strip(f->r, k, prev, f->front, OUT_BYTES);
}

void h264_feed_resync(struct h264_feed *f)
{
	pthread_mutex_lock(&f->lock);
	f->want_resync = 1;
	f->epoch++;
	pthread_mutex_unlock(&f->lock);
}

const char *h264_feed_error(const struct h264_feed *f)
{
	const char *s = h264_recode_unsupported(f->r);

	return s ? s : "unknown error";
}

long h264_feed_idle_ms(struct h264_feed *f)
{
	long t;

	pthread_mutex_lock(&f->lock);
	t = mono_ms() - f->last_data;
	pthread_mutex_unlock(&f->lock);
	return t;
}

void h264_feed_get_stats(struct h264_feed *f, struct h264_feed_stats *st)
{
	pthread_mutex_lock(&f->lock);
	*st = f->st;
	st->queued = f->queued;
	pthread_mutex_unlock(&f->lock);
}
