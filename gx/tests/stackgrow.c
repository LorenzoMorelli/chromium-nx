/*
 * stackgrow: a thread's stack used deep, past what gx commits of it at once
 * (gmem.c, STACK_EAGER): its pages are committed when first touched, by the
 * thread itself and by the kernel writing into a buffer on it (read()).
 */
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int fd, bad;

static unsigned long down(int depth)
{
	char buf[4096];
	unsigned long sum = 0;

	if (depth % 16 == 0) {
		/* The kernel writes here, a page that may not be there yet. */
		if (read(fd, buf, sizeof(buf)) != sizeof(buf))
			bad++;
		for (size_t i = 0; i < sizeof(buf); i++)
			if (buf[i] != 0)
				bad++;
	}
	memset(buf, depth & 0xff, sizeof(buf));
	if (depth)
		sum = down(depth - 1);
	for (size_t i = 0; i < sizeof(buf); i += 512)
		if ((unsigned char)buf[i] != (depth & 0xff))
			bad++;
	return sum + buf[depth % sizeof(buf)];
}

static void *thread(void *arg)
{
	(void)arg;
	return (void *)down(360);   /* some 1.5 MB of stack */
}

int main(void)
{
	pthread_t t[4];
	pthread_attr_t attr;

	fd = open("/dev/zero", O_RDONLY);
	if (fd < 0) {
		printf("stackgrow: no /dev/zero\n");
		return 1;
	}
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 2 << 20);
	for (int i = 0; i < 4; i++)
		pthread_create(&t[i], &attr, thread, NULL);
	for (int i = 0; i < 4; i++)
		pthread_join(t[i], NULL);
	sleep(2);   /* for gx's report of the stacks (GX_MEM_REPORT=1) */
	printf("stackgrow: %d wrong\n%s\n", bad, bad ? "FAIL" : "PASS");
	return bad != 0;
}
