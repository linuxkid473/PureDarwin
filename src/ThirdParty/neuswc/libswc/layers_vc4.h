/* layers_vc4.h - the VideoCore IV composites the windows: each view is a layer of the firmware's display
 * Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MIT
 *
 * Included by compositor.c, whose repaint_view draws a view. Here it draws into a small see-through buffer, which is
 * sent to a picture the firmware holds, and only what a client changed is drawn and sent again. Moving or restacking a
 * window changes where its layer is and draws nothing. Whatever cannot be a layer (zoom, the selection overlay, no
 * picture memory left) puts the whole screen back on the GPU path until it can.
 *
 * The firmware's "DISP" VCHIQ service through /dev/pdvchiq, messages laid out as in the Raspberry Pi userland headers
 * (interface/vmcs_host/vc_vchi_dispmanx.c, Copyright (c) 2012 Broadcom Europe Ltd, BSD-3-Clause).
 */

#include <sys/ioccom.h>
#include <sys/ioctl.h>
#include <math.h>
#include <pthread.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

struct pdvchiq_open {
	uint32_t fourcc;
	uint16_t version, version_min;
};
struct pdvchiq_io {
	uint64_t buf;
	uint32_t len;
	uint32_t timeout_ms;
};
#define PDVCHIQ_OPEN	_IOW('V', 1, struct pdvchiq_open)
#define PDVCHIQ_SEND	_IOW('V', 2, struct pdvchiq_io)
#define PDVCHIQ_RECV	_IOWR('V', 3, struct pdvchiq_io)
struct pdvchiq_bulk_cmd {
	struct pdvchiq_io msg, data;
};
#define PDVCHIQ_CMD_BULK_TX	_IOW('V', 6, struct pdvchiq_bulk_cmd)

enum {
	DISPMAN_RESOURCE_CREATE = 3, DISPMAN_RESOURCE_DELETE = 5, DISPMAN_DISPLAY_OPEN = 8, DISPMAN_UPDATE_START = 16,
	DISPMAN_UPDATE_SUBMIT_SYNC = 18, DISPMAN_ELEMENT_ADD = 19, DISPMAN_ELEMENT_REMOVE = 21,
	DISPMAN_ELEMENT_CHANGE_ATTRIBUTES = 24, DISPMAN_BULK_WRITE = 27,
};
#define DISPMAN_NO_REPLY	(1u << 31)
#define DISPMAN_ARGB8888	43
#define DISPMAN_ALPHA_PREMULT	(1u << 16)	/* alpha from the picture, its colours already multiplied by it */
#define DISPMAN_CHANGE_LAYER	(1u << 0)
#define DISPMAN_CHANGE_DEST	(1u << 2)
#define DISPMAN_CHANGE_SRC	(1u << 3)
/* above the firmware's framebuffer and below anything that asks to be on top of everything */
#define LAYER_BASE		10

#define LAYER_MAX_WIDTH		2048
#define LAYER_BAND		192	/* rows drawn and sent at a time */
#define LAYER_DEAD		64

struct pd_layer {
	uint32_t resource, element;
	int32_t x, y, z, w, h;
	/* what has changed in it, relative to the view's own corner, and whether all of it has */
	pixman_region32_t dirty;
	bool all;
	/* the GPU's copy of a shared memory window was not brought up to date */
	bool stale;
};

static struct {
	int fd;
	uint32_t display;
	bool tried, showing;
	struct wld_buffer *scratch;
	uint32_t *rows;
	struct timespec retry;
	/* layers of views that are gone, to take off the screen with the next update */
	struct {
		uint32_t resource, element;
	} dead[LAYER_DEAD];
	unsigned int ndead;
} layers = { .fd = -1 };

static bool
disp_send(uint32_t command, const void *params, size_t len)
{
	uint32_t message[64];
	struct pdvchiq_io io = { (uintptr_t)message, (uint32_t)len + 4, 1000 };

	message[0] = command;
	memcpy(message + 1, params, len);
	return ioctl(layers.fd, PDVCHIQ_SEND, &io) == 0;
}

/* a command that is answered with one word, 0 when anything went wrong: no handle is 0 */
static uint32_t
disp_call(uint32_t command, const void *params, size_t len)
{
	uint32_t reply[8] = { 0 };
	struct pdvchiq_io io = { (uintptr_t)reply, sizeof(reply), 2000 };

	if (!disp_send(command, params, len) || ioctl(layers.fd, PDVCHIQ_RECV, &io) != 0)
		return 0;
	return reply[0];
}

