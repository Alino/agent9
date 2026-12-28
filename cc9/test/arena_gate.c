/* arena_gate: with $CC9_SHM_ARENA any number of peers costs one attach, and what
 * a killed process held comes back. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/shm9.h>
extern int cc9_shm_dead_grace;
extern long n9_remove(const char *);
static int pass, total;
static void ck(int ok, const char *w) {
	total++;
	pass += ok != 0;
	printf("%s %s\n", ok ? "ok  " : "FAIL", w);
	fflush(stdout);
}
struct msg {
	char name[CC9_SHM_NAMELEN];
	unsigned long off, len;
};
#define SZ (300 * 1024)
static int make(struct msg *m, int c, unsigned char **p) {
	int fd = cc9_shm_create(SZ);
	if(fd < 0)
		return -1;
	*p = mmap(0, SZ, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if(*p == MAP_FAILED)
		return -1;
	for(int i = 0; i < SZ; i++)
		if((*p)[i])
			return -2; /* fresh memory reads as zeros */
	memset(*p, c, SZ);
	return cc9_shm_export(fd, m->name, &m->off, &m->len) < 0 ? -1 : fd;
}
static unsigned char *take(struct msg *m, int *fd) {
	*fd = cc9_shm_import(m->name, m->off, SZ);
	return *fd < 0 ? MAP_FAILED : mmap(0, SZ, PROT_READ | PROT_WRITE, MAP_SHARED, *fd, 0);
}
static int all(unsigned char *p, int c) {
	for(int i = 0; i < SZ; i++)
		if(p[i] != c)
			return 0;
	return 1;
}
static int shared_segments(void) {
	char b[4096], path[40];
	snprintf(path, sizeof path, "/proc/%d/segment", getpid());
	int f = open(path, O_RDONLY), n = 0;
	long r = read(f, b, sizeof b - 1);
	close(f);
	b[r > 0 ? r : 0] = 0;
	for(char *p = b; (p = strstr(p, "Shared")); p++)
		n++;
	return n;
}
/* Pages in use on the whole system, in MB (/dev/swap counts 4 KB pages). */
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
#define KIDS 14
int main(void) {
	char nm[32], path[40];
	snprintf(nm, sizeof nm, "shma.t%d", getpid());
	setenv("CC9_SHM_ARENA", nm, 1);
	cc9_shm_dead_grace = 0;
	int up[2], down[2];
	pipe(up);
	pipe(down);
	struct msg mine;
	unsigned char *mp;
	int mfd = make(&mine, 0x11, &mp);
	ck(mfd >= 0, "create a buffer in the arena");
	int kid[KIDS];
	for(int k = 0; k < KIDS; k++)
		if((kid[k] = fork()) == 0) {
			struct msg m;
			unsigned char *p, *q;
			int f, g = make(&m, 0x40 + k, &p);
			q = take(&mine, &f);
			if(g < 0 || q == MAP_FAILED || !all(q, 0x11))
				memset(&m, 0, sizeof m);
			write(up[1], &m, sizeof m);
			for(;;)
				sleep(60);
		}
	int good = 1;
	unsigned char *kp[KIDS];
	int kf[KIDS];
	for(int k = 0; k < KIDS; k++) {
		struct msg m;
		read(up[0], &m, sizeof m);
		kp[k] = m.name[0] ? take(&m, &kf[k]) : MAP_FAILED;
		if(kp[k] == MAP_FAILED)
			good = 0;
	}
	ck(good, "14 peers: every buffer can be mapped, both ways");
	int seen[KIDS] = {0};
	for(int k = 0; k < KIDS && good; k++) {
		int c = kp[k][0] - 0x40;
		if(c < 0 || c >= KIDS || seen[c]++ || !all(kp[k], 0x40 + c))
			good = 0;
	}
	ck(good, "every buffer reads its own bytes");
	ck(shared_segments() == 1, "it takes one shared segment");
	for(int k = 0; k < KIDS; k++)
		kill(kid[k], SIGKILL);
	for(int k = 0; k < KIDS; k++)
		waitpid(kid[k], 0, 0);

	/* the killed peers still counted as holders of `mine` */
	munmap(mp, SZ);
	close(mfd);
	int st = 1, r = fork();
	if(r == 0) {
		struct msg m;
		unsigned char *p;
		_exit(make(&m, 0x77, &p) < 0);
	} /* its claim cleans up */
	waitpid(r, &st, 0);
	ck(st == 0, "a new process starts after the others were killed");
	good = 1;
	for(int k = 0; k < KIDS; k++)
		if(!all(kp[k], kp[k][0]) || kp[k][0] < 0x40)
			good = 0;
	ck(good, "a dead process's buffer lives while we map it");
	int f2 = cc9_shm_create(SZ);
	struct msg m2;
	cc9_shm_export(f2, m2.name, &m2.off, &m2.len);
	ck(m2.off == mine.off, "a slot held only by killed peers is used again");
	for(int k = 0; k < KIDS; k++) {
		munmap(kp[k], SZ);
		close(kf[k]);
	}

	good = 1;
	int i;
	for(i = 0; i < 160 && good; i++) {
		if((r = fork()) == 0) {
			struct msg m;
			unsigned char *p;
			int g = make(&m, i | 1, &p);
			_exit(g >= 0 ? 0 : g == -2 ? 2 : 1);
		}
		waitpid(r, &st, 0);
		if(st)
			good = 0;
	}
	if(!good)
		printf("   process %d failed with status %x\n", i, st);
	ck(good, "160 processes one after another, with clean memory, in 63 chunks");
	int big = cc9_shm_create(48 << 20);
	char *bp = mmap(0, 48 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, big, 0);
	memset(bp, 5, 48 << 20);
	long full = used();
	munmap(bp, 48 << 20);
	close(big);
	sleep(3);
	cc9_shm_create(4096);
	ck(full - used() > 35, "an unused buffer gives its memory back");
	snprintf(path, sizeof path, "#g/%s", nm);
	n9_remove(path);
	printf("arena_gate %d/%d %s\n", pass, total, pass == total ? "PASS" : "FAIL");
	fflush(stdout);
	_exit(pass != total);
}
