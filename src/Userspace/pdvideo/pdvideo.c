/*
 * pdvideo.c - a video player window for the Raspberry Pi 3 on PureDarwin
 * Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
 *
 * An ordinary Wayland window. The VideoCore decodes H.264 and converts each picture to BGRX at the window's size,
 * the pixels land in a V3D buffer object, and the compositor gets that buffer as a dma-buf: the picture is part of
 * the window, so it moves, overlaps, minimises and resizes like any other. The controls are drawn under the picture
 * in the same buffer. The audio track plays through CoreAudio (audio.c). There is no software fallback.
 *
 * Keys: space pause, left/right 10 s, up/down 60 s, home the start, f full screen, q or Esc quit.
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
#include <wayland-client.h>

#include "drm.h"
#include "vc4_drm.h"

#include "linux-dmabuf-v1-client-protocol.h"
#include "xdg-decoration-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#include "audio.h"
#include "mmal.h"

#define RENDER_NODE	"/dev/dri/renderD128"
#define DRM_FORMAT_XRGB	0x34325258u

#define BAR		32	/* the controls, under the picture */
#define BUFFERS		4
#define MAX_WIDTH	1280	/* one VideoCore transfer is 4 MB at most */
#define MAX_HEIGHT	736
#define MIN_WIDTH	320

#define KEY_ESC		1
#define KEY_Q		16
#define KEY_F		33
#define KEY_SPACE	57
#define KEY_HOME	102
#define KEY_UP		103
#define KEY_LEFT	105
#define KEY_RIGHT	106
#define KEY_DOWN	108
#define BTN_LEFT	0x110

struct buffer {
	struct wl_buffer *wl;
	uint32_t *pixels;
	size_t size;
	uint32_t handle;
	bool busy;	/* the compositor has it */
};

static struct {
	/* wayland */
	struct wl_display *display;
	struct wl_compositor *compositor;
	struct wl_seat *seat;
	struct wl_pointer *pointer;
	struct wl_keyboard *keyboard;
	struct xdg_wm_base *wm;
	struct zxdg_decoration_manager_v1 *decorations;
	struct zwp_linux_dmabuf_v1 *dmabuf;
	struct wl_shm *shm;
	struct wl_surface *surface;
	struct xdg_surface *xdg_surface;
	struct xdg_toplevel *toplevel;
	bool configured, fullscreen, fullscreen_now;
	int want_width, want_height;	/* as configured, 0 when left to us */
	int drm;
	struct buffer buffers[BUFFERS];
	int width, height;		/* of the picture; the window is BAR taller */
	int shown;			/* buffer on the screen, -1 none */
	bool resized;

	/* the film */
	AVFormatContext *format;
	AVBSFContext *bsf;
	AVPacket *packet;
	int stream, video_width, video_height;
	double aspect;
	int64_t start, duration, frame_time;	/* microseconds */
	int packet_taken;
	bool have_packet, file_done, ended;
	struct mmal *mmal;

	/* playing */
	struct mmal_picture current, next;
	bool have_current, have_next;
	int ready;			/* buffer holding next, converted; -1 none */
	bool paused, at_end, show_one, quit, autoexit;
	int64_t clock_wall, clock_pts, position;
	int64_t last_seek;

	/* pointer */
	int x, y;
	bool dragging;

	/* numbers */
	bool stats;
	uint64_t frames, dropped, conversions;
	int64_t convert_total, convert_worst, began, playing_since, playing_total;
} p;

static int64_t now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

/* ---- the controls ---- */

/* 5x7, one byte a row */
static const uint8_t glyphs[][7] = {
	{ 0x0e, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0e }, { 0x04, 0x0c, 0x04, 0x04, 0x04, 0x04, 0x0e },
	{ 0x0e, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1f }, { 0x1f, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0e },
	{ 0x02, 0x06, 0x0a, 0x12, 0x1f, 0x02, 0x02 }, { 0x1f, 0x10, 0x1e, 0x01, 0x01, 0x11, 0x0e },
	{ 0x06, 0x08, 0x10, 0x1e, 0x11, 0x11, 0x0e }, { 0x1f, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 },
	{ 0x0e, 0x11, 0x11, 0x0e, 0x11, 0x11, 0x0e }, { 0x0e, 0x11, 0x11, 0x0f, 0x01, 0x02, 0x0c },
	{ 0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00 }, /* : */
	{ 0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x00 }, /* / */
};

static void fill(uint32_t *bar, int x, int y, int w, int h, uint32_t colour)
{
	for (int row = y < 0 ? 0 : y; row < y + h && row < BAR; row++)
		for (int col = x < 0 ? 0 : x; col < x + w && col < p.width; col++)
			bar[(size_t)row * p.width + col] = colour;
}