static void
disp_submit(uint32_t update)
{
	/* the answer to this one is a status, 0 for success */
	(void)disp_call(DISPMAN_UPDATE_SUBMIT_SYNC, &update, 4);
}

/* ARGON_LAYERS_TRACE: every 5 s, the frames shown, the rows drawn for them and the time they took */
static struct {
	int on;
	unsigned long frames, rows;
	double spent, worst, since, composing, sending;
} layer_stats = { -1 };

static double
layers_now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void
layers_count(double began)
{
	double now = layers_now(), took = now - began;

	if (layer_stats.on < 0)
		layer_stats.on = getenv("ARGON_LAYERS_TRACE") != NULL;
	if (!layer_stats.on)
		return;
	layer_stats.frames++;
	layer_stats.spent += took;
	if (took > layer_stats.worst)
		layer_stats.worst = took;
	if (now - layer_stats.since < 5)
		return;
	fprintf(stderr, "ARGON-LAYERS %lu frames in %.1f s, %lu rows drawn, %.1f ms a frame, worst %.1f ms, %.0f ms composing, %.0f ms sending\n",
	        layer_stats.frames, now - layer_stats.since, layer_stats.rows,
	        layer_stats.spent * 1000 / layer_stats.frames, layer_stats.worst * 1000,
	        layer_stats.composing * 1000, layer_stats.sending * 1000);
	layer_stats.composing = layer_stats.sending = 0;
	layer_stats.frames = layer_stats.rows = 0;
	layer_stats.spent = layer_stats.worst = 0;
	layer_stats.since = now;
}

static bool
layers_open(void)
{
	struct pdvchiq_open service = { (uint32_t)'D' << 24 | 'I' << 16 | 'S' << 8 | 'P', 1, 1 };
	const char *want = getenv("ARGON_LAYERS");
	uint32_t device = 0;

	if (layers.tried)
		return layers.fd >= 0;
	layers.tried = true;
	if (!want || strcmp(want, "1"))
		return false;
	layers.fd = open("/dev/pdvchiq", O_RDWR | O_CLOEXEC);
	if (layers.fd < 0 || ioctl(layers.fd, PDVCHIQ_OPEN, &service) != 0 ||
	    !(layers.display = disp_call(DISPMAN_DISPLAY_OPEN, &device, 4)) ||
	    !(layers.scratch = wld_create_buffer(swc.backend->context, LAYER_MAX_WIDTH, LAYER_BAND,
	                                         WLD_FORMAT_ARGB8888, WLD_FLAG_MAP)) ||
	    !(layers.rows = malloc((size_t)LAYER_MAX_WIDTH * LAYER_BAND * 4))) {
		fprintf(stderr, "ARGON-LAYERS unavailable, composing on the GPU\n");
		if (layers.fd >= 0)
			close(layers.fd);
		layers.fd = -1;
		return false;
	}
	fprintf(stderr, "ARGON-LAYERS the VideoCore composites the windows\n");
	return true;
}

static void
layer_bury(struct pd_layer *layer)
{
	if (!layer->resource && !layer->element)
		return;
	if (layers.ndead < LAYER_DEAD) {
		layers.dead[layers.ndead].resource = layer->resource;
		layers.dead[layers.ndead].element = layer->element;
		layers.ndead++;
	}
	layer->resource = layer->element = 0;
}

/* a view is going: its layer comes off the screen with the next update */
static void
layer_destroy(struct compositor_view *view)
{
	if (!view->layer)
		return;
	layer_bury(view->layer);
	pixman_region32_fini(&view->layer->dirty);
	free(view->layer);
	view->layer = NULL;
}

/* windows with nothing but a title strip drawn round them, which the CPU composes below the strip */
static bool
layer_plain(const struct compositor_view *view)
{
	return !view->decor.right && !view->decor.bottom && !view->decor.left && !view->border.inwidth &&
	       !view->border.outwidth &&
	       (view->base.buffer->format == WLD_FORMAT_ARGB8888 || view->base.buffer->format == WLD_FORMAT_XRGB8888);
}

/* whether the copy of a shared memory window for the GPU can be left out: its layer is composed without it */
static bool
layer_defers_copy(struct compositor_view *view)
{
	if (!layers.showing || !view->layer || view->buffer == view->base.buffer || !view->base.buffer || !layer_plain(view))
		return false;
	view->layer->stale = true;
	return true;
}

