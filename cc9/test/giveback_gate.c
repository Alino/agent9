/* giveback_gate: freed memory really goes back to the system, and only that. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/shm9.h>
static int pass, total;
static void ck(int ok, const char *w) {
	total++;
	pass += ok != 0;
	printf("%s %s\n", ok ? "ok  " : "FAIL", w);
	fflush(stdout);
}
static long used(void) {
	char b[512];
	int f = open("/dev/swap", O_RDONLY);
	long r = read(f, b, sizeof b - 1);
	close(f);
	b[r > 0 ? r : 0] = 0;
	char *u = strstr(b, " user");
	while(u && u > b && u[-1] != '\n')
		u--;
	return u ? atol(u) / 256 : -1;
}
#define MB (1 << 20)
int main(void) {
	char *p = aligned_alloc(16384, 64 * MB);
	memset(p, 7, 64 * MB);
	long full = used();
	ck(madvise(p + 16 * MB + 100, 40 * MB, MADV_DONTNEED) == 0 && full - used() > 30,
	   "madvise returns the pages");
	int good = 1;
	for(long i = 0; i < 64L * MB; i += 512) {
		long pg = i & ~4095L;
		int gone = pg >= 16 * MB + 4096 && pg + 4096 <= 56 * MB + 100;
		if(p[i] != (gone ? 0 : 7))
			good = 0;
	}
	ck(good, "inside it reads as zeros, outside nothing changed");
	free(p);
	p = malloc(64 * MB - 40);
	memset(p, 9, 64 * MB - 40);
	full = used();
	free(p);
	ck(full - used() > 50, "free returns a large block");
	char *q[40];
	good = 1;
	for(int r = 0; r < 5; r++) {
		for(int i = 0; i < 40; i++) {
			q[i] = malloc((i % 4 + 1) * MB - 40);
			memset(q[i], i + 1, (i % 4 + 1) * MB - 40);
		}
		for(int i = 0; i < 40; i++) {
			for(long j = 0; j < (i % 4 + 1) * MB - 40; j += 997)
				if(q[i][j] != i + 1)
					good = 0;
			free(q[i]);
		}
	}
	ck(good, "blocks keep their contents through many rounds");
	int fd = cc9_shm_create(48 * MB);
	char *s = mmap(0, 48 * MB, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	memset(s, 5, 48 * MB);
	full = used();
	madvise(s, 48 * MB, MADV_DONTNEED);
	ck(s[20 * MB] == 5, "madvise leaves shared memory alone");
	munmap(s, 48 * MB);
	close(fd);
	printf("giveback_gate %d/%d %s\n", pass, total, pass == total ? "PASS" : "FAIL");
	fflush(stdout);
	_exit(pass != total);
}