static void text(uint32_t *bar, int x, const char *s)
{
	for (; *s; s++, x += 12) {
		int g = *s >= '0' && *s <= '9' ? *s - '0' : *s == ':' ? 10 : *s == '/' ? 11 : -1;

		for (int row = 0; g >= 0 && row < 7; row++)
			for (int col = 0; col < 5; col++)
				if (glyphs[g][row] & (0x10 >> col))
					fill(bar, x + col * 2, 9 + row * 2, 2, 2, 0xffe0e0e0);
	}
}

/* where the controls are */
#define PLAY_END	40
#define QUIT_START	(p.width - 32)
#define TRACK_START	48
#define TIME_WIDTH	(p.width >= 480 ? 148 : 0)
#define TRACK_END	(QUIT_START - 8 - TIME_WIDTH)

static void draw_bar(struct buffer *b)
{
	uint32_t *bar = b->pixels + (size_t)p.height * p.width;
	int64_t position = p.position < 0 ? 0 : p.position;
	int track = TRACK_END - TRACK_START, done = 0;

	fill(bar, 0, 0, p.width, BAR, 0xff202024);
	if (p.paused || p.at_end) {
		for (int i = 0; i < 8; i++)
			fill(bar, 14 + i * 2, 8 + i, 2, 16 - i * 2, 0xffe0e0e0);
	} else {
		fill(bar, 14, 8, 5, 16, 0xffe0e0e0);
		fill(bar, 24, 8, 5, 16, 0xffe0e0e0);
	}
	if (p.duration > 0)
		done = (int)((double)track * position / p.duration);
	if (done > track)
		done = track;
	fill(bar, TRACK_START, 14, track, 4, 0xff55555c);
	fill(bar, TRACK_START, 14, done, 4, 0xff4a9cff);
	fill(bar, TRACK_START + done - 3, 9, 6, 14, 0xffe0e0e0);
	if (TIME_WIDTH) {
		char s[32];
		int at = (int)(position / 1000000), of = (int)(p.duration / 1000000);

		snprintf(s, sizeof(s), "%d:%02d/%d:%02d", at / 60, at % 60, of / 60, of % 60);
		text(bar, TRACK_END + 8, s);
	}
	for (int i = 0; i < 14; i++) {
		fill(bar, QUIT_START + 9 + i, 9 + i, 2, 2, 0xffe0e0e0);
		fill(bar, QUIT_START + 22 - i, 9 + i, 2, 2, 0xffe0e0e0);
	}
}

/* ---- buffers ---- */

static void buffer_release(void *data, struct wl_buffer *wl)
{
	(void)wl;
	((struct buffer *)data)->busy = false;
}

static const struct wl_buffer_listener buffer_listener = { buffer_release };

static void buffer_free(struct buffer *b)
{
	struct drm_gem_close close_bo = { .handle = b->handle };

	if (b->wl)
		wl_buffer_destroy(b->wl);
	if (b->pixels)
		munmap(b->pixels, b->size);
	if (b->handle)
		ioctl(p.drm, DRM_IOCTL_GEM_CLOSE, &close_bo);
	memset(b, 0, sizeof(*b));
}

/* Where the VideoCore composites the windows (the session says so with ARGON_WS_DMABUF=0), the compositor sends their
 * pictures to the firmware itself and has to read them: shared memory, not a V3D buffer */
static int buffer_alloc_shm(struct buffer *b)
{
	static unsigned int serial;
	struct wl_shm_pool *pool;
	char name[32];
	void *pixels;
	int fd;

	snprintf(name, sizeof(name), "/pdv.%u.%u", (unsigned)getpid(), ++serial);
	if ((fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600)) < 0)
		return -1;
	shm_unlink(name);
	if (ftruncate(fd, (off_t)b->size) ||
	    (pixels = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) == MAP_FAILED) {
		close(fd);
		return -1;
	}
	b->pixels = pixels;
	pool = wl_shm_create_pool(p.shm, fd, (int32_t)b->size);
	b->wl = wl_shm_pool_create_buffer(pool, 0, p.width, p.height + BAR, p.width * 4, WL_SHM_FORMAT_XRGB8888);
	wl_shm_pool_destroy(pool);
	wl_display_flush(p.display);
	close(fd);
	wl_buffer_add_listener(b->wl, &buffer_listener, b);
	return 0;
}