static void
layer_copy_now(struct compositor_view *view)
{
	if (!view->layer || !view->layer->stale || !view->buffer || !view->base.buffer || view->buffer == view->base.buffer)
		return;
	view->layer->stale = false;
	wld_set_target_buffer(swc.shm->renderer, view->buffer);
	wld_copy_rectangle(swc.shm->renderer, view->base.buffer, 0, 0, 0, 0, view->base.buffer->width,
	                   view->base.buffer->height);
	wld_flush(swc.shm->renderer);
}

/* something about how the view looks changed that no damage of its own says */
static void
layer_redraw(struct compositor_view *view)
{
	if (view->layer)
		view->layer->all = true;
}

/* the title strip changed (a button lit, a new title): only its rows need drawing */
static void
layer_redraw_strip(struct compositor_view *view)
{
	if (!view->layer)
		return;
	if (!view->decor.top || view->decor.right || view->decor.bottom || view->decor.left) {
		view->layer->all = true;
		return;
	}
	pixman_region32_union_rect(&view->layer->dirty, &view->layer->dirty, 0, -(int32_t)view->decor.top,
	                           view->base.geometry.width, view->decor.top);
}

/* what a client or the compositor changed, in screen coordinates */
static void
layer_damage(struct compositor_view *view, pixman_region32_t *region)
{
	struct pd_layer *layer = view->layer;
	pixman_region32_t relative;

	if (!layer)
		return;
	pixman_region32_init(&relative);
	pixman_region32_copy(&relative, region);
	pixman_region32_translate(&relative, -view->base.geometry.x, -view->base.geometry.y);
	pixman_region32_union(&layer->dirty, &layer->dirty, &relative);
	pixman_region32_fini(&relative);
}

/* how far a point lies outside a rectangle with rounded corners, negative inside (neuwld's renderer.c, MIT) */
static inline float
layer_rounded_distance(float x, float y, float w, float h, float r)
{
	float qx = fabsf(x - w / 2.0f) - (w / 2.0f - r), qy = fabsf(y - h / 2.0f) - (h / 2.0f - r);
	float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;

	return sqrtf(ox * ox + oy * oy) + fminf(qx > qy ? qx : qy, 0.0f) - r;
}

/* the alpha of the window's shadow at a point of the screen, the mask wld_draw_shadow draws */
static inline uint32_t
layer_shadow(const struct compositor_view *view, int32_t x, int32_t y)
{
	const struct swc_rectangle *g = &view->base.geometry;
	/* the shadow falls under the title strip and the content as one window */
	float blur = window_style_byte(8, WINDOW_SHADOW_BLUR), offset = window_style_byte(16, WINDOW_SHADOW_OFFSET);
	float d = layer_rounded_distance(x + 0.5f - g->x, y + 0.5f - (g->y - (int32_t)view->decor.top) - offset,
	                                 g->width, g->height + view->decor.top, view->corner_radius);
	float t = (d + blur / 2.0f) / blur;

	t = t < 0 ? 0 : t > 1 ? 1 : t;
	return (uint32_t)((1 - t * t * (3 - 2 * t)) * window_style_byte(24, WINDOW_SHADOW_ALPHA) + 0.5f);
}

/* the shadow along one row of a window's picture: past the corners' reach it is the same all the way along, so the
 * distance is worked out once for that stretch and for each pixel only at the two ends */
struct layer_row {
	const struct compositor_view *view;
	int32_t y, from, to;
	uint32_t middle;
};

static void
layer_row_start(struct layer_row *row, const struct compositor_view *view, int32_t y)
{
	const struct swc_rectangle *g = &view->base.geometry;
	int32_t reach = (int32_t)view->corner_radius + (int32_t)window_style_byte(8, WINDOW_SHADOW_BLUR);

	row->view = view;
	row->y = y;
	row->from = g->x + reach;
	row->to = g->x + (int32_t)g->width - reach;
	row->middle = row->from < row->to ? layer_shadow(view, row->from, y) : 0;
}

static inline uint32_t
layer_row_shadow(const struct layer_row *row, int32_t x)
{
	return x >= row->from && x < row->to ? row->middle : layer_shadow(row->view, x, row->y);
}

/* a premultiplied pixel over black of the given alpha */
static inline uint32_t
layer_over_shadow(uint32_t pixel, uint32_t shadow)
{
	uint32_t a = pixel >> 24;

	return (pixel & 0x00ffffff) | (a + (shadow * (255 - a) + 127) / 255) << 24;
}

