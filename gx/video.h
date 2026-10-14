/*
 * video - H.264 decoded by the host, for a guest that would do it itself.
 * See video.c for the host's side and guest/video.c for the guest's.
 */
#ifndef GX_VIDEO_H
#define GX_VIDEO_H

#include <stdint.h>

/* What the host says of a picture it has decoded. */
struct gx_video_frame {
	int32_t width, height;
	int64_t pts;
	int32_t key;                               /* a picture that needs no other */
	int32_t range, primaries, transfer, space; /* its colours, as FFmpeg numbers them */
};

/* The host's functions for the guest, by name ("gx_video_..."): NULL if the
 * name is not one of them. For host_symbol(). */
void *video_symbol(const char *name);

/* Says in the log how many pictures were decoded since it was last asked, and
 * how long each took: nothing if there were none. */
void video_report(void);

/* How far apart the pictures of the video being played are meant to be
 * shown, in nanoseconds: 0 if none was handed out in the last two seconds. */
uint64_t video_frame_interval(uint64_t now);
/* For a hitch's line: how long ago the last packet came in and the last
 * picture went out, and whether the video's thread is in here now. */
void video_describe(uint64_t now, char *out, size_t room);

long gx_video_available(void);
long gx_video_open(const uint8_t *extradata, long size);
long gx_video_send(long handle, const uint8_t *data, long size, int64_t pts);
long gx_video_receive(long handle, struct gx_video_frame *out);
long gx_video_copy(long handle, uint8_t *y, long y_stride, uint8_t *u, long u_stride,
		   uint8_t *v, long v_stride);
void gx_video_flush(long handle);
void gx_video_close(long handle);

#endif
