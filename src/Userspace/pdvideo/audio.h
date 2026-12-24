/*
 * audio.h - pdvideo's sound: the film's audio track, played through an AudioQueue
 * Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
 */
#ifndef PDVIDEO_AUDIO_H
#define PDVIDEO_AUDIO_H

#include <stdint.h>

/* start_us is the video stream's start time: every time below counts from it */
void audio_open(const char *path, int64_t start_us);
/* the picture at position_us is on the screen and the film runs from there */
void audio_play(int64_t position_us);
void audio_stop(void);
void audio_close(void);

#endif