static inline uint32_t
layer_scale(uint32_t pixel, uint32_t c)
{
	uint32_t rb = ((pixel & 0x00ff00ff) * c + 0x00800080) >> 8 & 0x00ff00ff;
	uint32_t ag = ((pixel >> 8 & 0x00ff00ff) * c + 0x00800080) & 0xff00ff00;

	return rb | ag;
}

/* A band goes to the firmware from a thread of its own while the next one is composed: each takes about as long */
static struct {
	pthread_mutex_t lock;
	pthread_cond_t changed;
	uint32_t write[5];
	struct pdvchiq_bulk_cmd both;
	bool started, pending, failed;
	int error, next;
	uint32_t *rows[2];
} layer_sender = { .lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER };

static void *
layer_send_thread(void *arg)
{
	pthread_mutex_lock(&layer_sender.lock);
	for (;;) {
		while (!layer_sender.pending)
			pthread_cond_wait(&layer_sender.changed, &layer_sender.lock);
		pthread_mutex_unlock(&layer_sender.lock);
		bool ok = ioctl(layers.fd, PDVCHIQ_CMD_BULK_TX, &layer_sender.both) == 0;
		int error = errno;
		pthread_mutex_lock(&layer_sender.lock);
		if (!ok) {
			layer_sender.failed = true;
			layer_sender.error = error;
		}
		layer_sender.pending = false;
		pthread_cond_broadcast(&layer_sender.changed);
	}
	return NULL;
}

/* until the band being sent has gone. False, with errno set, if one did not go since the last call */
static bool
layer_send_wait(void)
{
	pthread_mutex_lock(&layer_sender.lock);
	while (layer_sender.pending)
		pthread_cond_wait(&layer_sender.changed, &layer_sender.lock);
	bool ok = !layer_sender.failed;
	layer_sender.failed = false;
	if (!ok)
		errno = layer_sender.error;
	pthread_mutex_unlock(&layer_sender.lock);
	return ok;
}

/* sends the rows in layers.rows, which is then the other buffer: the one just handed over stays untouched */
static bool
layer_send(const uint32_t write[5], uint32_t bytes)
{
	struct pdvchiq_bulk_cmd both = { { (uintptr_t)layer_sender.write, 5 * sizeof(uint32_t), 1000 },
		                         { (uintptr_t)layers.rows, bytes, 2000 } };

	if (!layer_sender.started) {
		pthread_t thread;

		if (pthread_create(&thread, NULL, layer_send_thread, NULL) == 0) {
			pthread_detach(thread);
			layer_sender.rows[0] = layers.rows;
			layer_sender.rows[1] = malloc((size_t)LAYER_MAX_WIDTH * LAYER_BAND * 4);
			layer_sender.started = layer_sender.rows[1] != NULL;
		}
		if (!layer_sender.started) {
			memcpy(layer_sender.write, write, sizeof(layer_sender.write));
			return ioctl(layers.fd, PDVCHIQ_CMD_BULK_TX, &both) == 0;
		}
	}
	if (!layer_send_wait())
		return false;
	pthread_mutex_lock(&layer_sender.lock);
	memcpy(layer_sender.write, write, sizeof(layer_sender.write));
	layer_sender.both = both;
	layer_sender.pending = true;
	pthread_cond_broadcast(&layer_sender.changed);
	pthread_mutex_unlock(&layer_sender.lock);
	layer_sender.next ^= 1;
	layers.rows = layer_sender.rows[layer_sender.next];
	return true;
}

/* what the rows of one band are composed from */
struct layer_job {
	const struct compositor_view *view;
	const struct wld_buffer *source;
	int32_t y, width, height, left, top, radius;
	bool shadow, opaque;
};