/* a V3D buffer of the window's size: mapped here, shared with the compositor */
static int buffer_alloc(struct buffer *b)
{
	/* the ISP writes whole groups of 16 rows, which may be more than the bar covers */
	size_t rows = (size_t)((p.height + 15) & ~15);
	size_t size = (size_t)p.width * 4 * (rows > (size_t)(p.height + BAR) ? rows : (size_t)(p.height + BAR));
	struct drm_vc4_create_bo create = { 0 };
	struct drm_vc4_mmap_bo map = { 0 };
	struct drm_prime_handle prime = { .flags = O_CLOEXEC, .fd = -1 };
	struct zwp_linux_buffer_params_v1 *params;
	void *pixels;

	create.size = b->size = (size + 4095) & ~(size_t)4095;
	const char *dmabuf = getenv("ARGON_WS_DMABUF");

	if (dmabuf && !strcmp(dmabuf, "0") && p.shm) {
		if (buffer_alloc_shm(b) == 0)
			return 0;
		fprintf(stderr, "pdvideo: no shared memory of %zu bytes: %s\n", b->size, strerror(errno));
		return -1;
	}
	if (ioctl(p.drm, DRM_IOCTL_VC4_CREATE_BO, &create))
		goto bad;
	b->handle = map.handle = prime.handle = create.handle;
	if (ioctl(p.drm, DRM_IOCTL_VC4_MMAP_BO, &map))
		goto bad;
	pixels = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, p.drm, (off_t)map.offset);
	if (pixels == MAP_FAILED)
		goto bad;
	b->pixels = pixels;
	memset(b->pixels, 0, b->size);
	if (ioctl(p.drm, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime))
		goto bad;
	params = zwp_linux_dmabuf_v1_create_params(p.dmabuf);
	zwp_linux_buffer_params_v1_add(params, prime.fd, 0, 0, (uint32_t)p.width * 4, 0, 0 /* linear */);
	b->wl = zwp_linux_buffer_params_v1_create_immed(params, p.width, p.height + BAR, DRM_FORMAT_XRGB, 0);
	zwp_linux_buffer_params_v1_destroy(params);
	wl_display_flush(p.display); /* the fd goes with the request */
	close(prime.fd);
	wl_buffer_add_listener(b->wl, &buffer_listener, b);
	return 0;
bad:
	fprintf(stderr, "pdvideo: no GPU buffer of %zu bytes: %s\n", b->size, strerror(errno));
	return -1;
}

static struct buffer *free_buffer(void)
{
	for (int i = 0; i < BUFFERS; i++)
		if (!p.buffers[i].busy && i != p.ready && i != p.shown)
			return &p.buffers[i];
	return NULL;
}

static void commit(struct buffer *b, int y, int height)
{
	wl_surface_attach(p.surface, b->wl, 0, 0);
	wl_surface_damage_buffer(p.surface, 0, y, p.width, height);
	wl_surface_commit(p.surface);
	b->busy = true;
}

/* the controls changed and the picture did not */
static void redraw_bar(void)
{
	if (p.shown < 0 || p.resized)
		return;
	draw_bar(&p.buffers[p.shown]);
	commit(&p.buffers[p.shown], p.height, BAR);
}

/* the picture's size for what the window was asked to be */
static void layout(void)
{
	int width = p.video_width, height, w = p.want_width, h = p.want_height - BAR;

	if (p.aspect > 0)
		width = (int)(p.video_height * p.aspect + 0.5);
	if (w > 0 && h > 0) {
		/* the dimension that moved leads, so that dragging either edge does something */
		bool by_height = p.width && w == p.width && h != p.height;

		width = by_height ? (int)(h * p.aspect) : w;
		if (p.fullscreen_now && (int)(h * p.aspect) < width)
			width = (int)(h * p.aspect);
	}
	if (width > MAX_WIDTH)
		width = MAX_WIDTH;
	if ((int)(width / p.aspect) > MAX_HEIGHT)
		width = (int)(MAX_HEIGHT * p.aspect);
	width &= ~31;
	if (width < MIN_WIDTH)
		width = MIN_WIDTH;
	height = ((int)(width / p.aspect + 0.5) + 1) & ~1;
	if (width == p.width && height == p.height)
		return;
	p.width = width;
	p.height = height;
	p.resized = true;
}

static int convert_into(struct buffer *b, const struct mmal_picture *picture)
{
	int64_t began = now_us(), took;

	if (mmal_convert(p.mmal, picture->index, b->pixels, p.width, p.height))
		return -1;
	took = now_us() - began;
	p.convert_total += took;
	if (took > p.convert_worst)
		p.convert_worst = took;
	p.conversions++;
	return 0;
}

