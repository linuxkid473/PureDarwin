/*
 * pdvcdec.c - H.264 decoding on the Raspberry Pi's VideoCore IV (PureDarwin, /dev/pdvchiq)
 * Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MIT
 *
 * The VideoCore firmware's decoder is the component "ril.video_decode" behind its "mmal" VCHIQ service. This is a
 * client of that service written against the message layouts of the Raspberry Pi userland headers
 * (interface/mmal, Copyright (c) 2012 Broadcom Europe Ltd, BSD-3-Clause). The firmware is a 32-bit program, so every
 * pointer in a message is a 32-bit field here.
 *
 * Decoder "h264_pdvc". There is no software fallback: it either decodes on the VideoCore or fails.
 *
 * With the option "overlay" the pictures never come to the ARM: the decoder's output is opaque (a short handle per
 * picture), each one is passed to the firmware's "ril.video_render", which shows it full screen on a hardware layer
 * over the framebuffer, at the picture's own time. The frames returned to the caller are then blank.
 *
 * "overlay_follow" names a file holding "x y width height visible", which the compositor keeps current for the
 * player's window: the layer is moved, shown and hidden to match.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <inttypes.h>

#include "libavutil/avstring.h"
#include "libavutil/opt.h"
#include "libavutil/time.h"
#include "libavutil/imgutils.h"
#include "libavutil/mem.h"
#include "avcodec.h"
#include "codec_internal.h"
#include "decode.h"
#include "pd_vchiq.h"

#define FOURCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)
#define MAGIC           FOURCC('m', 'm', 'a', 'l')
#define ENC_H264        FOURCC('H', '2', '6', '4')
#define ENC_I420        FOURCC('I', '4', '2', '0')
#define ENC_OPAQUE      FOURCC('O', 'P', 'Q', 'V')
#define EVENT_FORMAT    FOURCC('E', 'F', 'C', 'H')
#define EVENT_ERROR     FOURCC('E', 'R', 'R', 'O')

#define FLAG_EOS        (1u << 0)
#define FLAG_FRAME_END  (1u << 2)
#define FLAG_CORRUPTED  (1u << 9)

enum {
    W_GET_VERSION = 3, W_COMPONENT_CREATE, W_COMPONENT_DESTROY, W_COMPONENT_ENABLE, W_COMPONENT_DISABLE,
    W_PORT_INFO_GET, W_PORT_INFO_SET, W_PORT_ACTION, W_BUFFER_FROM_HOST, W_BUFFER_TO_HOST, W_GET_STATS,
    W_PARAM_SET, W_PARAM_GET, W_EVENT_TO_HOST, W_BUFFER_FROM_HOST_ZEROLEN = 24,
};
enum { PORT_INPUT = 2, PORT_OUTPUT = 3 };
enum { ACTION_ENABLE = 1, ACTION_DISABLE = 2 };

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

typedef struct MsgVersion {
    MsgHeader h;
    uint32_t flags, major, minor, minimum;
} MsgVersion;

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

/* MMAL_PARAMETER_DISPLAYREGION on the renderer's input port */
typedef struct DisplayRegion {
    uint32_t id, size, set, display_num, fullscreen, transform;
    int32_t x, y, width, height, src_x, src_y, src_width, src_height;
    uint32_t noaspect, mode, pixel_x, pixel_y;
    int32_t layer;
    uint32_t copyprotect, alpha;
} DisplayRegion;

typedef struct MsgParamSet {
    MsgHeader h;
    uint32_t component, handle;
    DisplayRegion region;
} MsgParamSet;

#define PARAM_DISPLAYREGION (2u << 16)
#define SET_FULLSCREEN  2u
#define SET_DEST_RECT   8u
#define SET_ALPHA       0x400u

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
_Static_assert(sizeof(DisplayRegion) == 84, "firmware layout");

#define MAX_BUFFERS 8

typedef struct PortState {
    uint32_t component, handle;
    int enabled, num;
    uint32_t size;
    MsgPortInfo info;
} PortState;

typedef struct Ready {
    AVFrame *frame;
    int buffer;
} Ready;

typedef struct PDVCContext {
    const AVClass *class;
    int overlay;
    char *follow;
    int region[5];
    PortState render;
    int64_t clock_start, pts_start;
    int fd;
    uint32_t component, cookie;
    PortState in, out;
    int in_free[MAX_BUFFERS], n_in_free;
    Ready ready[MAX_BUFFERS];
    int ready_head, ready_count;
    int format_changed, eos_sent, eos_seen, failed, given_up, started;
    AVPacket *pkt;
    uint8_t *staging;
    unsigned staging_size;
    uint8_t msg[512];
    uint64_t frames;
} PDVCContext;