static void
layer_compose_rows(const struct layer_job *job, int32_t first, int32_t last)
{
	const struct compositor_view *view = job->view;
	const struct swc_rectangle *g = &view->base.geometry;
	const struct pd_layer *layer = view->layer;
	const struct wld_buffer *source = job->source;
	const int32_t y = job->y, width = job->width, height = job->height, left = job->left, top = job->top, r = job->radius;
	const bool shadow = job->shadow, opaque = job->opaque;

	for (int32_t i = first; i < last; i++) {
		uint32_t *out = layers.rows + (size_t)i * layer->w;
		int32_t py = y + i - top, sy = view->extents.y1 + y + i;
		bool inside = py >= 0 && py < height && width > 0;
		int32_t x0 = inside ? left : layer->w, x1 = inside ? left + width : layer->w;

		struct layer_row row;

		if (shadow)
			layer_row_start(&row, view, sy);
		/* beside the window: nothing but shadow */
		for (int32_t x = 0; x < layer->w; x++) {
			if (x == x0)
				x = x1;
			if (x >= layer->w)
				break;
			out[x] = shadow ? layer_row_shadow(&row, view->extents.x1 + x) << 24 : 0;
		}
		if (!inside)
			continue;

		const uint32_t *in = (const uint32_t *)((const char *)source->map +
		                                        (size_t)(py + view->buffer_offset_y) * source->pitch) +
		                     view->buffer_offset_x;
		uint32_t *to = out + left;

		int32_t x = 0;
		if (opaque) {
#ifdef __ARM_NEON
			const uint32x4_t solid = vdupq_n_u32(0xff000000);
			for (; x + 8 <= width; x += 8) {
				vst1q_u32(to + x, vorrq_u32(vld1q_u32(in + x), solid));
				vst1q_u32(to + x + 4, vorrq_u32(vld1q_u32(in + x + 4), solid));
			}
#endif
			for (; x < width; x++)
				to[x] = in[x] | 0xff000000;
		} else if (!shadow) {
			memcpy(to, in, (size_t)width * 4);
		} else {
#ifdef __ARM_NEON
			/* a window's pixels are nearly all solid: eight at once go across as they are */
			for (; x + 8 <= width; x += 8) {
				uint32x4_t a = vld1q_u32(in + x), b = vld1q_u32(in + x + 4);

				if (vminvq_u32(vandq_u32(a, b)) < 0xff000000u)
					break;
				vst1q_u32(to + x, a);
				vst1q_u32(to + x + 4, b);
			}
#endif
			for (; x < width; x++)
				to[x] = in[x] >> 24 == 255 ? in[x] : layer_over_shadow(in[x], layer_row_shadow(&row, g->x + x));
		}

		/* the title strip brings its own rounded top corners */
		if (!r || (py >= r && py < (int32_t)g->height - r) || (view->decor.top && py < r))
			continue;
		for (int32_t k = 0; k < 2 * r; k++) {
			int32_t x = k < r ? k : (int32_t)g->width - 2 * r + k;

			if (x >= width)
				continue;
			float d = layer_rounded_distance(x + 0.5f, py + 0.5f, g->width, g->height, r);
			uint32_t c = d <= -0.5f ? 255 : d >= 0.5f ? 0 : (uint32_t)((0.5f - d) * 255 + 0.5f);

			if (c == 255)
				continue;
			uint32_t pixel = layer_scale(opaque ? in[x] | 0xff000000 : in[x], c);

			to[x] = shadow ? layer_over_shadow(pixel, layer_row_shadow(&row, g->x + x)) : pixel;
		}
	}
}

/* A band's rows are split between this thread and three more: composing a whole window on one core took as long as
 * sending it. The workers only read the view, and the compositor waits for them before it goes on */
#define LAYER_WORKERS	3

static struct {
	pthread_mutex_t lock;
	pthread_cond_t work, done;
	const struct layer_job *job;
	int32_t rows;
	unsigned long turn;
	int busy, running;
} layer_pool = { .lock = PTHREAD_MUTEX_INITIALIZER, .work = PTHREAD_COND_INITIALIZER, .done = PTHREAD_COND_INITIALIZER };

static void *
layer_worker(void *arg)
{
	const int part = (int)(uintptr_t)arg;
	unsigned long seen = 0;

	pthread_mutex_lock(&layer_pool.lock);
	for (;;) {
		while (layer_pool.turn == seen)
			pthread_cond_wait(&layer_pool.work, &layer_pool.lock);
		seen = layer_pool.turn;
		const struct layer_job *job = layer_pool.job;
		const int32_t rows = layer_pool.rows, parts = layer_pool.running + 1;
		pthread_mutex_unlock(&layer_pool.lock);
		layer_compose_rows(job, rows * part / parts, rows * (part + 1) / parts);
		pthread_mutex_lock(&layer_pool.lock);
		if (!--layer_pool.busy)
			pthread_cond_signal(&layer_pool.done);
	}
	return NULL;
}