/* new buffers of the new size, with the picture that was on the screen */
static int apply_size(void)
{
	for (int i = 0; i < BUFFERS; i++)
		buffer_free(&p.buffers[i]);
	p.ready = p.shown = -1;
	p.resized = false;
	for (int i = 0; i < BUFFERS; i++)
		if (buffer_alloc(&p.buffers[i]))
			return -1;
	/* nothing behind the window shows through it: the compositor need not draw what it covers */
	{
		struct wl_region *opaque = wl_compositor_create_region(p.compositor);

		wl_region_add(opaque, 0, 0, p.width, p.height + BAR);
		wl_surface_set_opaque_region(p.surface, opaque);
		wl_region_destroy(opaque);
	}
	if (p.have_current) {
		if (convert_into(&p.buffers[0], &p.current))
			return -1;
		draw_bar(&p.buffers[0]);
		commit(&p.buffers[0], 0, p.height + BAR);
		p.shown = 0;
	}
	return 0;
}

/* ---- the film ---- */

static int film_open(const char *path)
{
	const AVBitStreamFilter *filter = av_bsf_get_by_name("h264_mp4toannexb");
	AVStream *s;
	AVRational sar;

	if (avformat_open_input(&p.format, path, NULL, NULL) < 0 || avformat_find_stream_info(p.format, NULL) < 0) {
		fprintf(stderr, "pdvideo: cannot read %s\n", path);
		return -1;
	}
	p.stream = av_find_best_stream(p.format, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
	if (p.stream < 0 || p.format->streams[p.stream]->codecpar->codec_id != AV_CODEC_ID_H264) {
		fprintf(stderr, "pdvideo: %s has no H.264 video, the only kind the VideoCore IV decodes here\n", path);
		return -1;
	}
	for (unsigned i = 0; i < p.format->nb_streams; i++)
		if ((int)i != p.stream)
			p.format->streams[i]->discard = AVDISCARD_ALL;
	s = p.format->streams[p.stream];
	p.video_width = s->codecpar->width;
	p.video_height = s->codecpar->height;
	if (p.video_width <= 0 || p.video_height <= 0 || p.video_width > 1920 || p.video_height > 1088) {
		fprintf(stderr, "pdvideo: the VideoCore IV decodes up to 1920x1080, not %dx%d\n", p.video_width,
		        p.video_height);
		return -1;
	}
	sar = av_guess_sample_aspect_ratio(p.format, s, NULL);
	p.aspect = (double)p.video_width / p.video_height;
	if (sar.num > 0 && sar.den > 0)
		p.aspect *= av_q2d(sar);
	p.start = s->start_time == AV_NOPTS_VALUE ? 0 : av_rescale_q(s->start_time, s->time_base, AV_TIME_BASE_Q);
	p.duration = p.format->duration == AV_NOPTS_VALUE ? 0 : p.format->duration;
	p.frame_time = s->avg_frame_rate.num ? av_rescale(1000000, s->avg_frame_rate.den, s->avg_frame_rate.num)
	                                     : 40000;
	if (!filter || av_bsf_alloc(filter, &p.bsf) < 0 || avcodec_parameters_copy(p.bsf->par_in, s->codecpar) < 0)
		return -1;
	p.bsf->time_base_in = s->time_base;
	p.packet = av_packet_alloc();
	return p.packet && av_bsf_init(p.bsf) >= 0 ? 0 : -1;
}

/* the next access unit in annex B form, pts in microseconds from the start */
static bool read_packet(void)
{
	for (;;) {
		int ret = av_bsf_receive_packet(p.bsf, p.packet);

		if (ret == 0) {
			if (p.packet->pts == AV_NOPTS_VALUE)
				p.packet->pts = p.packet->dts;
			if (p.packet->pts != AV_NOPTS_VALUE)
				p.packet->pts = av_rescale_q(p.packet->pts, p.bsf->time_base_out, AV_TIME_BASE_Q) -
				                p.start;
			return true;
		}
		if (ret != AVERROR(EAGAIN))
			return false;
		do {
			ret = av_read_frame(p.format, p.packet);
			if (ret >= 0 && p.packet->stream_index != p.stream) {
				av_packet_unref(p.packet);
				ret = AVERROR(EAGAIN);
			}
		} while (ret == AVERROR(EAGAIN));
		if (ret < 0 || av_bsf_send_packet(p.bsf, p.packet) < 0) {
			av_packet_unref(p.packet);
			return false;
		}
	}
}

static int feed(void)
{
	while (mmal_can_feed(p.mmal)) {
		int taken;

		if (!p.have_packet) {
			if (p.file_done || !read_packet()) {
				p.file_done = true;
				return mmal_end(p.mmal);
			}
			p.have_packet = true;
			p.packet_taken = 0;
		}
		taken = mmal_feed(p.mmal, p.packet->data + p.packet_taken, p.packet->size - p.packet_taken,
		                  p.packet->pts);
		if (taken < 0)
			return -1;
		p.packet_taken += taken;
		if (p.packet_taken == p.packet->size) {
			av_packet_unref(p.packet);
			p.have_packet = false;
		}
	}
	return 0;
}

static void set_paused(bool paused)
{
	int64_t now = now_us();

	if (p.paused == paused)
		return;
	p.paused = paused;
	if (paused) {
		audio_stop();
		p.playing_total += now - p.playing_since;
	} else
		p.playing_since = now;
	p.clock_wall = 0; /* the clock starts again at the next picture */
	redraw_bar();
}

/* a new decoder from the key frame on the far side of target: quicker than draining the old one */
static int seek(int64_t target)
{
	int64_t ts;
	bool forward = target > p.position;

	if (target < 0)
		target = 0;
	if (p.duration > 0 && target > p.duration - 500000)
		target = p.duration > 500000 ? p.duration - 500000 : 0;
	ts = target + p.start;
	if (avformat_seek_file(p.format, -1, forward ? ts - 500000 : INT64_MIN, ts, forward ? INT64_MAX : ts, 0) < 0 &&
	    av_seek_frame(p.format, -1, ts, AVSEEK_FLAG_BACKWARD) < 0)
		return 0;
	audio_stop();
	av_bsf_flush(p.bsf);
	av_packet_unref(p.packet);
	p.have_packet = p.file_done = false;
	p.have_current = p.have_next = false;
	p.ready = -1;
	p.at_end = false;
	mmal_close(p.mmal);
	p.mmal = mmal_open(p.video_width, p.video_height);
	if (!p.mmal)
		return -1;
	p.position = target;
	p.clock_wall = 0;
	p.show_one = true;
	p.last_seek = now_us();
	return 0;
}

static void toggle(void)
{
	if (p.at_end) {
		seek(0);
		set_paused(false);
		p.at_end = false;
		redraw_bar();
	} else {
		set_paused(!p.paused);
	}
}

static void toggle_fullscreen(void)
{
	p.fullscreen = !p.fullscreen;
	if (p.fullscreen)
		xdg_toplevel_set_fullscreen(p.toplevel, NULL);
	else
		xdg_toplevel_unset_fullscreen(p.toplevel);
}

/* shows the next picture when its time has come. Returns microseconds until there is something to do */
static int64_t advance(void)
{
	int64_t now = now_us(), due;

	if (!p.have_next && mmal_next_picture(p.mmal, &p.next))
		p.have_next = true;
	if (!p.have_next) {
		if (mmal_drained(p.mmal) && !p.at_end) {
			p.at_end = true;
			if (p.autoexit)
				p.quit = true;
			redraw_bar();
		}
		return 2000;
	}
	if (p.paused && !p.show_one)
		return 100000;
	due = p.clock_wall && !p.show_one ? p.clock_wall + (p.next.pts - p.clock_pts) : now;
	/* more than a picture late: skip to catch up, or start the clock again after a stall */
	if (now - due > 500000) {
		p.clock_wall = 0;
		due = now;
	} else if (now - due > p.frame_time && p.ready < 0) {
		mmal_release(p.mmal, p.next.index);
		p.have_next = false;
		p.dropped++;
		return 0;
	}
	if (p.ready < 0) {
		struct buffer *b = free_buffer();

		if (!b) /* the compositor holds them all: minimised, or behind */
			return 2000;
		if (convert_into(b, &p.next))
			return 0;
		p.ready = (int)(b - p.buffers);
		now = now_us();
	}
	if (due - now > 1000)
		return due - now;
	p.position = p.next.pts;
	draw_bar(&p.buffers[p.ready]);
	commit(&p.buffers[p.ready], 0, p.height + BAR);
	p.shown = p.ready;
	p.ready = -1;
	if (p.have_current)
		mmal_release(p.mmal, p.current.index);
	p.current = p.next;
	p.have_current = true;
	p.have_next = false;
	if (!p.clock_wall) {
		p.clock_wall = now;
		p.clock_pts = p.current.pts;
		if (!p.paused)
			audio_play(p.current.pts);
	}
	if (p.show_one) {
		p.show_one = false;
		if (p.paused)
			p.clock_wall = 0;
	}
	p.frames++;
	return 0;
}

/* ---- input ---- */

static void key(uint32_t code)
{
	switch (code) {
	case KEY_ESC:
	case KEY_Q:     p.quit = true; break;
	case KEY_SPACE: toggle(); break;
	case KEY_LEFT:  seek(p.position - 10000000); break;
	case KEY_RIGHT: seek(p.position + 10000000); break;
	case KEY_DOWN:  seek(p.position - 60000000); break;
	case KEY_UP:    seek(p.position + 60000000); break;
	case KEY_HOME:  seek(0); break;
	case KEY_F:     toggle_fullscreen(); break;
	}
}

static void seek_to_pointer(void)
{
	double at = (double)(p.x - TRACK_START) / (TRACK_END - TRACK_START);

	seek((int64_t)((at < 0 ? 0 : at > 1 ? 1 : at) * p.duration));
}

static void pointer_enter(void *d, struct wl_pointer *w, uint32_t serial, struct wl_surface *s, wl_fixed_t x,
                          wl_fixed_t y)
{
	(void)d, (void)w, (void)serial, (void)s;
	p.x = wl_fixed_to_int(x);
	p.y = wl_fixed_to_int(y);
}

static void pointer_leave(void *d, struct wl_pointer *w, uint32_t serial, struct wl_surface *s)
{
	(void)d, (void)w, (void)serial, (void)s;
	p.dragging = false;
}

static void pointer_motion(void *d, struct wl_pointer *w, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
	(void)d, (void)w, (void)time;
	p.x = wl_fixed_to_int(x);
	p.y = wl_fixed_to_int(y);
	/* a drag along the track seeks as it goes, a few times a second at most */
	if (p.dragging && now_us() - p.last_seek > 250000)
		seek_to_pointer();
}

static void pointer_button(void *d, struct wl_pointer *w, uint32_t serial, uint32_t time, uint32_t button,
                           uint32_t state)
{
	(void)d, (void)w, (void)serial, (void)time;
	if (button != BTN_LEFT)
		return;
	if (state != WL_POINTER_BUTTON_STATE_PRESSED) {
		if (p.dragging)
			seek_to_pointer();
		p.dragging = false;
		return;
	}
	if (p.y < p.height || p.x < PLAY_END)
		toggle();
	else if (p.x >= QUIT_START)
		p.quit = true;
	else if (p.x >= TRACK_START - 4 && p.x <= TRACK_END + 4 && p.duration > 0) {
		p.dragging = true;
		seek_to_pointer();
	}
}

static void pointer_axis(void *d, struct wl_pointer *w, uint32_t time, uint32_t axis, wl_fixed_t value)
{
	(void)d, (void)w, (void)time, (void)axis, (void)value;
}

static const struct wl_pointer_listener pointer_listener = {
	.enter = pointer_enter, .leave = pointer_leave, .motion = pointer_motion, .button = pointer_button,
	.axis = pointer_axis,
};

static void keyboard_keymap(void *d, struct wl_keyboard *k, uint32_t format, int32_t fd, uint32_t size)
{
	(void)d, (void)k, (void)format, (void)size;
	close(fd); /* the keys used here are where they are on any layout */
}

static void keyboard_enter(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s,
                           struct wl_array *keys)
{
	(void)d, (void)k, (void)serial, (void)s, (void)keys;
}

static void keyboard_leave(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s)
{
	(void)d, (void)k, (void)serial, (void)s;
}

static void keyboard_key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t time, uint32_t code, uint32_t state)
{
	(void)d, (void)k, (void)serial, (void)time;
	if (state == WL_KEYBOARD_KEY_STATE_PRESSED)
		key(code);
}