static int vc_io(PDVCContext *s, unsigned long cmd, void *buf, uint32_t *len, int timeout_ms)
{
    struct pdvchiq_io io = { .buf = (uint64_t)(uintptr_t)buf, .len = *len, .timeout_ms = timeout_ms };

    if (ioctl(s->fd, cmd, &io) < 0)
        return AVERROR(errno);
    *len = io.len;
    return 0;
}

static int bulk(AVCodecContext *avctx, unsigned long cmd, void *buf, uint32_t len)
{
    PDVCContext *s = avctx->priv_data;
    int ret = vc_io(s, cmd, buf, &len, 2000);

    if (ret < 0) {
        av_log(avctx, AV_LOG_ERROR, "VideoCore bulk %s failed: %s\n", cmd == PDVCHIQ_BULK_TX ? "send" : "receive",
               av_err2str(ret));
        s->failed = 1;
    }
    return ret;
}

static void fill_header(PDVCContext *s, MsgHeader *h, uint32_t msgid)
{
    memset(h, 0, sizeof(*h));
    h->magic = MAGIC;
    h->msgid = msgid;
    h->waiter = ++s->cookie;
}

static int send_msg(AVCodecContext *avctx, const void *msg, uint32_t size)
{
    PDVCContext *s = avctx->priv_data;
    int ret = vc_io(s, PDVCHIQ_SEND, (void *)msg, &size, 1000);

    if (ret < 0)
        av_log(avctx, AV_LOG_ERROR, "VideoCore send failed: %s\n", av_err2str(ret));
    return ret;
}

/* one buffer to the firmware: an empty output buffer, or input with its bytes following in a bulk transfer */
static int submit(AVCodecContext *avctx, PortState *port, int index, const uint8_t *data, uint32_t length,
                  uint32_t flags, int64_t pts, int64_t dts)
{
    PDVCContext *s = avctx->priv_data;
    MsgBuffer m = { 0 };
    uint32_t send = length;
    int ret;

    fill_header(s, &m.h, W_BUFFER_FROM_HOST);
    m.drv.magic = MAGIC;
    m.drv.component = port->component;
    m.drv.port = port->handle;
    m.drv.client_context = index + 1;
    m.data = index + 1;
    m.alloc_size = port->size;
    m.length = length;
    m.flags = flags;
    m.pts = pts;
    m.dts = dts;
    /* an end of stream with no bytes still needs a transfer to travel with */
    if (port == &s->in && !length && (flags & FLAG_EOS)) {
        m.h.msgid = W_BUFFER_FROM_HOST_ZEROLEN;
        send = 8;
    }
    if ((ret = send_msg(avctx, &m, sizeof(m))) < 0 || !send)
        return ret;
    send = FFALIGN(send, 4);
    av_fast_malloc(&s->staging, &s->staging_size, send);
    if (!s->staging)
        return AVERROR(ENOMEM);
    memset(s->staging, 0, send);
    if (length)
        memcpy(s->staging, data, length);
    return bulk(avctx, PDVCHIQ_BULK_TX, s->staging, send);
}

/* puts the layer where the file says the window is. Sent without waiting: the answer is only a status */
static int follow(AVCodecContext *avctx)
{
    PDVCContext *s = avctx->priv_data;
    MsgParamSet m = { .component = s->render.component, .handle = s->render.handle };
    int r[5] = { 0 }, n = 0;
    FILE *f = fopen(s->follow, "r");

    if (f) {
        n = fscanf(f, "%d %d %d %d %d", &r[0], &r[1], &r[2], &r[3], &r[4]);
        fclose(f);
    }
    if (n != 5 || r[2] <= 0 || r[3] <= 0)
        memset(r, 0, sizeof(r));
    if (!memcmp(r, s->region, sizeof(r)))
        return 0;
    memcpy(s->region, r, sizeof(r));
    fill_header(s, &m.h, W_PARAM_SET);
    m.region.id = PARAM_DISPLAYREGION;
    m.region.size = sizeof(m.region);
    m.region.set = SET_ALPHA;
    if (r[4]) {
        m.region.set |= SET_FULLSCREEN | SET_DEST_RECT;
        m.region.x = r[0];
        m.region.y = r[1];
        m.region.width = r[2];
        m.region.height = r[3];
        m.region.alpha = 255;
    }
    return send_msg(avctx, &m, sizeof(m));
}

