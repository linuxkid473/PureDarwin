/*
 * mmal.c - H.264 decoding and colour conversion on the Raspberry Pi's VideoCore IV (PureDarwin, /dev/pdvchiq)
 * Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MIT
 *
 * A client of the firmware's "mmal" VCHIQ service, written against the message layouts of the Raspberry Pi userland
 * headers (interface/mmal, Copyright (c) 2012 Broadcom Europe Ltd, BSD-3-Clause). The firmware is a 32-bit program,
 * so every pointer in a message is a 32-bit field here.
 *
 * The decoder's output is opaque: a short handle per picture, which is passed on to "ril.isp". The only pixels the
 * ARM ever receives are the ISP's, already BGRX and already the size of the window.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "mmal.h"
#include "pd_vchiq.h"

#define FOURCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)
#define MAGIC           FOURCC('m', 'm', 'a', 'l')
#define ENC_H264        FOURCC('H', '2', '6', '4')
#define ENC_OPAQUE      FOURCC('O', 'P', 'Q', 'V')
#define ENC_BGRA        FOURCC('B', 'G', 'R', 'A')
#define EVENT_FORMAT    FOURCC('E', 'F', 'C', 'H')
#define EVENT_ERROR     FOURCC('E', 'R', 'R', 'O')

#define FLAG_EOS        (1u << 0)
#define FLAG_FRAME_END  (1u << 2)

#define TIME_UNKNOWN    INT64_MIN

#define ROUND_UP(x, a)     (((x) + (a) - 1) & ~((a) - 1))

enum {
	W_COMPONENT_CREATE = 4, W_COMPONENT_DESTROY, W_COMPONENT_ENABLE, W_COMPONENT_DISABLE, W_PORT_INFO_GET,
	W_PORT_INFO_SET, W_PORT_ACTION, W_BUFFER_FROM_HOST, W_BUFFER_TO_HOST, W_GET_STATS, W_PARAM_SET, W_PARAM_GET,
	W_EVENT_TO_HOST, W_BUFFER_FROM_HOST_ZEROLEN = 24,
};
enum { PORT_INPUT = 2, PORT_OUTPUT = 3 };
enum { ACTION_ENABLE = 1, ACTION_DISABLE = 2 };
/* client_component: how events name the component they come from */
enum { CLIENT_DECODER = 1, CLIENT_ISP = 2 };

typedef struct MsgHeader {
	uint32_t magic, msgid, control_service, waiter, status, dummy;
} MsgHeader;

typedef struct Port {
	uint32_t priv, name, type;
	uint16_t index, index_all;
	uint32_t is_enabled, format;
	uint32_t buffer_num_min, buffer_size_min, buffer_alignment_min, buffer_num_recommended, buffer_size_recommended;
	uint32_t buffer_num, buffer_size;
	uint32_t component, userdata, capabilities;
} Port;

typedef struct EsFormat {
	uint32_t type, encoding, encoding_variant, es, bitrate, flags, extradata_size, extradata;
} EsFormat;

typedef struct EsVideo {
	uint32_t width, height;
	int32_t crop_x, crop_y, crop_width, crop_height;
	int32_t frame_rate_num, frame_rate_den, par_num, par_den;
	uint32_t color_space;
} EsVideo;

typedef struct MsgCreate {
	MsgHeader h;
	uint32_t client_component;
	char name[128];
	uint32_t pid;
} MsgCreate;

typedef struct MsgCreateReply {
	MsgHeader h;
	uint32_t status, component, inputs, outputs, clocks;
} MsgCreateReply;

typedef struct MsgComponent {
	MsgHeader h;
	uint32_t component;
} MsgComponent;

typedef struct MsgReply {
	MsgHeader h;
	uint32_t status;
} MsgReply;

typedef struct MsgPortGet {
	MsgHeader h;
	uint32_t component, port_type, index;
} MsgPortGet;

typedef struct MsgPortSet {
	MsgHeader h;
	uint32_t component, port_type, index;
	Port port;
	EsFormat format;
	EsVideo es;
	uint8_t extradata[128];
} MsgPortSet;

typedef struct MsgPortInfo {
	MsgHeader h;
	uint32_t status, component, port_type, index;
	int32_t found;
	uint32_t handle;
	Port port;
	EsFormat format;
	EsVideo es;
	uint8_t extradata[128];
} MsgPortInfo;

