/*
 * audio.c - pdvideo's sound
 * Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
 *
 * A thread of its own reads the file a second time, for the audio track only, decodes it and keeps an AudioQueue
 * filled. The picture leads: the player says where it is each time its clock starts, and says stop when it pauses
 * or seeks. A film without sound, or a machine without an audio device, plays silently.
 */

#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include <AudioToolbox/AudioToolbox.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>

#include "audio.h"

#define BUFFERS		4
#define FRAMES		4096
#define BYTES_PER_FRAME	4	/* s16 stereo */
/* what lies between a sample queued and a sample heard: it starts that much further into the film */
#define LATENCY_US	100000

static struct {
	pthread_t thread;
	bool running;
	pthread_mutex_t lock;
	pthread_cond_t changed;
	/* from the player */
	unsigned generation;
	bool playing, quit;
	int64_t position;
	/* from the queue: buffers it has played */
	AudioQueueBufferRef idle[BUFFERS];
	int idle_count;

	/* the thread's own */
	AVFormatContext *format;
	AVCodecContext *codec;
	SwrContext *swr;
	AVPacket *packet;
	AVFrame *frame;
	int stream, rate;
	int64_t start, skip_until;
	AudioQueueRef queue;
	/* converted and not yet queued */
	int16_t pcm[16384 * 2];
	int pcm_frames, pcm_at;
	bool ended;
} a = { .lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER };

static void played(void *data, AudioQueueRef queue, AudioQueueBufferRef buffer)
{
	(void)data;
	pthread_mutex_lock(&a.lock);
	if (queue == a.queue && a.idle_count < BUFFERS) {
		a.idle[a.idle_count++] = buffer;
		pthread_cond_signal(&a.changed);
	}
	pthread_mutex_unlock(&a.lock);
}

/* the next decoded frame converted into a.pcm, false at the end of the track */
static bool decode(void)
{
	for (;;) {
		int ret = avcodec_receive_frame(a.codec, a.frame);

		if (ret == 0) {
			uint8_t *out = (uint8_t *)a.pcm;
			int64_t at = AV_NOPTS_VALUE;
			int n;

			if (a.frame->pts != AV_NOPTS_VALUE)
				at = av_rescale_q(a.frame->pts, a.format->streams[a.stream]->time_base,
				                  AV_TIME_BASE_Q) - a.start;
			/* a seek lands before the place asked for */
			if (at != AV_NOPTS_VALUE && at + av_rescale(a.frame->nb_samples, 1000000, a.rate) <= a.skip_until)
				continue;
			n = swr_convert(a.swr, &out, (int)(sizeof(a.pcm) / BYTES_PER_FRAME),
			                (const uint8_t **)a.frame->extended_data, a.frame->nb_samples);
			if (n <= 0)
				continue;
			a.pcm_frames = n;
			a.pcm_at = 0;
			return true;
		}
		if (ret != AVERROR(EAGAIN))
			return false;
		ret = av_read_frame(a.format, a.packet);
		if (ret < 0) {
			avcodec_send_packet(a.codec, NULL);
			continue;
		}
		if (a.packet->stream_index == a.stream)
			avcodec_send_packet(a.codec, a.packet);
		av_packet_unref(a.packet);
	}
}

static bool fill(AudioQueueBufferRef buffer)
{
	uint8_t *out = buffer->mAudioData;
	int frames = 0;

	while (frames < FRAMES) {
		int n;

		if (a.pcm_at == a.pcm_frames) {
			if (a.ended || !decode()) {
				a.ended = true;
				break;
			}
		}
		n = a.pcm_frames - a.pcm_at;
		if (n > FRAMES - frames)
			n = FRAMES - frames;
		memcpy(out + (size_t)frames * BYTES_PER_FRAME, a.pcm + a.pcm_at * 2, (size_t)n * BYTES_PER_FRAME);
		a.pcm_at += n;
		frames += n;
	}
	buffer->mAudioDataByteSize = (UInt32)frames * BYTES_PER_FRAME;
	return frames > 0;
}

static void stop_queue(void)
{
	AudioQueueRef queue;

	pthread_mutex_lock(&a.lock);
	queue = a.queue;
	a.queue = NULL;
	a.idle_count = 0;
	pthread_mutex_unlock(&a.lock);
	if (queue) {
		AudioQueueStop(queue, true);
		AudioQueueDispose(queue, true);
	}
}