static void keyboard_modifiers(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t a, uint32_t b, uint32_t c,
                               uint32_t group)
{
	(void)d, (void)k, (void)serial, (void)a, (void)b, (void)c, (void)group;
}

static const struct wl_keyboard_listener keyboard_listener = {
	.keymap = keyboard_keymap, .enter = keyboard_enter, .leave = keyboard_leave, .key = keyboard_key,
	.modifiers = keyboard_modifiers,
};

static void seat_capabilities(void *d, struct wl_seat *seat, uint32_t caps)
{
	(void)d;
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !p.pointer) {
		p.pointer = wl_seat_get_pointer(seat);
		wl_pointer_add_listener(p.pointer, &pointer_listener, NULL);
	}
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !p.keyboard) {
		p.keyboard = wl_seat_get_keyboard(seat);
		wl_keyboard_add_listener(p.keyboard, &keyboard_listener, NULL);
	}
}

static void seat_name(void *d, struct wl_seat *seat, const char *name)
{
	(void)d, (void)seat, (void)name;
}

static const struct wl_seat_listener seat_listener = { seat_capabilities, seat_name };

/* ---- the window ---- */

static void wm_ping(void *d, struct xdg_wm_base *wm, uint32_t serial)
{
	(void)d;
	xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener wm_listener = { wm_ping };

static void surface_configure(void *d, struct xdg_surface *s, uint32_t serial)
{
	(void)d;
	xdg_surface_ack_configure(s, serial);
	p.configured = true;
	layout();
}

static const struct xdg_surface_listener xdg_surface_listener = { surface_configure };

static void toplevel_configure(void *d, struct xdg_toplevel *t, int32_t width, int32_t height, struct wl_array *states)
{
	uint32_t *state;

	(void)d, (void)t;
	p.fullscreen_now = false;
	wl_array_for_each(state, states)
		if (*state == XDG_TOPLEVEL_STATE_FULLSCREEN || *state == XDG_TOPLEVEL_STATE_MAXIMIZED)
			p.fullscreen_now = true;
	p.want_width = width;
	p.want_height = height;
}

static void toplevel_close(void *d, struct xdg_toplevel *t)
{
	(void)d, (void)t;
	p.quit = true;
}

static const struct xdg_toplevel_listener toplevel_listener = {
	.configure = toplevel_configure, .close = toplevel_close,
};

static void global(void *d, struct wl_registry *r, uint32_t name, const char *interface, uint32_t version)
{
	(void)d;
	if (!strcmp(interface, wl_compositor_interface.name) && version >= 4) {
		p.compositor = wl_registry_bind(r, name, &wl_compositor_interface, 4);
	} else if (!strcmp(interface, wl_seat_interface.name)) {
		p.seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
		wl_seat_add_listener(p.seat, &seat_listener, NULL);
	} else if (!strcmp(interface, xdg_wm_base_interface.name)) {
		p.wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(p.wm, &wm_listener, NULL);
	} else if (!strcmp(interface, zxdg_decoration_manager_v1_interface.name)) {
		p.decorations = wl_registry_bind(r, name, &zxdg_decoration_manager_v1_interface, 1);
	} else if (!strcmp(interface, wl_shm_interface.name)) {
		p.shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	} else if (!strcmp(interface, zwp_linux_dmabuf_v1_interface.name) && version >= 3) {
		p.dmabuf = wl_registry_bind(r, name, &zwp_linux_dmabuf_v1_interface, 3);
	}
}

static void global_remove(void *d, struct wl_registry *r, uint32_t name)
{
	(void)d, (void)r, (void)name;
}

static const struct wl_registry_listener registry_listener = { global, global_remove };

static int window_open(const char *title)
{
	struct wl_registry *registry;

	p.drm = open(RENDER_NODE, O_RDWR | O_CLOEXEC);
	if (p.drm < 0) {
		fprintf(stderr, "pdvideo: %s: %s\n", RENDER_NODE, strerror(errno));
		return -1;
	}
	p.display = wl_display_connect(NULL);
	if (!p.display) {
		fprintf(stderr, "pdvideo: no Wayland display\n");
		return -1;
	}
	registry = wl_display_get_registry(p.display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(p.display);
	if (!p.compositor || !p.wm || !p.dmabuf) {
		fprintf(stderr, "pdvideo: the compositor takes no dma-bufs (is it drawing on the GPU?)\n");
		return -1;
	}
	p.surface = wl_compositor_create_surface(p.compositor);
	p.xdg_surface = xdg_wm_base_get_xdg_surface(p.wm, p.surface);
	xdg_surface_add_listener(p.xdg_surface, &xdg_surface_listener, NULL);
	p.toplevel = xdg_surface_get_toplevel(p.xdg_surface);
	xdg_toplevel_add_listener(p.toplevel, &toplevel_listener, NULL);
	xdg_toplevel_set_title(p.toplevel, title);
	xdg_toplevel_set_app_id(p.toplevel, "pdvideo");
	if (p.decorations)
		zxdg_toplevel_decoration_v1_set_mode(
		    zxdg_decoration_manager_v1_get_toplevel_decoration(p.decorations, p.toplevel),
		    ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
	wl_surface_commit(p.surface);
	while (!p.configured)
		if (wl_display_roundtrip(p.display) < 0)
			return -1;
	return 0;
}

/* the window's buffer as it was last shown, written out: for tests, nothing else can read the screen */
static void dump(void)
{
	FILE *f = p.shown >= 0 ? fopen("/tmp/pdvideo.ppm", "w") : NULL;

	if (!f)
		return;
	fprintf(f, "P6\n%d %d\n255\n", p.width, p.height + BAR);
	for (size_t i = 0; i < (size_t)p.width * (p.height + BAR); i++) {
		uint32_t px = p.buffers[p.shown].pixels[i];
		uint8_t rgb[3] = { px >> 16, px >> 8, px };

		fwrite(rgb, 1, 3, f);
	}
	fclose(f);
}

/* handles what the compositor sent, waiting up to timeout_ms; with control, also stdin */
static int dispatch(int timeout_ms, bool *control)
{
	struct pollfd fds[2] = { { .fd = wl_display_get_fd(p.display), .events = POLLIN },
	                         { .fd = *control ? 0 : -1, .events = POLLIN } };

	while (wl_display_prepare_read(p.display))
		wl_display_dispatch_pending(p.display);
	wl_display_flush(p.display);
	if (poll(fds, 2, timeout_ms) > 0 && (fds[0].revents & (POLLIN | POLLHUP | POLLERR)))
		wl_display_read_events(p.display);
	else
		wl_display_cancel_read(p.display);
	if (wl_display_dispatch_pending(p.display) < 0)
		return -1;
	/* --control: a letter a time, for driving the player from a script or over ssh */
	if (fds[1].revents & (POLLIN | POLLHUP)) {
		char line[64];
		int w, h;
		ssize_t n = read(0, line, sizeof(line) - 1);

		if (n <= 0) {
			*control = false;
			return 0;
		}
		line[n] = 0;
		if (sscanf(line, "size %d %d", &w, &h) == 2) {
			p.want_width = w;
			p.want_height = h;
			layout();
		} else {
			switch (line[0]) {
			case 'p': key(KEY_SPACE); break;
			case 'r': key(KEY_RIGHT); break;
			case 'l': key(KEY_LEFT); break;
			case 'h': key(KEY_HOME); break;
			case 'f': key(KEY_F); break;
			case 'q': key(KEY_Q); break;
			case 'd': dump(); break;
			}
		}
		fprintf(stderr, "pdvideo: control %c: %s at %.2f s, window %dx%d\n", line[0],
		        p.paused ? "paused" : "playing", p.position / 1e6, p.width, p.height + BAR);
	}
	return 0;
}

static void report(void)
{
	struct rusage u;
	int64_t now = now_us();
	double cpu, wall = (now - p.began) / 1e6;
	double playing = (p.playing_total + (p.paused ? 0 : now - p.playing_since)) / 1e6;

	getrusage(RUSAGE_SELF, &u);
	cpu = u.ru_utime.tv_sec + u.ru_stime.tv_sec + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
	fprintf(stderr,
	        "pdvideo: %dx%d: %llu pictures shown in %.1f s (%.2f fps), %llu dropped, "
	        "conversion %.1f ms average %.1f ms worst, cpu %.1f%% of one core\n",
	        p.width, p.height, (unsigned long long)p.frames, playing, playing > 0 ? p.frames / playing : 0,
	        (unsigned long long)p.dropped, p.conversions ? p.convert_total / 1e3 / p.conversions : 0,
	        p.convert_worst / 1e3, wall > 0 ? 100 * cpu / wall : 0);
}

static volatile sig_atomic_t interrupted;

static void on_signal(int signal)
{
	(void)signal;
	interrupted = 1;
}

int main(int argc, char **argv)
{
	const char *path = NULL, *title;
	bool control = false, fullscreen = false;
	int64_t reported;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--stats"))
			p.stats = true;
		else if (!strcmp(argv[i], "--autoexit"))
			p.autoexit = true;
		else if (!strcmp(argv[i], "--control"))
			control = true;
		else if (!strcmp(argv[i], "--fullscreen"))
			fullscreen = true;
		else if (argv[i][0] != '-' && !path)
			path = argv[i];
		else
			path = NULL, i = argc;
	}
	if (!path) {
		fprintf(stderr, "usage: pdvideo [--fullscreen] [--autoexit] [--stats] [--control] <file>\n");
		return 2;
	}
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	av_log_set_level(AV_LOG_ERROR);
	p.ready = p.shown = -1;
	if (film_open(path))
		return 1;
	p.mmal = mmal_open(p.video_width, p.video_height);
	if (!p.mmal)
		return 1;
	title = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
	if (window_open(title))
		return 1;
	if (fullscreen)
		toggle_fullscreen();
	audio_open(path, p.start);
	p.began = p.playing_since = reported = now_us();

	while (!p.quit && !interrupted) {
		int64_t wait;

		if (p.resized && apply_size())
			break;
		if (!p.mmal || mmal_poll(p.mmal, 0) || feed())
			break;
		wait = advance();
		/* the VideoCore's messages are not something poll() can wait for: look again soon */
		if (wait > (p.paused && !p.show_one ? 100000 : 4000))
			wait = p.paused && !p.show_one ? 100000 : 4000;
		if (dispatch((int)(wait / 1000), &control))
			break;
		if (p.stats && now_us() - reported > 5000000) {
			reported = now_us();
			report();
		}
	}
	report();
	audio_close();
	mmal_close(p.mmal);
	wl_display_disconnect(p.display);
	return p.quit || interrupted ? 0 : 1;
}