typedef struct MsgPortAction {
	MsgHeader h;
	uint32_t component, handle, action;
	Port port;
} MsgPortAction;

typedef struct DriverBuffer {
	uint32_t magic, component, port, client_context;
} DriverBuffer;

typedef struct MsgBuffer {
	MsgHeader h;
	DriverBuffer drv, ref;
	/* MMAL_BUFFER_HEADER_T */
	uint32_t next, priv, cmd, data, alloc_size, length, offset, flags;
	int64_t pts, dts;
	uint32_t type, user_data;
	/* MMAL_BUFFER_HEADER_TYPE_SPECIFIC_T */
	uint32_t planes, plane_offset[4], pitch[4], video_flags;
	uint32_t is_zero_copy, has_reference, payload_in_message;
	uint8_t short_data[128];
} MsgBuffer;

typedef struct MsgEvent {
	MsgHeader h;
	uint32_t client_component, port_type, port_num, cmd, length;
	uint8_t data[256];
	uint32_t delayed_buffer;
} MsgEvent;

_Static_assert(sizeof(MsgHeader) == 24, "firmware layout");
_Static_assert(sizeof(Port) == 64, "firmware layout");
_Static_assert(sizeof(EsVideo) == 44, "firmware layout");
_Static_assert(sizeof(MsgCreate) == 160, "firmware layout");
_Static_assert(sizeof(MsgPortSet) == 304, "firmware layout");
_Static_assert(sizeof(MsgPortInfo) == 316, "firmware layout");
_Static_assert(sizeof(MsgPortAction) == 100, "firmware layout");
_Static_assert(sizeof(MsgBuffer) == 296, "firmware layout");

struct port {
	uint32_t component, handle;
	int type, enabled, num;
	uint32_t size;
	MsgPortInfo info;
};

/* an output buffer of the decoder that holds a picture, or is it */
struct held {
	struct mmal_picture picture;
	uint32_t length, flags, handle_size;
	int64_t dts;
	uint8_t handle[128];
};

struct mmal {
	int fd;
	uint32_t cookie, decoder, isp;
	struct port in, out, isp_in, isp_out;
	int in_free[MMAL_MAX_BUFFERS], n_in_free;
	struct held held[MMAL_MAX_BUFFERS];
	int ready[MMAL_MAX_BUFFERS], ready_head, ready_count;
	int format_changed, eos_sent, eos_seen, failed;
	/* the conversion in progress */
	void *dst;
	uint32_t dst_size;
	int out_done, in_done;
	int width, height;
	uint8_t *staging;
	size_t staging_size;
	uint8_t msg[512];
};

static void *staging(struct mmal *m, size_t size)
{
	if (size > m->staging_size) {
		free(m->staging);
		m->staging = malloc(size);
		m->staging_size = m->staging ? size : 0;
	}
	return m->staging;
}

static int fail(struct mmal *m, const char *what)
{
	if (!m->failed)
		fprintf(stderr, "pdvideo: VideoCore: %s\n", what);
	m->failed = 1;
	return -1;
}

static int vc_io(struct mmal *m, unsigned long cmd, void *buf, uint32_t *len, int timeout_ms)
{
	struct pdvchiq_io io = { .buf = (uint64_t)(uintptr_t)buf, .len = *len, .timeout_ms = timeout_ms };

	if (ioctl(m->fd, cmd, &io) < 0)
		return errno;
	*len = io.len;
	return 0;
}

static int bulk(struct mmal *m, unsigned long cmd, void *buf, uint32_t len)
{
	if (vc_io(m, cmd, buf, &len, 2000))
		return fail(m, cmd == PDVCHIQ_BULK_TX ? "bulk send failed" : "bulk receive failed");
	return 0;
}

static void fill_header(struct mmal *m, MsgHeader *h, uint32_t msgid)
{
	memset(h, 0, sizeof(*h));
	h->magic = MAGIC;
	h->msgid = msgid;
	h->waiter = ++m->cookie;
}

static int send_msg(struct mmal *m, const void *msg, uint32_t size)
{
	return vc_io(m, PDVCHIQ_SEND, (void *)msg, &size, 1000) ? fail(m, "send failed") : 0;
}