static void start_queue(int64_t position)
{
	AudioStreamBasicDescription format = {
		.mSampleRate = a.rate,
		.mFormatID = kAudioFormatLinearPCM,
		.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
		.mBytesPerPacket = BYTES_PER_FRAME, .mFramesPerPacket = 1, .mBytesPerFrame = BYTES_PER_FRAME,
		.mChannelsPerFrame = 2, .mBitsPerChannel = 16,
	};
	AudioQueueRef queue;
	int64_t target = position + LATENCY_US;
	OSStatus error;

	if (av_seek_frame(a.format, -1, target + a.start, AVSEEK_FLAG_BACKWARD) < 0)
		return;
	avcodec_flush_buffers(a.codec);
	swr_close(a.swr);
	if (swr_init(a.swr) < 0)
		return;
	a.skip_until = target;
	a.pcm_frames = a.pcm_at = 0;
	a.ended = false;
	if ((error = AudioQueueNewOutput(&format, played, NULL, NULL, NULL, 0, &queue))) {
		fprintf(stderr, "pdvideo: no sound, the audio queue did not open: %d\n", (int)error);
		return;
	}
	pthread_mutex_lock(&a.lock);
	a.queue = queue;
	pthread_mutex_unlock(&a.lock);
	for (int i = 0; i < BUFFERS; i++) {
		AudioQueueBufferRef buffer;

		if (AudioQueueAllocateBuffer(queue, FRAMES * BYTES_PER_FRAME, &buffer) || !fill(buffer))
			break;
		AudioQueueEnqueueBuffer(queue, buffer, 0, NULL);
	}
	if ((error = AudioQueueStart(queue, NULL)))
		fprintf(stderr, "pdvideo: no sound, the audio queue did not start: %d\n", (int)error);
}

static void *run(void *arg)
{
	unsigned done = 0;

	(void)arg;
	pthread_mutex_lock(&a.lock);
	while (!a.quit) {
		if (a.generation != done) {
			bool playing = a.playing;
			int64_t position = a.position;

			done = a.generation;
			pthread_mutex_unlock(&a.lock);
			stop_queue();
			if (playing)
				start_queue(position);
			pthread_mutex_lock(&a.lock);
		} else if (a.idle_count) {
			AudioQueueBufferRef buffer = a.idle[--a.idle_count];

			pthread_mutex_unlock(&a.lock);
			if (fill(buffer))
				AudioQueueEnqueueBuffer(a.queue, buffer, 0, NULL);
			pthread_mutex_lock(&a.lock);
		} else {
			pthread_cond_wait(&a.changed, &a.lock);
		}
	}
	pthread_mutex_unlock(&a.lock);
	stop_queue();
	return NULL;
}

void audio_open(const char *path, int64_t start_us)
{
	AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
	const AVCodec *decoder = NULL;

	if (avformat_open_input(&a.format, path, NULL, NULL) < 0 || avformat_find_stream_info(a.format, NULL) < 0)
		return;
	a.stream = av_find_best_stream(a.format, AVMEDIA_TYPE_AUDIO, -1, -1, &decoder, 0);
	if (a.stream < 0 || !decoder)
		return;
	for (unsigned i = 0; i < a.format->nb_streams; i++)
		if ((int)i != a.stream)
			a.format->streams[i]->discard = AVDISCARD_ALL;
	a.codec = avcodec_alloc_context3(decoder);
	if (!a.codec || avcodec_parameters_to_context(a.codec, a.format->streams[a.stream]->codecpar) < 0 ||
	    avcodec_open2(a.codec, decoder, NULL) < 0) {
		fprintf(stderr, "pdvideo: no sound, the audio track cannot be decoded\n");
		return;
	}
	a.rate = a.codec->sample_rate;
	a.start = start_us;
	a.packet = av_packet_alloc();
	a.frame = av_frame_alloc();
	if (!a.packet || !a.frame || a.rate <= 0 ||
	    swr_alloc_set_opts2(&a.swr, &stereo, AV_SAMPLE_FMT_S16, a.rate, &a.codec->ch_layout, a.codec->sample_fmt,
	                        a.rate, 0, NULL) < 0 || swr_init(a.swr) < 0)
		return;
	a.running = pthread_create(&a.thread, NULL, run, NULL) == 0;
}

static void command(bool playing, bool quit, int64_t position)
{
	if (!a.running)
		return;
	pthread_mutex_lock(&a.lock);
	a.generation++;
	a.playing = playing;
	a.quit = quit;
	a.position = position;
	pthread_cond_signal(&a.changed);
	pthread_mutex_unlock(&a.lock);
}

void audio_play(int64_t position_us)
{
	command(true, false, position_us);
}

void audio_stop(void)
{
	command(false, false, 0);
}

void audio_close(void)
{
	command(false, true, 0);
	if (a.running)
		pthread_join(a.thread, NULL);
	a.running = false;
}
