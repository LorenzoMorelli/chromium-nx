/*
 * video - H.264 decoded by the host, for a guest that would do it itself.
 *
 * A browser decodes video with a copy of FFmpeg it carries, on the processor;
 * the Switch has a decoder in hardware and an FFmpeg of its own that drives
 * it (the "nvtegra" device). The guest's decoder is taken over where it is
 * handed its packets (guest/video.c): they come here, are decoded by the
 * host's FFmpeg, in hardware where it can, and the pictures are copied back
 * into the buffers the guest's player gave for them.
 *
 * These are functions of the host for the guest (host_symbol()), called on
 * the host's side of things: nothing here calls back into the guest.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif
#include "gx.h"
#include "video.h"

#define MAX_DECODERS 8
#define MAX_WAITING 32

struct decoder {
	AVCodecContext *ctx;                   /* NULL when the slot is free */
	AVPacket *packet;
	AVFrame *waiting[MAX_WAITING];         /* decoded, not asked for yet */
	int head, count;
	AVFrame *current;                      /* the one last handed out */
	AVFrame *plain;                        /* it, out of the hardware's memory */
	uint8_t *plain_memory;                 /* what plain's planes are in */
	int plain_width, plain_height;
	int hardware, drained;
	long pictures, packets;
	int64_t last_pts;                      /* of the last picture handed out */
};

static struct decoder decoders[MAX_DECODERS];
/* Every call into the host's decoders holds it, from open to close: two
 * decoders of the Switch's hardware (nvtegra) used at once by two threads
 * broke inside FFmpeg (tests/videostress.c on the console: av_buffer_ref of a
 * buffer already gone within seconds; runs 94 and 103 died of it as a page's
 * previews opened decoders one after the other). With the software decoder
 * they do not. There is one decoder in the hardware anyway. */
static struct host_lock *lock;
static int said_open;   /* the first decoder said, see gx_video_open() */

