/*
 * maps - /proc/self/maps as gx writes it, under a memory layout like a
 * browser's: a huge reservation (V8's, 32 GB: the most gx gives in one piece), many small mappings, some code. Reads
 * it a number of times and times them; the host's report at exit says what
 * the longest cost it (gx: memory map: ...). PASS if it reads at all and the
 * lines look like lines of a maps file.
 */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(void)
{
	static char buf[1 << 20];
	int lines = 0, fd, reserved = 0;
	double worst = 0, total = 0;

	/* Six of them, as Chromium's allocators and V8 reserve. */
	for (int i = 0; i < 6; i++)
		if (mmap(NULL, 32UL << 30, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0) != MAP_FAILED)
			reserved++;
	if (!reserved) {
		printf("FAIL: no 32 GB reservation\n");
		return 1;
	}
	printf("maps: %d reservations of 32 GB\n", reserved);
	/* A thousand small mappings of every kind, some apart, some touching. */
	for (int i = 0; i < 1000; i++) {
		int prot = i % 3 == 0 ? PROT_READ : i % 3 == 1 ? PROT_READ | PROT_WRITE : PROT_READ | PROT_WRITE | PROT_EXEC;
		char *m = mmap(NULL, (1 + i % 8) * 4096, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

		if (m != MAP_FAILED && (prot & PROT_WRITE))
			m[0] = 1;
	}
	for (int i = 0; i < 20; i++) {
		double started = now(), took;
		ssize_t n, got = 0;

		fd = open("/proc/self/maps", O_RDONLY);
		if (fd < 0) {
			printf("FAIL: cannot open /proc/self/maps\n");
			return 1;
		}
		while ((n = read(fd, buf + got, sizeof(buf) - 1 - got)) > 0)
			got += n;
		close(fd);
		took = now() - started;
		total += took;
		if (took > worst)
			worst = took;
		if (i == 0) {
			buf[got] = 0;
			for (char *p = buf; (p = strchr(p, '\n')); p++)
				lines++;
			printf("maps: %zd bytes, %d lines; first: %.*s\n", got, lines, (int)(strchr(buf, '\n') - buf), buf);
		}
	}
	printf("maps: 20 reads, %.1f ms each on average, %.1f ms the longest\n", total / 20 * 1000, worst * 1000);
	if (lines < 100 || !strstr(buf, "---p") || !strstr(buf, "rw-p")) {
		printf("FAIL: not a maps file\n");
		return 1;
	}
	printf("PASS\n");
	return 0;
}