/* shows one opaque picture at its time. The renderer's buffer has the same index as the decoder's, which gets its
 * buffer back only when the renderer has let go of it */
static int show(AVCodecContext *avctx, const MsgBuffer *picture, int index)
{
    PDVCContext *s = avctx->priv_data;
    MsgBuffer m = { 0 };

    if (!picture->payload_in_message || picture->payload_in_message > sizeof(m.short_data)) {
        s->failed = 1;
        av_log(avctx, AV_LOG_ERROR, "VideoCore: a picture of %u bytes is not an opaque handle\n", picture->length);
        return AVERROR_INVALIDDATA;
    }
    if (picture->pts != AV_NOPTS_VALUE && avctx->pkt_timebase.num > 0) {
        int64_t now = av_gettime_relative(), due;

        if (s->pts_start == AV_NOPTS_VALUE) {
            s->pts_start = picture->pts;
            s->clock_start = now;
        }
        due = s->clock_start + av_rescale_q(picture->pts - s->pts_start, avctx->pkt_timebase, AV_TIME_BASE_Q);
        if (due - now > 0 && due - now < 1000000)
            av_usleep(due - now);
        else if (now - due > 200000 || due - now >= 1000000) { /* stalled or jumped: the clock starts again here */
            s->pts_start = picture->pts;
            s->clock_start = now;
        }
    }
    if (s->follow && follow(avctx) < 0)
        return AVERROR_EXTERNAL;
    fill_header(s, &m.h, W_BUFFER_FROM_HOST);
    m.drv.magic = MAGIC;
    m.drv.component = s->render.component;
    m.drv.port = s->render.handle;
    m.drv.client_context = index + 1;
    m.data = index + 1;
    m.alloc_size = s->render.size;
    m.length = picture->length;
    m.flags = picture->flags & ~FLAG_EOS;
    m.pts = picture->pts;
    m.dts = picture->dts;
    m.payload_in_message = picture->payload_in_message;
    memcpy(m.short_data, picture->short_data, picture->payload_in_message);
    return send_msg(avctx, &m, sizeof(m));
}

/* the decoded picture in the staging buffer: planar 4:2:0, padded to the port's width and height */
static int queue_frame(AVCodecContext *avctx, const MsgBuffer *m, int index)
{
    PDVCContext *s = avctx->priv_data;
    const EsVideo *es = &s->out.info.es;
    int stride = es->width, rows = es->height;
    int w = es->crop_width > 0 ? es->crop_width : es->width;
    int h = es->crop_height > 0 ? es->crop_height : es->height;
    const uint8_t *src[3];
    AVFrame *frame;
    int ret;

    if (w <= 0 || h <= 0 || w > stride || h > rows || (!s->overlay && (size_t)stride * rows * 3 / 2 > m->length))
        return AVERROR_INVALIDDATA;
    /* overlaying, the renderer frees buffers whether or not the caller has taken its blank frames: one too many is
     * simply not returned, the picture has been shown */
    if (s->ready_count >= MAX_BUFFERS)
        return s->overlay ? 0 : AVERROR_INVALIDDATA;
    if ((avctx->width != w || avctx->height != h) && (ret = ff_set_dimensions(avctx, w, h)) < 0)
        return ret;
    avctx->pix_fmt = AV_PIX_FMT_YUV420P;
    if (!(frame = av_frame_alloc()))
        return AVERROR(ENOMEM);
    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0) {
        av_frame_free(&frame);
        return ret;
    }
    if (s->overlay)
        goto queued;
    src[0] = s->staging;
    src[1] = src[0] + (size_t)stride * rows;
    src[2] = src[1] + (size_t)(stride / 2) * (rows / 2);
    for (int p = 0; p < 3; p++) {
        int shift = p ? 1 : 0;

        av_image_copy_plane(frame->data[p], frame->linesize[p], src[p], stride >> shift,
                            AV_CEIL_RSHIFT(w, shift), AV_CEIL_RSHIFT(h, shift));
    }
queued:
    frame->pts = m->pts;
    frame->pkt_dts = m->dts;
    if (m->flags & FLAG_CORRUPTED)
        frame->flags |= AV_FRAME_FLAG_CORRUPT;
    s->ready[(s->ready_head + s->ready_count++) % MAX_BUFFERS] = (Ready){ frame, index };
    s->frames++;
    return 0;
}