static void buffer_header(struct mmal *m, MsgBuffer *b, const struct port *port, int index)
{
	memset(b, 0, sizeof(*b));
	fill_header(m, &b->h, W_BUFFER_FROM_HOST);
	b->drv.magic = MAGIC;
	b->drv.component = port->component;
	b->drv.port = port->handle;
	b->drv.client_context = index + 1;
	b->data = index + 1;
	b->alloc_size = port->size;
	b->pts = b->dts = TIME_UNKNOWN;
}

static int empty_to_firmware(struct mmal *m, const struct port *port, int index)
{
	MsgBuffer b;

	buffer_header(m, &b, port, index);
	return send_msg(m, &b, sizeof(b));
}

static void handle_buffer(struct mmal *m, const MsgBuffer *b)
{
	int index = (int)b->drv.client_context - 1;

	if (index < 0 || index >= MMAL_MAX_BUFFERS) {
		fail(m, "a buffer that was not sent");
		return;
	}
	if (b->drv.component == m->isp) {
		if (b->drv.port == m->isp_in.handle) {
			m->in_done = 1;
			return;
		}
		if (!b->length || !m->dst)
			return; /* returned by a port being disabled */
		if (ROUND_UP(b->length, 4) > m->dst_size || b->payload_in_message) {
			fail(m, "the ISP's picture is not the size asked for");
			return;
		}
		if (bulk(m, PDVCHIQ_BULK_RX, m->dst, ROUND_UP(b->length, 4)) == 0)
			m->out_done = 1;
		return;
	}
	if (b->drv.port == m->in.handle) {
		if (m->n_in_free < MMAL_MAX_BUFFERS)
			m->in_free[m->n_in_free++] = index;
		return;
	}
	if (b->flags & FLAG_EOS)
		m->eos_seen = 1;
	/* returned by a port being disabled: it goes out again once the port is back */
	if (!m->out.enabled)
		return;
	if (b->length) {
		struct held *h = &m->held[index];

		if (!b->payload_in_message || b->payload_in_message > sizeof(h->handle) ||
		    m->ready_count == MMAL_MAX_BUFFERS) {
			fail(m, "a picture that is not an opaque handle");
			return;
		}
		h->picture.index = index;
		h->picture.pts = b->pts == TIME_UNKNOWN ? b->dts : b->pts;
		h->dts = b->dts;
		h->length = b->length;
		h->flags = b->flags & ~FLAG_EOS;
		h->handle_size = b->payload_in_message;
		memcpy(h->handle, b->short_data, b->payload_in_message);
		m->ready[(m->ready_head + m->ready_count++) % MMAL_MAX_BUFFERS] = index;
		return;
	}
	if (!(b->flags & FLAG_EOS))
		empty_to_firmware(m, &m->out, index);
}

/*
 * One message from the firmware, waiting up to timeout_ms. A reply (anything but a buffer or an event) whose cookie
 * is want is copied to reply and returns 1. Returns 0 for anything else that was handled, -1 for nothing there.
 */
static int pump(struct mmal *m, int timeout_ms, uint32_t want, void *reply, uint32_t reply_size)
{
	uint32_t len = sizeof(m->msg);
	MsgHeader h;
	int error = vc_io(m, PDVCHIQ_RECV, m->msg, &len, timeout_ms);

	if (error == ETIMEDOUT)
		return -1;
	if (error)
		return fail(m, "receive failed");
	memcpy(&h, m->msg, sizeof(h));
	if (len < sizeof(h) || h.magic != MAGIC)
		return fail(m, "a message that is not MMAL's");
	if (h.msgid == W_BUFFER_TO_HOST) {
		MsgBuffer b = { 0 };

		memcpy(&b, m->msg, len < sizeof(b) ? len : sizeof(b));
		handle_buffer(m, &b);
		return 0;
	}
	if (h.msgid == W_EVENT_TO_HOST) {
		MsgEvent e = { 0 };

		memcpy(&e, m->msg, len < sizeof(e) ? len : sizeof(e));
		if (e.length > sizeof(e.data)) {
			uint32_t n = ROUND_UP(e.length, 4);

			if (n > PDVCHIQ_MAX_BULK || !staging(m, n))
				return fail(m, "an event too big to take");
			if (bulk(m, PDVCHIQ_BULK_RX, m->staging, n))
				return -1;
		}
		if (e.cmd == EVENT_FORMAT && e.client_component == CLIENT_DECODER)
			m->format_changed = 1;
		else if (e.cmd == EVENT_ERROR)
			return fail(m, e.client_component == CLIENT_ISP ? "the ISP reports an error"
			                                                : "the decoder reports an error");
		return 0;
	}
	if (h.waiter != want || !reply)
		return 0;
	memset(reply, 0, reply_size);
	memcpy(reply, m->msg, len < reply_size ? len : reply_size);
	return 1;
}