static void
layer_compose_split(const struct layer_job *job, int32_t rows)
{
	static bool started;

	if (!started) {
		started = true;
		for (int i = 0; i < LAYER_WORKERS; i++) {
			pthread_t thread;

			if (pthread_create(&thread, NULL, layer_worker, (void *)(uintptr_t)(i + 1)))
				break;
			pthread_detach(thread);
			layer_pool.running++;
		}
	}
	/* a few rows are done before a sleeping thread would have woken */
	if (rows < 24 || !layer_pool.running) {
		layer_compose_rows(job, 0, rows);
		return;
	}
	pthread_mutex_lock(&layer_pool.lock);
	layer_pool.job = job;
	layer_pool.rows = rows;
	layer_pool.busy = layer_pool.running;
	layer_pool.turn++;
	pthread_cond_broadcast(&layer_pool.work);
	pthread_mutex_unlock(&layer_pool.lock);
	layer_compose_rows(job, 0, rows / (layer_pool.running + 1));
	pthread_mutex_lock(&layer_pool.lock);
	while (layer_pool.busy)
		pthread_cond_wait(&layer_pool.done, &layer_pool.lock);
	pthread_mutex_unlock(&layer_pool.lock);
}

/* Composes rows [y, y + rows) of a plain window's picture on the CPU: its own pixels, rounded corners and shadow.
 * Reading the GPU's drawing back took 140 ms a window. Returns false for what only the renderer can draw */
static bool
layer_compose(struct compositor_view *view, int32_t y, int32_t rows)
{
	const struct swc_rectangle *g = &view->base.geometry;
	struct pd_layer *layer = view->layer;
	/* the client's own buffer, which is ordinary memory: reading the GPU's copy of it takes ten times as long */
	struct wld_buffer *source = view->base.buffer;
	bool shadow = view->shadow && g->width >= 32 && g->height >= 32;
	bool opaque;
	int32_t r = view->corner_radius;

	if (!layer_plain(view) || !wld_map(source))
		return false;
	opaque = source->format == WLD_FORMAT_XRGB8888 || view_buffer_is_opaque(view);
	if (2 * r > (int32_t)g->width || 2 * r > (int32_t)g->height)
		r = 0;

	/* the window's rectangle within the picture, cut to what its buffer covers */
	int32_t left = g->x - view->extents.x1, top = g->y - view->extents.y1;
	int32_t width = (int32_t)g->width, height = (int32_t)g->height;
	int32_t have_w = (int32_t)source->width - view->buffer_offset_x, have_h = (int32_t)source->height - view->buffer_offset_y;

	if (width > have_w)
		width = have_w;
	if (height > have_h)
		height = have_h;

	struct layer_job job = { view, source, y, width, height, left, top, r, shadow, opaque };

	layer_compose_split(&job, rows);
	wld_unmap(source);
	return true;
}

/* draws rows [from, to) of the view's layer and sends them to its picture */
static bool
layer_paint(struct compositor_view *view, int32_t from, int32_t to)
{
	struct pd_layer *layer = view->layer;
	struct view fake_view = view->base;
	struct target fake = { .view = &fake_view };
	pixman_region32_t clip;
	bool ok = true;

	/* nothing above hides any of it: the layers above are separate pictures */
	pixman_region32_init(&clip);
	pixman_region32_copy(&clip, &view->clip);
	pixman_region32_clear(&view->clip);

	for (int32_t y = from, step = 0; y < to && ok; y += step) {
		int32_t rows = to - y < LAYER_BAND ? to - y : LAYER_BAND;
		pixman_region32_t band;
		/* the renderer draws the title strip, so it gets bands of its own */
		int32_t strip = view->decor.top ? view->base.geometry.y - view->extents.y1 : 0;
		bool gpu = y < strip;

		if (gpu && y + rows > strip)
			rows = strip - y;

		layer_stats.rows += rows;
		step = rows;
		double started = layers_now();

		if (gpu || !layer_compose(view, y, rows)) {
			/* the strip's rows show nothing of the client's picture */
			if (!gpu)
				layer_copy_now(view);
			fake_view.geometry.x = view->extents.x1;
			fake_view.geometry.y = view->extents.y1 + y;
			fake_view.geometry.width = LAYER_MAX_WIDTH;
			fake_view.geometry.height = LAYER_BAND;
			pixman_region32_init_rect(&band, view->extents.x1, view->extents.y1 + y, layer->w, rows);

			wld_set_target_buffer(swc.backend->renderer, layers.scratch);
			wld_fill_rectangle(swc.backend->renderer, 0x00000000, 0, 0, layer->w, rows);
			repaint_shadow(&fake, view, &band);
			repaint_view(&fake, view, &band);
			pixman_region32_fini(&band);
			/* the renderer draws into its own texture: read what was drawn back, rows as long as the picture's */
			pixman_region32_t drawn;

			pixman_region32_init_rect(&drawn, 0, 0, layer->w, rows);
			ok = wld_gl_present_damage(swc.backend->renderer, layers.scratch, NULL, 0, 0, &drawn, layers.rows,
			                           (size_t)layer->w * 4) == WLD_GL_PRESENT_READ_BACK;
			pixman_region32_fini(&drawn);
			if (!ok)
				break;
		}

		double composed = layers_now();

		uint32_t write[5] = { DISPMAN_BULK_WRITE | DISPMAN_NO_REPLY, layer->resource, (uint32_t)y,
		                      (uint32_t)(rows * layer->w * 4), DISPMAN_ARGB8888 };
		ok = layer_send(write, (uint32_t)(rows * layer->w * 4));
		layer_stats.composing += composed - started;
		layer_stats.sending += layers_now() - composed;
	}
	/* the caller's next command may be about this picture */
	if (layer_sender.started && !layer_send_wait())
		ok = false;
	pixman_region32_copy(&view->clip, &clip);
	pixman_region32_fini(&clip);
	return ok;
}