static int output_submit(AVCodecContext *avctx, int index)
{
    PDVCContext *s = avctx->priv_data;

    return submit(avctx, &s->out, index, NULL, 0, 0, AV_NOPTS_VALUE, AV_NOPTS_VALUE);
}

static int handle_buffer(AVCodecContext *avctx, const MsgBuffer *m)
{
    PDVCContext *s = avctx->priv_data;
    int index = (int)m->drv.client_context - 1;
    int output = m->drv.port == s->out.handle;
    int ret;

    if (index < 0 || index >= MAX_BUFFERS)
        return AVERROR_INVALIDDATA;
    /* the renderer is done with a picture (no bytes come back): the decoder may fill that buffer again */
    if (s->overlay && m->drv.component == s->render.component)
        return s->out.enabled && !s->eos_seen ? output_submit(avctx, index) : 0;
    if (!m->is_zero_copy && (m->length || (m->flags & FLAG_EOS))) {
        uint32_t len = FFALIGN(m->length, 4);

        if (!len)
            len = 8;
        if (len > PDVCHIQ_MAX_BULK)
            return AVERROR_INVALIDDATA;
        av_fast_malloc(&s->staging, &s->staging_size, len);
        if (!s->staging)
            return AVERROR(ENOMEM);
        if (!m->payload_in_message) {
            if ((ret = bulk(avctx, PDVCHIQ_BULK_RX, s->staging, len)) < 0)
                return ret;
        } else if (m->payload_in_message <= sizeof(m->short_data)) {
            memcpy(s->staging, m->short_data, m->payload_in_message);
        }
    }
    if (!output) {
        if (s->n_in_free < MAX_BUFFERS)
            s->in_free[s->n_in_free++] = index;
        return 0;
    }
    if (m->flags & FLAG_EOS)
        s->eos_seen = 1;
    /* returned by a port being disabled: it goes out again once the port is back */
    if (!s->out.enabled)
        return 0;
    if (m->length) {
        if (s->overlay && (ret = show(avctx, m, index)) < 0)
            return ret;
        if ((ret = queue_frame(avctx, m, index)) < 0) {
            av_log(avctx, AV_LOG_ERROR, "unusable picture of %u bytes, %ux%u\n", m->length, s->out.info.es.width,
                   s->out.info.es.height);
            return ret;
        }
        return 0; /* the buffer goes back when its frame is taken, or shown */
    }
    return m->flags & FLAG_EOS ? 0 : output_submit(avctx, index);
}

/*
 * One message from the firmware, waiting up to timeout_ms. A reply (anything but a buffer or an event) whose cookie
 * is want is copied to reply and returns 1. Returns 0 for anything else that was handled.
 */
static int pump(AVCodecContext *avctx, int timeout_ms, uint32_t want, void *reply, uint32_t reply_size)
{
    PDVCContext *s = avctx->priv_data;
    uint32_t len = sizeof(s->msg);
    MsgHeader h;
    int ret = vc_io(s, PDVCHIQ_RECV, s->msg, &len, timeout_ms);

    if (ret < 0)
        return ret;
    if (len < sizeof(h))
        return AVERROR_INVALIDDATA;
    memcpy(&h, s->msg, sizeof(h));
    if (h.magic != MAGIC)
        return AVERROR_INVALIDDATA;
    if (h.msgid == W_BUFFER_TO_HOST) {
        MsgBuffer m = { 0 };

        memcpy(&m, s->msg, FFMIN(len, sizeof(m)));
        return handle_buffer(avctx, &m);
    }
    if (h.msgid == W_EVENT_TO_HOST) {
        MsgEvent e = { 0 };

        memcpy(&e, s->msg, FFMIN(len, sizeof(e)));
        if (e.length > sizeof(e.data)) {
            uint32_t n = FFALIGN(e.length, 4);

            av_fast_malloc(&s->staging, &s->staging_size, n);
            if (!s->staging || n > PDVCHIQ_MAX_BULK)
                return AVERROR(ENOMEM);
            if ((ret = bulk(avctx, PDVCHIQ_BULK_RX, s->staging, n)) < 0)
                return ret;
        }
        if (e.cmd == EVENT_FORMAT) {
            s->format_changed = 1;
        } else if (e.cmd == EVENT_ERROR) {
            av_log(avctx, AV_LOG_ERROR, "the VideoCore decoder reports an error\n");
            s->failed = 1;
        }
        return 0;
    }
    if (h.waiter != want || !reply)
        return 0;
    memset(reply, 0, reply_size);
    memcpy(reply, s->msg, FFMIN(len, reply_size));
    return 1;
}