/* a request and its reply */
static int call(struct mmal *m, void *msg, uint32_t size, void *reply, uint32_t reply_size, const char *what)
{
	uint32_t want = ((MsgHeader *)msg)->waiter;
	int ret;

	if (send_msg(m, msg, size))
		return -1;
	do {
		ret = pump(m, 2000, want, reply, reply_size);
	} while (ret == 0 && !m->failed);
	return ret == 1 && !m->failed ? 0 : fail(m, what);
}

static int component_create(struct mmal *m, const char *name, uint32_t client, uint32_t *component)
{
	MsgCreate create = { .client_component = client, .pid = getpid() };
	MsgCreateReply reply;

	fill_header(m, &create.h, W_COMPONENT_CREATE);
	strlcpy(create.name, name, sizeof(create.name));
	if (call(m, &create, sizeof(create), &reply, sizeof(reply), name))
		return -1;
	*component = reply.component;
	return reply.status ? fail(m, name) : 0;
}

static int component_enable(struct mmal *m, uint32_t component)
{
	MsgComponent enable = { .component = component };
	MsgReply reply;

	fill_header(m, &enable.h, W_COMPONENT_ENABLE);
	if (call(m, &enable, sizeof(enable), &reply, sizeof(reply), "no answer to component enable"))
		return -1;
	return reply.status ? fail(m, "a component does not enable") : 0;
}

static int port_get(struct mmal *m, struct port *p)
{
	MsgPortGet get = { .component = p->component, .port_type = p->type };

	fill_header(m, &get.h, W_PORT_INFO_GET);
	if (call(m, &get, sizeof(get), &p->info, sizeof(p->info), "no answer to port info get"))
		return -1;
	p->handle = p->info.handle;
	return p->info.status ? fail(m, "port info get refused") : 0;
}

static int port_set(struct mmal *m, struct port *p)
{
	MsgPortSet set = { .component = p->component, .port_type = p->type };
	MsgPortInfo reply;

	fill_header(m, &set.h, W_PORT_INFO_SET);
	set.port = p->info.port;
	set.format = p->info.format;
	set.es = p->info.es;
	set.format.extradata_size = 0;
	if (call(m, &set, sizeof(set), &reply, sizeof(reply), "no answer to port info set"))
		return -1;
	if (reply.status) {
		fprintf(stderr, "pdvideo: VideoCore: port format refused, MMAL status %u\n", reply.status);
		return fail(m, "port info set refused");
	}
	p->info.port = reply.port;
	p->info.format = reply.format;
	p->info.es = reply.es;
	return 0;
}

static int port_action(struct mmal *m, struct port *p, int action)
{
	MsgPortAction act = { .component = p->component, .handle = p->handle, .action = action };
	MsgReply reply;

	fill_header(m, &act.h, W_PORT_ACTION);
	act.port = p->info.port;
	if (action == ACTION_DISABLE)
		p->enabled = 0;
	if (call(m, &act, sizeof(act), &reply, sizeof(reply), "no answer to port action"))
		return -1;
	if (reply.status)
		return fail(m, "port action refused");
	if (action == ACTION_ENABLE)
		p->enabled = 1;
	return 0;
}

static void port_buffers(struct port *p, int at_least, uint32_t size_at_least)
{
	Port *port = &p->info.port;
	int num = port->buffer_num_recommended > (uint32_t)at_least ? (int)port->buffer_num_recommended : at_least;

	if (num < (int)port->buffer_num_min)
		num = port->buffer_num_min;
	p->num = num > MMAL_MAX_BUFFERS ? MMAL_MAX_BUFFERS : num;
	p->size = port->buffer_size_recommended > port->buffer_size_min ? port->buffer_size_recommended
	                                                                 : port->buffer_size_min;
	if (p->size < size_at_least)
		p->size = size_at_least;
	port->buffer_num = p->num;
	port->buffer_size = p->size;
}

