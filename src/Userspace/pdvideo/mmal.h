/*
 * mmal.h - the little of the VideoCore's MMAL protocol pdvideo needs, over /dev/pdvchiq
 * Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MIT
 *
 * Message layouts after the Raspberry Pi userland headers (interface/mmal, Copyright (c) 2012 Broadcom Europe Ltd,
 * BSD-3-Clause), as in the FFmpeg decoder h264_pdvc.
 */
#ifndef PDVIDEO_MMAL_H
#define PDVIDEO_MMAL_H

#include <stdint.h>

/* buffers per port */
#define MMAL_MAX_BUFFERS 8

/*
 * The pipeline: ril.video_decode gives opaque pictures (a handle each), ril.isp turns one into BGRX at any size,
 * straight into memory the caller names.
 *
 * A picture is one of the decoder's output buffers. It stays the caller's from mmal_next_picture() until
 * mmal_release(); the decoder gets it back only then.
 */
struct mmal;

struct mmal_picture {
	int index;
	int64_t pts;	/* microseconds */
};

/* opens the firmware's service and sets the decoder up for H.264 (annex B) of this size */
struct mmal *mmal_open(int width, int height);
void mmal_close(struct mmal *m);

/* takes as much of one access unit as there are input buffers for. Returns bytes taken, or -1 */
int mmal_feed(struct mmal *m, const uint8_t *data, int size, int64_t pts);
/* true if mmal_feed would take something */
int mmal_can_feed(struct mmal *m);
/* the stream is over: the pictures still inside the decoder come out */
int mmal_end(struct mmal *m);

/* handles messages, waiting up to timeout_ms for the first. -1 once the decoder has failed */
int mmal_poll(struct mmal *m, int timeout_ms);
/* the next decoded picture, 1 if there was one */
int mmal_next_picture(struct mmal *m, struct mmal_picture *p);
/* true once every picture up to the end of the stream has been taken */
int mmal_drained(struct mmal *m);
void mmal_release(struct mmal *m, int index);

/*
 * Converts a picture to width x height BGRX. width must be a multiple of 32. dst takes width * 4 bytes a row and
 * ((height + 15) & ~15) rows. Blocks until the pixels are there. 0, or -1 once the pipeline has failed
 */
int mmal_convert(struct mmal *m, int index, void *dst, int width, int height);

#endif