/* a request and its reply. status is the reply's own status word */
static int call(AVCodecContext *avctx, void *msg, uint32_t size, void *reply, uint32_t reply_size, const char *what)
{
    PDVCContext *s = avctx->priv_data;
    MsgHeader *h = msg;
    uint32_t want = h->waiter;
    int ret = send_msg(avctx, msg, size);

    if (ret < 0)
        return ret;
    do {
        ret = pump(avctx, 2000, want, reply, reply_size);
    } while (ret == 0 && !s->failed);
    if (ret != 1) {
        av_log(avctx, AV_LOG_ERROR, "VideoCore: no answer to %s: %s\n", what,
               ret < 0 ? av_err2str(ret) : "decoder error");
        return ret < 0 ? ret : AVERROR_EXTERNAL;
    }
    return 0;
}

static int status_of(AVCodecContext *avctx, uint32_t status, const char *what)
{
    if (!status)
        return 0;
    av_log(avctx, AV_LOG_ERROR, "VideoCore: %s failed with MMAL status %u\n", what, status);
    return AVERROR_EXTERNAL;
}

static int port_get(AVCodecContext *avctx, PortState *p, int type)
{
    PDVCContext *s = avctx->priv_data;
    MsgPortGet m = { .component = p->component, .port_type = type };
    int ret;

    fill_header(s, &m.h, W_PORT_INFO_GET);
    if ((ret = call(avctx, &m, sizeof(m), &p->info, sizeof(p->info), "port info get")) < 0)
        return ret;
    p->handle = p->info.handle;
    return status_of(avctx, p->info.status, "port info get");
}

static int port_set(AVCodecContext *avctx, PortState *p, int type)
{
    PDVCContext *s = avctx->priv_data;
    MsgPortSet m = { .component = p->component, .port_type = type };
    MsgPortInfo reply;
    int ret;

    fill_header(s, &m.h, W_PORT_INFO_SET);
    m.port = p->info.port;
    m.format = p->info.format;
    m.es = p->info.es;
    m.format.extradata_size = 0;
    if ((ret = call(avctx, &m, sizeof(m), &reply, sizeof(reply), "port info set")) < 0 ||
        (ret = status_of(avctx, reply.status, "port info set")) < 0)
        return ret;
    p->info.port = reply.port;
    p->info.format = reply.format;
    p->info.es = reply.es;
    return 0;
}

static int port_action(AVCodecContext *avctx, PortState *p, int action)
{
    PDVCContext *s = avctx->priv_data;
    MsgPortAction m = { .component = p->component, .handle = p->handle, .action = action };
    MsgReply reply;
    int ret;

    fill_header(s, &m.h, W_PORT_ACTION);
    m.port = p->info.port;
    if (action == ACTION_DISABLE)
        p->enabled = 0;
    if ((ret = call(avctx, &m, sizeof(m), &reply, sizeof(reply), "port action")) < 0 ||
        (ret = status_of(avctx, reply.status, "port action")) < 0)
        return ret;
    if (action == ACTION_ENABLE)
        p->enabled = 1;
    return 0;
}

static void port_buffers(PortState *p, int at_least, uint32_t size_at_least)
{
    Port *port = &p->info.port;

    p->num = av_clip(FFMAX(port->buffer_num_recommended, at_least), 1, MAX_BUFFERS);
    p->num = FFMAX(p->num, (int)FFMIN(port->buffer_num_min, MAX_BUFFERS));
    p->size = FFMAX3(port->buffer_size_recommended, port->buffer_size_min, size_at_least);
    port->buffer_num = p->num;
    port->buffer_size = p->size;
}