/* (re)configures the decoder's output as opaque, hands it its buffers and gives the ISP the same format */
static int output_start(struct mmal *m)
{
	struct port *p = &m->out;

	if (p->enabled && port_action(m, p, ACTION_DISABLE))
		return -1;
	if (m->isp_in.enabled && port_action(m, &m->isp_in, ACTION_DISABLE))
		return -1;
	/* pictures of the old format are gone with the port */
	m->ready_head = m->ready_count = 0;
	m->format_changed = 0;
	if (port_get(m, p))
		return -1;
	p->info.format.encoding = ENC_OPAQUE;
	p->info.format.encoding_variant = 0;
	if (port_set(m, p) || port_get(m, p))
		return -1;
	/* one on the screen, one being converted, and room for the decoder to work ahead */
	port_buffers(p, 6, 0);
	if (port_set(m, p) || port_action(m, p, ACTION_ENABLE))
		return -1;

	if (port_get(m, &m->isp_in))
		return -1;
	m->isp_in.info.format = p->info.format;
	m->isp_in.info.es = p->info.es;
	m->isp_in.info.port.buffer_num = m->isp_in.num = p->num;
	m->isp_in.info.port.buffer_size = m->isp_in.size = p->size;
	if (port_set(m, &m->isp_in) || port_action(m, &m->isp_in, ACTION_ENABLE))
		return -1;

	for (int i = 0; i < p->num; i++)
		if (empty_to_firmware(m, p, i))
			return -1;
	return 0;
}

struct mmal *mmal_open(int width, int height)
{
	struct pdvchiq_open service = { PDVCHIQ_FOURCC('m', 'm', 'a', 'l'), 16, 10 };
	struct mmal *m = calloc(1, sizeof(*m));

	if (!m)
		return NULL;
	m->fd = open(PDVCHIQ_DEVICE, O_RDWR);
	if (m->fd < 0 || ioctl(m->fd, PDVCHIQ_OPEN, &service) < 0) {
		fprintf(stderr, "pdvideo: no VideoCore: %s: %s\n", PDVCHIQ_DEVICE, strerror(errno));
		goto bad;
	}
	fcntl(m->fd, F_SETFD, FD_CLOEXEC);
	if (component_create(m, "ril.video_decode", CLIENT_DECODER, &m->decoder) ||
	    component_create(m, "ril.isp", CLIENT_ISP, &m->isp))
		goto bad;
	m->in = (struct port){ .component = m->decoder, .type = PORT_INPUT };
	m->out = (struct port){ .component = m->decoder, .type = PORT_OUTPUT };
	m->isp_in = (struct port){ .component = m->isp, .type = PORT_INPUT };
	m->isp_out = (struct port){ .component = m->isp, .type = PORT_OUTPUT };

	if (port_get(m, &m->in))
		goto bad;
	m->in.info.format.encoding = ENC_H264;
	m->in.info.format.encoding_variant = 0; /* annex B, with start codes */
	m->in.info.es.width = ROUND_UP(width, 32);
	m->in.info.es.height = ROUND_UP(height, 16);
	m->in.info.es.crop_width = width;
	m->in.info.es.crop_height = height;
	port_buffers(&m->in, 4, 256 * 1024);
	if (port_set(m, &m->in) || component_enable(m, m->decoder) || component_enable(m, m->isp) ||
	    port_action(m, &m->in, ACTION_ENABLE))
		goto bad;
	for (int i = 0; i < m->in.num; i++)
		m->in_free[m->n_in_free++] = i;
	if (output_start(m))
		goto bad;
	return m;
bad:
	mmal_close(m);
	return NULL;
}

void mmal_close(struct mmal *m)
{
	if (!m)
		return;
	/* closing the service makes the firmware drop the components and everything they hold */
	if (m->fd >= 0)
		close(m->fd);
	free(m->staging);
	free(m);
}

int mmal_can_feed(struct mmal *m)
{
	return !m->eos_sent && m->n_in_free > 0;
}