static void video_lock(void)
{
	if (!__atomic_load_n(&lock, __ATOMIC_ACQUIRE)) {
		struct host_lock *made = host_lock_new(), *none = NULL;

		if (!__atomic_compare_exchange_n(&lock, &none, made, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
			(void)made;   /* another thread's won; this one is not used */
	}
	host_lock_acquire(lock);
}

static void video_unlock(void)
{
	host_lock_release(lock);
}

static void close_decoder(struct decoder *d);
/* Where the time goes, for video_report(): pictures handed to the guest, and
 * the time spent decoding them (waiting for the hardware included) and
 * copying them out. */
static uint64_t copied, sent, decode_ns, copy_ns, slowest_decode_ns, slowest_copy_ns;
/* And how much of that time the thread was running (host_thread_cpu_ns(host_thread_self())):
 * the rest it spent waiting for a core, or for the hardware. */
static uint64_t decode_cpu_ns, copy_cpu_ns, slowest_decode_cpu_ns, slowest_copy_cpu_ns;
static uint64_t last_packet_ns, last_copy_ns;
static volatile int inside;   /* a thread is in send or copy */
/* How far apart the pictures of the stream are meant to be shown, and when the
 * last one was handed out: see video_frame_interval(). */
static uint64_t frame_interval_ns, last_picture_ns;

static void complain(const char *what, int error)
{
	static int said;
	char text[96] = "";

	if (said < 12 && ++said) {
		av_strerror(error, text, sizeof(text));
		host_log("gx: video: %s: %s\n", what, text);
	}
}

void video_report(void)
{
	static uint64_t last, last_sent;
	uint64_t count = copied - last, packets = sent - last_sent;

	last_sent = sent;
	if (!count) {
		/* Packets came in and nothing came out: worth a line. */
		if (packets)
			host_log("gx: video: %lu packets in 10 s, no pictures\n", (unsigned long)packets);
		return;
	}
	last = copied;
	host_log("gx: video: %lu pictures; each %lu us to decode (%lu at most, the thread ran %lu of them), %lu us to copy (%lu at most, ran %lu); ran %lu%% of the decode time, %lu%% of the copy time\n",
		 (unsigned long)count, (unsigned long)(decode_ns / count / 1000),
		 (unsigned long)(slowest_decode_ns / 1000), (unsigned long)(slowest_decode_cpu_ns / 1000),
		 (unsigned long)(copy_ns / count / 1000), (unsigned long)(slowest_copy_ns / 1000),
		 (unsigned long)(slowest_copy_cpu_ns / 1000),
		 (unsigned long)(decode_ns ? decode_cpu_ns * 100 / decode_ns : 0),
		 (unsigned long)(copy_ns ? copy_cpu_ns * 100 / copy_ns : 0));
	decode_ns = copy_ns = slowest_decode_ns = slowest_copy_ns = 0;
	decode_cpu_ns = copy_cpu_ns = slowest_decode_cpu_ns = slowest_copy_cpu_ns = 0;
}

#ifdef __SWITCH__
static enum AVPixelFormat pick_format(AVCodecContext *ctx, const enum AVPixelFormat *formats)
{
	/* The hardware's own kind of picture if it is offered. */
	for (const enum AVPixelFormat *f = formats; *f != AV_PIX_FMT_NONE; f++)
		if (*f == AV_PIX_FMT_NVTEGRA)
			return *f;
	return formats[0];
}
#endif

static struct decoder *decoder_of(long handle)
{
	return handle >= 0 && handle < MAX_DECODERS && decoders[handle].ctx ? &decoders[handle] : NULL;
}

/* Whether there is anything to gain: a host that would decode on the
 * processor like the guest is better left alone, unless told to (for trying
 * all this where there is no hardware). */
long gx_video_available(void)
{
#ifdef __SWITCH__
	return 1;
#else
	return getenv("GX_VIDEO") != NULL;
#endif
}

long gx_video_open(const uint8_t *extradata, long size)
{
	const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
	struct decoder *d = NULL;
	long handle = -1;

	video_lock();
	for (int i = 0; i < MAX_DECODERS && !d; i++)
		if (!decoders[i].ctx) {
			d = &decoders[i];
			handle = i;
		}
	if (d && codec) {
		memset(d, 0, sizeof(*d));
		d->last_pts = AV_NOPTS_VALUE;
		d->ctx = avcodec_alloc_context3(codec);
	}
	if (!d || !d->ctx) {
		video_unlock();
		return -1;
	}
	if (size > 0) {
		d->ctx->extradata = av_mallocz(size + AV_INPUT_BUFFER_PADDING_SIZE);
		if (d->ctx->extradata) {
			memcpy(d->ctx->extradata, extradata, size);
			d->ctx->extradata_size = size;
		}
	}
	d->ctx->pkt_timebase = (AVRational){ 1, 1000000 };
#ifdef __SWITCH__
	{
		/* One device for all the decoders, made once and kept: a device
		 * each, two decoders open at once (a page's previews) wrote over
		 * the host's heap even taking turns (tests/videostress.c on the
		 * console, run 105). FFmpeg's way is decoders sharing one. */
		static AVBufferRef *device;

		if (!device && av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_NVTEGRA, NULL, NULL, 0) < 0)
			device = NULL;
		if (device && (d->ctx->hw_device_ctx = av_buffer_ref(device))) {
			d->ctx->get_format = pick_format;
			d->hardware = 1;
		} else {
			host_log("gx: video: the hardware decoder cannot be had: on the processor\n");
		}
	}
#endif
	d->packet = av_packet_alloc();
	d->plain = av_frame_alloc();
	if (!d->packet || !d->plain || avcodec_open2(d->ctx, codec, NULL) < 0) {
		host_log("gx: video: the host's H.264 decoder does not open\n");
		close_decoder(d);
		video_unlock();
		return -1;
	}
	video_unlock();
	/* Once, and for every decoder only with the diagnostics on: the
	 * previews of a page open one after the other. */
	if (gx_diag || !__atomic_exchange_n(&said_open, 1, __ATOMIC_RELAXED))
		host_log("gx: video: H.264 is decoded by the host%s (%ld bytes of extradata)\n",
			 d->hardware ? ", in hardware" : "", size);
	return handle;
}

/* Takes out of the decoder what it has ready, so that it takes more in. */
static void collect(struct decoder *d)
{
	while (d->count < MAX_WAITING) {
		AVFrame *frame = av_frame_alloc();

		if (!frame || avcodec_receive_frame(d->ctx, frame) < 0) {
			av_frame_free(&frame);
			return;
		}
		d->waiting[(d->head + d->count++) % MAX_WAITING] = frame;
	}
}

/* A packet as the guest's player has it, or nothing (size 0) when there are
 * no more and what is left inside is wanted. */
static long send_packet(long handle, const uint8_t *data, long size, int64_t pts)
{
	struct decoder *d = decoder_of(handle);
	uint64_t start = host_now_ns(), took, cpu_start = host_thread_cpu_ns(host_thread_self()), cpu;
	int ret;

	if (!d)
		return -1;
	last_packet_ns = start;
	inside = 1;
	if (size <= 0) {
		if (!d->drained) {
			d->drained = 1;
			avcodec_send_packet(d->ctx, NULL);
			collect(d);
		}
		inside = 0;
		return 0;
	}
	d->drained = 0;
	sent++;
	if (av_new_packet(d->packet, size) < 0) {
		inside = 0;
		return -1;
	}
	memcpy(d->packet->data, data, size);
	d->packet->pts = pts;
	d->packet->dts = AV_NOPTS_VALUE;
	ret = avcodec_send_packet(d->ctx, d->packet);
	if (ret == AVERROR(EAGAIN)) {
		collect(d);
		ret = avcodec_send_packet(d->ctx, d->packet);
	}
	av_packet_unref(d->packet);
	collect(d);
	took = host_now_ns() - start;
	cpu = host_thread_cpu_ns(host_thread_self()) - cpu_start;
	decode_ns += took;
	decode_cpu_ns += cpu;
	if (took > slowest_decode_ns) {
		slowest_decode_ns = took;
		slowest_decode_cpu_ns = cpu;
	}
	inside = 0;
	if (ret < 0)
		complain(ret == AVERROR(EAGAIN) ? "the decoder takes no more packets" : "a packet was refused", ret);
	return ret < 0 && ret != AVERROR(EAGAIN) ? -1 : 0;
}

static long receive_picture(long handle, struct gx_video_frame *out)
{
	struct decoder *d = decoder_of(handle);
	AVFrame *frame;

	if (!d)
		return -1;
	if (!d->count)
		return 0;
	av_frame_free(&d->current);
	frame = d->current = d->waiting[d->head];
	d->head = (d->head + 1) % MAX_WAITING;
	d->count--;
	out->width = frame->width;
	out->height = frame->height;
	out->pts = frame->pts != AV_NOPTS_VALUE ? frame->pts : frame->best_effort_timestamp;
#if LIBAVUTIL_VERSION_MAJOR >= 58
	out->key = !!(frame->flags & AV_FRAME_FLAG_KEY);
#else
	out->key = frame->key_frame;
#endif
	out->range = frame->color_range;
	out->primaries = frame->color_primaries;
	out->transfer = frame->color_trc;
	out->space = frame->colorspace;
	if (!d->pictures++ && gx_diag)
		host_log("gx: video: first picture, %dx%d (%s)\n", frame->width, frame->height,
			 av_get_pix_fmt_name(frame->format));
	/* Its distance to the one before, in the stream (in microseconds:
	 * pkt_timebase), if it is a likely one: from 120 down to 10 a second. */
	if (out->pts != AV_NOPTS_VALUE && d->last_pts != AV_NOPTS_VALUE &&
	    out->pts - d->last_pts >= 8000 && out->pts - d->last_pts <= 100000)
		frame_interval_ns = (uint64_t)(out->pts - d->last_pts) * 1000;
	d->last_pts = out->pts;
	last_picture_ns = host_now_ns();
	return 1;
}

long gx_video_receive(long handle, struct gx_video_frame *out)
{
	long ret;

	video_lock();
	ret = receive_picture(handle, out);
	video_unlock();
	return ret;
}

uint64_t video_frame_interval(uint64_t now)
{
	return last_picture_ns && now - last_picture_ns < 2000000000ULL ? frame_interval_ns : 0;
}

/* U and V, interleaved as the hardware gives them, into planes of their own:
 * one row of n pairs. */
static void split_uv(const uint8_t *uv, uint8_t *u, uint8_t *v, int n)
{
	int x = 0;

#ifdef __aarch64__
	for (; x + 16 <= n; x += 16) {
		uint8x16x2_t pair = vld2q_u8(uv + 2 * x);

		vst1q_u8(u + x, pair.val[0]);
		vst1q_u8(v + x, pair.val[1]);
	}
#endif
	for (; x < n; x++) {
		u[x] = uv[2 * x];
		v[x] = uv[2 * x + 1];
	}
}

static void free_plain_memory(void *opaque, uint8_t *data)
{
	(void)opaque;
	free(data);
}

/* Where a picture of the hardware is taken out to: rows and planes on 256
 * bytes, which is what has the console's image engine (VIC) do it. Anywhere
 * else the processor reads the decoder's memory itself, which it does slowly.
 * Made once for a size, and kept. */
static int prepare_plain(struct decoder *d, const AVFrame *frame)
{
	const AVHWFramesContext *frames = (const AVHWFramesContext *)frame->hw_frames_ctx->data;
	int pitch = (frame->width + 255) & ~255, rows = (frame->height + 31) & ~31;
	size_t luma = (size_t)pitch * rows, size = luma + (size_t)pitch * rows / 2;
	AVBufferRef *buffer;
	uint8_t *memory;

	if (d->plain_memory && d->plain_width == frame->width && d->plain_height == frame->height &&
	    d->plain->format == frames->sw_format)
		return 0;
	av_frame_unref(d->plain);
	d->plain_memory = NULL;
	if (frames->sw_format != AV_PIX_FMT_NV12)
		return -1;
	memory = aligned_alloc(256, (size + 255) & ~(size_t)255);
	buffer = memory ? av_buffer_create(memory, size, free_plain_memory, NULL, 0) : NULL;
	if (!buffer) {
		free(memory);
		return -1;
	}
	d->plain->buf[0] = buffer;
	d->plain->format = frames->sw_format;
	d->plain->width = frame->width;
	d->plain->height = frame->height;
	d->plain->data[0] = memory;
	d->plain->data[1] = memory + luma;
	d->plain->linesize[0] = d->plain->linesize[1] = pitch;
	d->plain_memory = memory;
	d->plain_width = frame->width;
	d->plain_height = frame->height;
	if (gx_diag)
		host_log("gx: video: pictures of %dx%d taken out to rows of %d bytes\n", frame->width,
			 frame->height, pitch);
	return 0;
}

/* The picture last received, into three planes of the guest's: Y, U and V,
 * the last two at half the size each way. */
static long copy_picture(long handle, uint8_t *y, long y_stride, uint8_t *u, long u_stride,
			 uint8_t *v, long v_stride)
{
	struct decoder *d = decoder_of(handle);
	const AVFrame *frame = d ? d->current : NULL;
	uint64_t start = host_now_ns(), took, cpu_start = host_thread_cpu_ns(host_thread_self()), cpu;
	int width, height;

	if (!frame)
		return -1;
	inside = 2;
	if (frame->hw_frames_ctx) {
		/* Out of the decoder's memory first. */
		int ret;

		if (prepare_plain(d, frame) < 0)
			av_frame_unref(d->plain);   /* FFmpeg makes it as it likes */
		ret = av_hwframe_transfer_data(d->plain, frame, 0);
		if (ret < 0) {
			complain("a picture could not be taken out of the decoder", ret);
			inside = 0;
			return -1;
		}
		frame = d->plain;
	}
	width = frame->width;
	height = frame->height;
	for (int row = 0; row < height; row++)
		memcpy(y + row * y_stride, frame->data[0] + row * frame->linesize[0], width);
	if (frame->format == AV_PIX_FMT_NV12) {
		/* U and V come interleaved from the hardware. */
		for (int row = 0; row < (height + 1) / 2; row++)
			split_uv(frame->data[1] + row * frame->linesize[1], u + row * u_stride,
				 v + row * v_stride, (width + 1) / 2);
	} else if (frame->format == AV_PIX_FMT_YUV420P || frame->format == AV_PIX_FMT_YUVJ420P) {
		for (int row = 0; row < (height + 1) / 2; row++) {
			memcpy(u + row * u_stride, frame->data[1] + row * frame->linesize[1], (width + 1) / 2);
			memcpy(v + row * v_stride, frame->data[2] + row * frame->linesize[2], (width + 1) / 2);
		}
	} else {
		complain("a picture is of a kind that is not handled", AVERROR(ENOSYS));
		inside = 0;
		return -1;
	}
	took = host_now_ns() - start;
	cpu = host_thread_cpu_ns(host_thread_self()) - cpu_start;
	copy_ns += took;
	copy_cpu_ns += cpu;
	if (took > slowest_copy_ns) {
		slowest_copy_ns = took;
		slowest_copy_cpu_ns = cpu;
	}
	last_copy_ns = host_now_ns();
	inside = 0;
	copied++;
	return 0;
}

/* Both at the host's priority while they last: the thread is the guest's
 * (the browser's Media thread), and at its priority it waited up to 200 ms
 * for a core in the middle of a copy while the page loaded (run 49). */
long gx_video_send(long handle, const uint8_t *data, long size, int64_t pts)
{
	long ret;

	host_work_begin();
	video_lock();
	ret = send_packet(handle, data, size, pts);
	video_unlock();
	host_work_end();
	return ret;
}

long gx_video_copy(long handle, uint8_t *y, long y_stride, uint8_t *u, long u_stride,
		   uint8_t *v, long v_stride)
{
	long ret;

	host_work_begin();
	video_lock();
	ret = copy_picture(handle, y, y_stride, u, u_stride, v, v_stride);
	video_unlock();
	host_work_end();
	return ret;
}

void video_describe(uint64_t now, char *out, size_t room)
{
	uint64_t packet = last_packet_ns, copy = last_copy_ns;

	if (!packet)
		return;
	/* Read once, and not from the future: they are written by another thread. */
	snprintf(out, room, " video: packet %lu ms ago, picture out %lu ms ago%s",
		 (unsigned long)(now > packet ? (now - packet) / 1000000 : 0),
		 (unsigned long)(copy && now > copy ? (now - copy) / 1000000 : 0),
		 inside == 1 ? ", decoding now" : inside == 2 ? ", copying now" : "");
}

static void forget_pictures(struct decoder *d)
{
	while (d->count) {
		av_frame_free(&d->waiting[d->head]);
		d->head = (d->head + 1) % MAX_WAITING;
		d->count--;
	}
	av_frame_free(&d->current);
}

void gx_video_flush(long handle)
{
	struct decoder *d;

	video_lock();
	d = decoder_of(handle);
	if (d) {
		avcodec_flush_buffers(d->ctx);
		forget_pictures(d);
		d->drained = 0;
		d->last_pts = AV_NOPTS_VALUE;
	}
	video_unlock();
}

/* The lock in hand. */
static void close_decoder(struct decoder *d)
{
	if (!d || !d->ctx)
		return;
	forget_pictures(d);
	av_frame_free(&d->plain);
	av_packet_free(&d->packet);
	avcodec_free_context(&d->ctx);
}

void gx_video_close(long handle)
{
	video_lock();
	close_decoder(handle >= 0 && handle < MAX_DECODERS ? &decoders[handle] : NULL);
	video_unlock();
}

void *video_symbol(const char *name)
{
	static const struct {
		const char *name;
		void *fn;
	} ours[] = {
		{ "gx_video_available", gx_video_available }, { "gx_video_open", gx_video_open },
		{ "gx_video_send", gx_video_send },           { "gx_video_receive", gx_video_receive },
		{ "gx_video_copy", gx_video_copy },           { "gx_video_flush", gx_video_flush },
		{ "gx_video_close", gx_video_close },
	};

	for (size_t i = 0; i < sizeof(ours) / sizeof(ours[0]); i++)
		if (!strcmp(name, ours[i].name))
			return ours[i].fn;
	return NULL;
}