/* (re)configures the output port as I420 and hands it its buffers */
static int output_start(AVCodecContext *avctx)
{
    PDVCContext *s = avctx->priv_data;
    PortState *p = &s->out;
    int ret;

    if (p->enabled && (ret = port_action(avctx, p, ACTION_DISABLE)) < 0)
        return ret;
    if (s->render.enabled && (ret = port_action(avctx, &s->render, ACTION_DISABLE)) < 0)
        return ret;
    if ((ret = port_get(avctx, p, PORT_OUTPUT)) < 0)
        return ret;
    p->info.format.encoding = s->overlay ? ENC_OPAQUE : ENC_I420;
    p->info.format.encoding_variant = 0;
    if ((ret = port_set(avctx, p, PORT_OUTPUT)) < 0 || (ret = port_get(avctx, p, PORT_OUTPUT)) < 0)
        return ret;
    port_buffers(p, 3, 0);
    if ((ret = port_set(avctx, p, PORT_OUTPUT)) < 0 || (ret = port_action(avctx, p, ACTION_ENABLE)) < 0)
        return ret;
    if (s->overlay) {
        if ((ret = port_get(avctx, &s->render, PORT_INPUT)) < 0)
            return ret;
        s->render.info.format = p->info.format;
        s->render.info.es = p->info.es;
        s->render.info.port.buffer_num = s->render.num = p->num;
        s->render.info.port.buffer_size = s->render.size = p->size;
        if ((ret = port_set(avctx, &s->render, PORT_INPUT)) < 0 ||
            (ret = port_action(avctx, &s->render, ACTION_ENABLE)) < 0)
            return ret;
    }
    for (int i = 0; i < p->num; i++) {
        int held = 0;

        for (int j = 0; j < s->ready_count; j++)
            held |= !s->overlay && s->ready[(s->ready_head + j) % MAX_BUFFERS].buffer == i;
        if (!held && (ret = output_submit(avctx, i)) < 0)
            return ret;
    }
    if (s->format_changed)
        av_log(avctx, AV_LOG_INFO, "VideoCore hardware decoder: %dx%d (%ux%u decoded)\n", p->info.es.crop_width,
               p->info.es.crop_height, p->info.es.width, p->info.es.height);
    s->format_changed = 0;
    return 0;
}

static void component_stop(AVCodecContext *avctx)
{
    PDVCContext *s = avctx->priv_data;

    while (s->ready_count) {
        av_frame_free(&s->ready[s->ready_head].frame);
        s->ready_head = (s->ready_head + 1) % MAX_BUFFERS;
        s->ready_count--;
    }
    /* closing the service makes the firmware drop the component and everything it holds */
    if (s->fd >= 0)
        close(s->fd);
    s->fd = -1;
    s->started = 0;
}

/* creates a component by name, leaving its handle in *component */
static int component_create(AVCodecContext *avctx, const char *name, uint32_t client, uint32_t *component)
{
    PDVCContext *s = avctx->priv_data;
    MsgCreate create = { 0 };
    MsgCreateReply created;
    int ret;

    fill_header(s, &create.h, W_COMPONENT_CREATE);
    create.client_component = client;
    av_strlcpy(create.name, name, sizeof(create.name));
    create.pid = getpid();
    if ((ret = call(avctx, &create, sizeof(create), &created, sizeof(created), "component create")) < 0 ||
        (ret = status_of(avctx, created.status, name)) < 0)
        return ret;
    *component = created.component;
    return 0;
}

static int component_enable(AVCodecContext *avctx, uint32_t component, const char *name)
{
    PDVCContext *s = avctx->priv_data;
    MsgComponent enable = { 0 };
    MsgReply reply;
    int ret;

    fill_header(s, &enable.h, W_COMPONENT_ENABLE);
    enable.component = component;
    if ((ret = call(avctx, &enable, sizeof(enable), &reply, sizeof(reply), "component enable")) < 0)
        return ret;
    return status_of(avctx, reply.status, name);
}