int mmal_feed(struct mmal *m, const uint8_t *data, int size, int64_t pts)
{
	int taken = 0;

	while (taken < size && mmal_can_feed(m) && !m->failed) {
		int index = m->in_free[--m->n_in_free];
		uint32_t n = (uint32_t)(size - taken) < m->in.size ? (uint32_t)(size - taken) : m->in.size;
		uint32_t pad = ROUND_UP(n, 4);
		MsgBuffer b;

		buffer_header(m, &b, &m->in, index);
		b.length = n;
		b.flags = taken + (int)n == size ? FLAG_FRAME_END : 0;
		b.pts = pts;
		if (!staging(m, pad))
			return fail(m, "no memory");
		memset(m->staging + pad - 4, 0, 4);
		memcpy(m->staging, data + taken, n);
		if (send_msg(m, &b, sizeof(b)) || bulk(m, PDVCHIQ_BULK_TX, m->staging, pad))
			return -1;
		taken += n;
	}
	return m->failed ? -1 : taken;
}

int mmal_end(struct mmal *m)
{
	MsgBuffer b;

	if (!mmal_can_feed(m))
		return -1;
	buffer_header(m, &b, &m->in, m->in_free[--m->n_in_free]);
	/* an end of stream with no bytes still needs a transfer to travel with */
	b.h.msgid = W_BUFFER_FROM_HOST_ZEROLEN;
	b.flags = FLAG_EOS;
	m->eos_sent = 1;
	if (!staging(m, 8))
		return fail(m, "no memory");
	memset(m->staging, 0, 8);
	return send_msg(m, &b, sizeof(b)) || bulk(m, PDVCHIQ_BULK_TX, m->staging, 8) ? -1 : 0;
}

int mmal_poll(struct mmal *m, int timeout_ms)
{
	while (!m->failed && pump(m, timeout_ms, 0, NULL, 0) >= 0)
		timeout_ms = 0;
	if (!m->failed && m->format_changed)
		output_start(m);
	return m->failed ? -1 : 0;
}

int mmal_next_picture(struct mmal *m, struct mmal_picture *p)
{
	if (!m->ready_count)
		return 0;
	*p = m->held[m->ready[m->ready_head]].picture;
	m->ready_head = (m->ready_head + 1) % MMAL_MAX_BUFFERS;
	m->ready_count--;
	return 1;
}

int mmal_drained(struct mmal *m)
{
	return m->eos_seen && !m->ready_count;
}

void mmal_release(struct mmal *m, int index)
{
	if (!m->failed && !m->eos_seen && m->out.enabled)
		empty_to_firmware(m, &m->out, index);
}

static int isp_size(struct mmal *m, int width, int height)
{
	struct port *p = &m->isp_out;
	int rows = ROUND_UP(height, 16);

	if (width == m->width && height == m->height && p->enabled)
		return 0;
	if (p->enabled && port_action(m, p, ACTION_DISABLE))
		return -1;
	if (port_get(m, p))
		return -1;
	p->info.format.encoding = ENC_BGRA;
	p->info.format.encoding_variant = 0;
	p->info.es.width = width;
	p->info.es.height = rows;
	p->info.es.crop_x = p->info.es.crop_y = 0;
	p->info.es.crop_width = width;
	p->info.es.crop_height = height;
	port_buffers(p, 1, (uint32_t)width * rows * 4);
	p->num = p->info.port.buffer_num = p->info.port.buffer_num_min ? p->info.port.buffer_num_min : 1;
	if (port_set(m, p) || port_action(m, p, ACTION_ENABLE))
		return -1;
	m->width = width;
	m->height = height;
	return 0;
}

int mmal_convert(struct mmal *m, int index, void *dst, int width, int height)
{
	const struct held *h = &m->held[index];
	MsgBuffer b;

	if (m->failed || isp_size(m, width, height))
		return -1;
	m->dst = dst;
	m->dst_size = (uint32_t)width * ROUND_UP(height, 16) * 4;
	m->out_done = m->in_done = 0;
	if (empty_to_firmware(m, &m->isp_out, 0))
		return -1;
	buffer_header(m, &b, &m->isp_in, index);
	b.length = h->length;
	b.flags = h->flags;
	b.pts = h->picture.pts;
	b.dts = h->dts;
	b.payload_in_message = h->handle_size;
	memcpy(b.short_data, h->handle, h->handle_size);
	if (send_msg(m, &b, sizeof(b)))
		return -1;
	while (!(m->out_done && m->in_done) && !m->failed)
		if (pump(m, 2000, 0, NULL, 0) < 0)
			fail(m, "the ISP does not answer");
	m->dst = NULL;
	return m->failed ? -1 : 0;
}