static void
layers_bury_dead(uint32_t update)
{
	for (unsigned int i = 0; i < layers.ndead; i++) {
		uint32_t params[2] = { update, layers.dead[i].element };

		if (layers.dead[i].element)
			disp_send(DISPMAN_ELEMENT_REMOVE | DISPMAN_NO_REPLY, params, sizeof(params));
	}
}

static void
layers_free_dead(void)
{
	for (unsigned int i = 0; i < layers.ndead; i++)
		if (layers.dead[i].resource)
			(void)disp_call(DISPMAN_RESOURCE_DELETE, &layers.dead[i].resource, 4);
	layers.ndead = 0;
}

static uint32_t
layers_start(uint32_t *update)
{
	uint32_t priority = 10;

	if (!*update)
		*update = disp_call(DISPMAN_UPDATE_START, &priority, 4);
	return *update;
}

/* everything off the screen, for the GPU to take over */
static void
layers_hide(void)
{
	struct compositor_view *view;
	uint32_t update = 0;

	wl_list_for_each(view, &compositor.views, link)
		if (view->layer) {
			layer_copy_now(view);
			layer_destroy(view);
		}
	if (layers_start(&update)) {
		layers_bury_dead(update);
		disp_submit(update);
		layers_free_dead();
	}
	layers.showing = false;
}