static int component_start(AVCodecContext *avctx)
{
    PDVCContext *s = avctx->priv_data;
    struct pdvchiq_open open_service = { PDVCHIQ_FOURCC('m', 'm', 'a', 'l'), 16, 10 };
    int ret;

    s->fd = open(PDVCHIQ_DEVICE, O_RDWR);
    if (s->fd < 0) {
        ret = AVERROR(errno);
        av_log(avctx, AV_LOG_ERROR, "no VideoCore: %s: %s\n", PDVCHIQ_DEVICE, av_err2str(ret));
        return ret;
    }
    fcntl(s->fd, F_SETFD, FD_CLOEXEC);
    if (ioctl(s->fd, PDVCHIQ_OPEN, &open_service) < 0) {
        ret = AVERROR(errno);
        av_log(avctx, AV_LOG_ERROR, "the VideoCore's mmal service does not open: %s\n", av_err2str(ret));
        return ret;
    }
    s->n_in_free = s->ready_head = s->ready_count = 0;
    s->format_changed = s->eos_sent = s->eos_seen = s->failed = s->given_up = 0;
    s->in.enabled = s->out.enabled = s->render.enabled = 0;
    s->pts_start = AV_NOPTS_VALUE;
    memset(s->region, 0xff, sizeof(s->region)); /* nothing sent yet: the first look sets the layer */

    if ((ret = component_create(avctx, "ril.video_decode", 1, &s->component)) < 0)
        return ret;
    s->in.component = s->out.component = s->component;
    if (s->overlay && ((ret = component_create(avctx, "ril.video_render", 2, &s->render.component)) < 0 ||
                       (ret = component_enable(avctx, s->render.component, "enabling the video renderer")) < 0))
        return ret;

    if ((ret = port_get(avctx, &s->in, PORT_INPUT)) < 0)
        return ret;
    s->in.info.format.encoding = ENC_H264;
    s->in.info.format.encoding_variant = 0; /* annex B, with start codes */
    s->in.info.es.width = FFALIGN(avctx->coded_width ? avctx->coded_width : avctx->width, 32);
    s->in.info.es.height = FFALIGN(avctx->coded_height ? avctx->coded_height : avctx->height, 16);
    s->in.info.es.crop_width = avctx->width;
    s->in.info.es.crop_height = avctx->height;
    port_buffers(&s->in, 4, 256 * 1024);
    if ((ret = port_set(avctx, &s->in, PORT_INPUT)) < 0)
        return ret;

    if ((ret = component_enable(avctx, s->component, "enabling the video decoder")) < 0 ||
        (ret = port_action(avctx, &s->in, ACTION_ENABLE)) < 0)
        return ret;
    for (int i = 0; i < s->in.num; i++)
        s->in_free[s->n_in_free++] = i;
    s->started = 1;
    return output_start(avctx);
}

static av_cold int pdvc_init(AVCodecContext *avctx)
{
    PDVCContext *s = avctx->priv_data;
    int ret;

    s->fd = -1;
    if (avctx->width <= 0 || avctx->height <= 0 || avctx->width > 1920 || avctx->height > 1088) {
        av_log(avctx, AV_LOG_ERROR, "the VideoCore IV decodes up to 1920x1080, not %dx%d\n", avctx->width,
               avctx->height);
        return AVERROR(EINVAL);
    }
    avctx->pix_fmt = AV_PIX_FMT_YUV420P;
    if (!(s->pkt = av_packet_alloc()))
        return AVERROR(ENOMEM);
    if ((ret = component_start(avctx)) < 0)
        return ret;
    av_log(avctx, AV_LOG_INFO, "decoding on the VideoCore IV (ril.video_decode), %d input and %d output buffers\n",
           s->in.num, s->out.num);
    return 0;
}

/* sends the packet in s->pkt, in as many input buffers as it takes */
static int send_packet(AVCodecContext *avctx)
{
    PDVCContext *s = avctx->priv_data;
    const uint8_t *data = s->pkt->data;
    int left = s->pkt->size, ret = 0;

    while (left > 0 && ret >= 0) {
        uint32_t n = FFMIN((uint32_t)left, s->in.size);

        while (!s->n_in_free && !s->failed)
            if ((ret = pump(avctx, 2000, 0, NULL, 0)) < 0)
                return ret;
        if (s->failed)
            return AVERROR_EXTERNAL;
        ret = submit(avctx, &s->in, s->in_free[--s->n_in_free], data, n, n == (uint32_t)left ? FLAG_FRAME_END : 0,
                     s->pkt->pts, s->pkt->dts);
        data += n;
        left -= n;
    }
    return ret;
}

