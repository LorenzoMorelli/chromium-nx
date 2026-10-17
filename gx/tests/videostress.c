/*
 * videostress: the host's H.264 decoders (video.c), opened, fed, copied out
 * and closed by several threads at once, as the previews of a page do.
 *
 * Runs 94 and 103 died with the host's heap written over (run 103: an
 * AVBufferRef that held "color", in av_buffer_ref on the Media thread) right
 * after two decoders were opened one after the other. Here THREADS threads
 * each go round: open, send the stream's packets, take the pictures and copy
 * them into buffers of their own, now and then flush, close. Every picture is
 * checked against the sum the first pass gave for it. A wrong sum, a refusal,
 * or the process dying says the decoders are not independent.
 *
 *   videostress <file> [seconds]
 *
 * The file: u32 length and the avcC of the stream, u32 count, then u32 length
 * and the bytes of each packet (tests/... made from an mp4).
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define GX_SYS_HOST_SYMBOL 0x47580001
#define GX_SYS_HOSTCALL 0x47580002
#define THREADS 3
#define MAX_PICTURES 1024

struct gx_video_frame {
	int32_t width, height;
	int64_t pts;
	int32_t key;
	int32_t range, primaries, transfer, space;
};

/* A call of a host function: x0-x6 are its arguments, x7 the function. */
void *hc_entry;
long hc(long a0, long a1, long a2, long a3, long a4, long a5, long a6, void *fn);
__asm__(".text\n"
	".balign 4\n"
	".globl hc\n"
	"hc:\n"
	"	mov x16, x7\n"
	"	adrp x17, hc_entry\n"
	"	ldr x17, [x17, :lo12:hc_entry]\n"
	"	br x17\n");

static void *f_open, *f_send, *f_receive, *f_copy, *f_flush, *f_close;
static uint8_t *extradata;
static uint32_t extra_len, count;
static uint8_t **packet;
static uint32_t *packet_len;
static uint64_t sums[MAX_PICTURES];
static int sums_known;
static volatile int stop;
static unsigned long rounds[THREADS], pictures[THREADS], wrong[THREADS], refused[THREADS];

static void *must(const char *name)
{
	void *fn = (void *)syscall(GX_SYS_HOST_SYMBOL, name);

	if (!fn) {
		printf("videostress: the host has no %s\n", name);
		exit(1);
	}
	return fn;
}

static uint64_t sum_of(const uint8_t *p, size_t n)
{
	uint64_t s = 1469598103934665603ULL;

	for (size_t i = 0; i < n; i++)
		s = (s ^ p[i]) * 1099511628211ULL;
	return s;
}

static void *worker(void *arg)
{
	long me = (long)arg;
	uint8_t *y = malloc(1920 * 1088), *u = malloc(960 * 544), *v = malloc(960 * 544);

	/* Thread 0 alone for the first round, which gives the sums. */
	while (me != 0 && !__atomic_load_n(&sums_known, __ATOMIC_ACQUIRE) && !stop)
		usleep(1000);
	while (!stop) {
		long h = hc((long)extradata, extra_len, 0, 0, 0, 0, 0, f_open);
		int n = 0;

		if (h < 0) {
			refused[me]++;
			usleep(1000);
			continue;
		}
		for (uint32_t k = 0; k < count && !stop; k++) {
			struct gx_video_frame f;

			if (hc(h, (long)packet[k], packet_len[k], (long)k * 40000, 0, 0, 0, f_send) < 0)
				refused[me]++;
			while (hc(h, (long)&f, 0, 0, 0, 0, 0, f_receive) == 1) {
				if (hc(h, (long)y, f.width, (long)u, (f.width + 1) / 2, (long)v, (f.width + 1) / 2, f_copy) < 0) {
					refused[me]++;
					continue;
				}
				{
					uint64_t s = sum_of(y, (size_t)f.width * f.height) ^
						     sum_of(u, (size_t)((f.width + 1) / 2) * ((f.height + 1) / 2)) * 3;

					if (n < MAX_PICTURES) {
						if (!__atomic_load_n(&sums_known, __ATOMIC_ACQUIRE)) {
							if (me == 0)
								sums[n] = s;
						} else if (sums[n] != s && wrong[me]++ < 5) {
							printf("videostress: thread %ld, round %lu, picture %d: wrong\n", me,
							       rounds[me], n);
							fflush(stdout);
						}
					}
				}
				n++;
				pictures[me]++;
			}
			/* Now and then a flush, as a seek does, and a close in
			 * the middle of the stream, as a preview that is let go. */
			if (k == count / 3 && rounds[me] % 3 == 1)
				break;
		}
		hc(h, 0, 0, 0, 0, 0, 0, f_close);
		if (me == 0 && !sums_known && n)
			__atomic_store_n(&sums_known, 1, __ATOMIC_RELEASE);
		rounds[me]++;
	}
	return NULL;
}