/* brings the layers up to date with the views. False when this screen has to be composed by the GPU */
static bool
layers_update(struct screen *screen)
{
	struct compositor_view *view;
	uint32_t update = 0;
	int32_t z = LAYER_BASE;
	struct timespec now;
	bool drawn = false;
	double began = layers_now();

	if (!layers_open())
		return false;
	clock_gettime(CLOCK_MONOTONIC, &now);
	/* one screen, and nothing the GPU path draws over the views */
	if (compositor.zoom != 1.0f || overlay.active || swc.screens.next->next != &swc.screens ||
	    now.tv_sec < layers.retry.tv_sec) {
		if (layers.showing)
			goto back;
		return false;
	}

	wl_list_for_each(view, &compositor.views, link)
		if (view->layer &&
		    (!view->visible || !(view->base.screens & screen_mask(screen)) || !view->base.buffer || !view->buffer)) {
			layer_copy_now(view);
			layer_destroy(view);
		}

	wl_list_for_each_reverse(view, &compositor.views, link)
	{
		struct pd_layer *layer;
		int32_t w, h, x, y;

		if (!view->visible || !(view->base.screens & screen_mask(screen)) || !view->base.buffer || !view->buffer)
			continue;
		x = view->extents.x1;
		y = view->extents.y1;
		w = (view->extents.x2 - x + 15) & ~15;
		h = view->extents.y2 - y;
		if (w <= 0 || h <= 0)
			continue;
		if (w > LAYER_MAX_WIDTH)
			goto failed;
		if (!(layer = view->layer)) {
			if (!(layer = view->layer = calloc(1, sizeof(*layer))))
				goto failed;
			pixman_region32_init(&layer->dirty);
		}
		if (layer->w != w || layer->h != h || !layer->resource) {
			uint32_t create[3] = { DISPMAN_ARGB8888, (uint32_t)w, (uint32_t)h };

			layer_bury(layer);
			layer->w = w;
			layer->h = h;
			layer->all = true;
			if (!(layer->resource = disp_call(DISPMAN_RESOURCE_CREATE, create, sizeof(create))))
				goto failed;
		}
		z++;

		if (layer->all || pixman_region32_not_empty(&layer->dirty)) {
			if (layer->all) {
				if (!layer_paint(view, 0, h))
					goto failed;
			} else {
				/* the rows of each changed part: a typed character and a status line at the bottom of a window are
				 * two short bands, not the whole of it */
				int n;
				const pixman_box32_t *box = pixman_region32_rectangles(&layer->dirty, &n);
				int32_t top = view->base.geometry.y - y, from = 0, to = 0;

				for (int i = 0; i < n; i++) {
					int32_t first = box[i].y1 + top < 0 ? 0 : box[i].y1 + top;
					int32_t last = box[i].y2 + top > h ? h : box[i].y2 + top;

					if (first >= last)
						continue;
					if (from < to && first <= to + 16) {
						to = last > to ? last : to;
						continue;
					}
					if (from < to && !layer_paint(view, from, to))
						goto failed;
					from = first;
					to = last;
				}
				if (from < to && !layer_paint(view, from, to))
					goto failed;
			}
			drawn = true;
			layer->all = false;
			pixman_region32_clear(&layer->dirty);
		}

		/* the part of the picture that is on the screen: the firmware stretches one that hangs off an edge */
		const struct swc_rectangle *screen_geometry = &screen->base.geometry;
		int32_t left = x < screen_geometry->x ? screen_geometry->x - x : 0;
		int32_t top = y < screen_geometry->y ? screen_geometry->y - y : 0;
		int32_t right = screen_geometry->x + (int32_t)screen_geometry->width;
		int32_t bottom = screen_geometry->y + (int32_t)screen_geometry->height;
		int32_t cw = (x + w > right ? right - x : w) - left;
		int32_t ch = (y + h > bottom ? bottom - y : h) - top;

		if (cw <= 0 || ch <= 0) {
			/* wholly off it: there is nothing to show until it comes back */
			if (layer->element) {
				if (!layers_start(&update))
					goto failed;
				uint32_t remove[2] = { update, layer->element };

				disp_send(DISPMAN_ELEMENT_REMOVE | DISPMAN_NO_REPLY, remove, sizeof(remove));
				layer->element = 0;
			}
		} else if (!layer->element) {
			if (!layers_start(&update))
				goto failed;
			/* update, display, layer, destination, picture, source in 16.16, protection, alpha flags, opacity
			 * and mask, clamp (nine words), transform */
			uint32_t add[27] = { update, layers.display, (uint32_t)z, (uint32_t)(x + left - screen_geometry->x),
			                     (uint32_t)(y + top - screen_geometry->y), (uint32_t)cw, (uint32_t)ch, layer->resource,
			                     (uint32_t)left << 16, (uint32_t)top << 16, (uint32_t)cw << 16, (uint32_t)ch << 16, 0,
			                     DISPMAN_ALPHA_PREMULT, 255, 0 };

			if (!(layer->element = disp_call(DISPMAN_ELEMENT_ADD, add, sizeof(add))))
				goto failed;
		} else if (layer->x != x || layer->y != y || layer->z != z) {
			if (!layers_start(&update))
				goto failed;
			uint32_t change[15] = { update, layer->element,
			                        DISPMAN_CHANGE_DEST | DISPMAN_CHANGE_SRC | DISPMAN_CHANGE_LAYER, (uint32_t)z, 255, 0, 0,
			                        (uint32_t)(x + left - screen_geometry->x), (uint32_t)(y + top - screen_geometry->y),
			                        (uint32_t)cw, (uint32_t)ch, (uint32_t)left << 16, (uint32_t)top << 16,
			                        (uint32_t)cw << 16, (uint32_t)ch << 16 };

			if (!disp_send(DISPMAN_ELEMENT_CHANGE_ATTRIBUTES | DISPMAN_NO_REPLY, change, sizeof(change)))
				goto failed;
		}
		layer->x = x;
		layer->y = y;
		layer->z = z;
	}

	/* a changed picture alone is shown by an update too, which also paces the clients to the display */
	if ((update || layers.ndead || drawn) && layers_start(&update)) {
		layers_bury_dead(update);
		disp_submit(update);
		layers_free_dead();
		layers_count(began);
	}
	layers.showing = true;
	return true;

failed:
	fprintf(stderr, "ARGON-LAYERS failed (errno %d), composing on the GPU for a while\n", errno);
	layers.retry = now;
	layers.retry.tv_sec += 10;
	if (update)
		disp_submit(update);
back:
	/* the screen's own buffers hold an old picture: draw all of it before the layers come off */
	pixman_region32_union_rect(&compositor.damage, &compositor.damage, screen->base.geometry.x,
	                           screen->base.geometry.y, screen->base.geometry.width, screen->base.geometry.height);
	layers_hide();
	return false;
}