static int receive(AVCodecContext *avctx, AVFrame *frame)
{
    PDVCContext *s = avctx->priv_data;
    int ret;

    for (;;) {
        /* whatever has arrived. Overlaying, a blank frame is handed over as soon as there is one: the renderer
         * and the decoder can keep each other busy for as long as pictures are due */
        ret = 0;
        while (!(s->overlay && s->ready_count) && (ret = pump(avctx, 0, 0, NULL, 0)) >= 0)
            ;
        if (ret < 0 && ret != AVERROR(ETIMEDOUT))
            return ret;
        if (s->failed)
            return AVERROR_EXTERNAL;
        if (s->format_changed && (ret = output_start(avctx)) < 0)
            return ret;
        if (s->ready_count) {
            Ready r = s->ready[s->ready_head];

            s->ready_head = (s->ready_head + 1) % MAX_BUFFERS;
            s->ready_count--;
            av_frame_move_ref(frame, r.frame);
            av_frame_free(&r.frame);
            if (!s->overlay && !s->eos_seen && (ret = output_submit(avctx, r.buffer)) < 0)
                return ret;
            return 0;
        }
        if (s->eos_seen)
            return AVERROR_EOF;
        if (!s->eos_sent && s->n_in_free) {
            ret = ff_decode_get_packet(avctx, s->pkt);
            if (ret == AVERROR_EOF) {
                ret = submit(avctx, &s->in, s->in_free[--s->n_in_free], NULL, 0, FLAG_EOS, AV_NOPTS_VALUE,
                             AV_NOPTS_VALUE);
                s->eos_sent = 1;
            } else if (ret >= 0) {
                ret = send_packet(avctx);
                av_packet_unref(s->pkt);
            }
            if (ret < 0)
                return ret;
            continue;
        }
        /* every input buffer is with the firmware, or the stream is over: something has to come back */
        if ((ret = pump(avctx, 3000, 0, NULL, 0)) < 0) {
            if (ret == AVERROR(ETIMEDOUT))
                av_log(avctx, AV_LOG_ERROR, "the VideoCore decoder stopped answering after %"PRIu64" pictures\n",
                       s->frames);
            return ret == AVERROR(ETIMEDOUT) ? AVERROR_EXTERNAL : ret;
        }
    }
}

/* a failure is reported once and then ends the stream: a caller that carries on after errors would spin */
static int pdvc_receive_frame(AVCodecContext *avctx, AVFrame *frame)
{
    PDVCContext *s = avctx->priv_data;
    int ret;

    if (s->given_up)
        return AVERROR_EOF;
    ret = receive(avctx, frame);
    if (ret < 0 && ret != AVERROR_EOF && ret != AVERROR(EAGAIN))
        s->given_up = 1;
    return ret;
}

static void pdvc_flush(AVCodecContext *avctx)
{
    PDVCContext *s = avctx->priv_data;

    component_stop(avctx);
    av_packet_unref(s->pkt);
    if (component_start(avctx) < 0)
        s->failed = 1;
}

static av_cold int pdvc_close(AVCodecContext *avctx)
{
    PDVCContext *s = avctx->priv_data;

    if (s->frames)
        av_log(avctx, AV_LOG_INFO, "%"PRIu64" pictures decoded on the VideoCore IV\n", s->frames);
    component_stop(avctx);
    av_packet_free(&s->pkt);
    av_freep(&s->staging);
    return 0;
}

static const AVOption pdvc_options[] = {
    { "overlay", "show the pictures on the VideoCore's own layer, full screen", offsetof(PDVCContext, overlay),
      AV_OPT_TYPE_BOOL, { .i64 = 0 }, 0, 1, AV_OPT_FLAG_DECODING_PARAM | AV_OPT_FLAG_VIDEO_PARAM },
    { "overlay_follow", "file with the window the layer follows", offsetof(PDVCContext, follow),
      AV_OPT_TYPE_STRING, { .str = NULL }, 0, 0, AV_OPT_FLAG_DECODING_PARAM | AV_OPT_FLAG_VIDEO_PARAM },
    { NULL },
};

static const AVClass pdvc_class = {
    .class_name = "h264_pdvc",
    .item_name  = av_default_item_name,
    .option     = pdvc_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

const FFCodec ff_h264_pdvc_decoder = {
    .p.name         = "h264_pdvc",
    CODEC_LONG_NAME("H.264 on the VideoCore IV (PureDarwin)"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_H264,
    .priv_data_size = sizeof(PDVCContext),
    .p.priv_class   = &pdvc_class,
    .init           = pdvc_init,
    .close          = pdvc_close,
    .flush          = pdvc_flush,
    FF_CODEC_RECEIVE_FRAME_CB(pdvc_receive_frame),
    .bsfs           = "h264_mp4toannexb",
    .p.capabilities = AV_CODEC_CAP_DELAY | AV_CODEC_CAP_HARDWARE | AV_CODEC_CAP_AVOID_PROBING,
    .caps_internal  = FF_CODEC_CAP_INIT_CLEANUP,
    .p.wrapper_name = "pdvc",
};