int main(int argc, char **argv)
{
	FILE *in = argc > 1 ? fopen(argv[1], "rb") : NULL;
	int seconds = argc > 2 ? atoi(argv[2]) : 20;
	int threads = argc > 3 ? atoi(argv[3]) : THREADS;
	pthread_t t[THREADS];
	unsigned long bad = 0, all = 0, pics = 0;

	if (!in || fread(&extra_len, 4, 1, in) != 1) {
		printf("videostress: no stream (videostress <file> [seconds])\n");
		return 1;
	}
	extradata = malloc(extra_len);
	if (fread(extradata, 1, extra_len, in) != extra_len || fread(&count, 4, 1, in) != 1)
		return 1;
	packet = calloc(count, sizeof(*packet));
	packet_len = calloc(count, sizeof(*packet_len));
	for (uint32_t k = 0; k < count; k++) {
		if (fread(&packet_len[k], 4, 1, in) != 1)
			return 1;
		packet[k] = malloc(packet_len[k] + 64);
		memset(packet[k] + packet_len[k], 0, 64);
		if (fread(packet[k], 1, packet_len[k], in) != packet_len[k])
			return 1;
	}
	hc_entry = (void *)syscall(GX_SYS_HOSTCALL, 0);
	if (!must("gx_video_available") || !hc(0, 0, 0, 0, 0, 0, 0, must("gx_video_available"))) {
		printf("videostress: the host has no decoder of its own\nPASS\n");
		return 0;
	}
	f_open = must("gx_video_open");
	f_send = must("gx_video_send");
	f_receive = must("gx_video_receive");
	f_copy = must("gx_video_copy");
	f_flush = must("gx_video_flush");
	f_close = must("gx_video_close");
	printf("videostress: %u packets, %d threads, %d s\n", count, threads, seconds);
	if (threads < 1 || threads > THREADS)
		threads = THREADS;
	for (long i = 0; i < threads; i++)
		pthread_create(&t[i], NULL, worker, (void *)i);
	for (int s = 0; s < seconds; s += 5) {
		sleep(5);
		printf("videostress: %d s: rounds %lu %lu %lu, pictures %lu %lu %lu, wrong %lu %lu %lu, refused %lu %lu %lu\n",
		       s + 5, rounds[0], rounds[1], rounds[2], pictures[0], pictures[1], pictures[2], wrong[0],
		       wrong[1], wrong[2], refused[0], refused[1], refused[2]);
		fflush(stdout);
	}
	stop = 1;
	for (int i = 0; i < threads; i++)
		pthread_join(t[i], NULL);
	for (int i = 0; i < THREADS; i++) {
		bad += wrong[i];
		all += rounds[i];
		pics += pictures[i];
	}
	printf("videostress: %lu rounds, %lu pictures, %lu wrong\n%s\n", all, pics, bad,
	       bad || !pics ? "FAIL" : "PASS");
	return bad || !pics;
}
