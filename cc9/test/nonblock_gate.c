/* nonblock_gate: a socket made with SOCK_NONBLOCK never waits, datagrams stay
 * separate, and close() neither waits for a peer nor loses bytes. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <time.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

static int pass, total;
static void ck(int ok, const char *w) {
	total++;
	pass += ok != 0;
	printf("%s %s\n", ok ? "ok  " : "FAIL", w);
	fflush(stdout);
}
static long ms(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void *dog(void *a) {
	(void)a;
	sleep(30);
	printf("FAIL watchdog: something waited forever, %d/%d\n", pass, total);
	fflush(stdout);
	_exit(1);
	return 0;
}
static int srv;
static void *server(void *a) {
	(void)a;
	int c = accept(srv, 0, 0);
	char b[8];
	if(read(c, b, 4) == 4) {
		sleep(2);
		write(c, "pong", 4);
	}
	sleep(1);
	close(c);
	return 0;
}

int main(void) {
	pthread_t d, t;
	pthread_create(&d, 0, dog, 0);
	struct sockaddr_in a;
	memset(&a, 0, sizeof a);
	a.sin_family = AF_INET;
	a.sin_port = htons(28733);
	a.sin_addr.s_addr = inet_addr("127.0.0.1");
	srv = socket(AF_INET, SOCK_STREAM, 0);
	ck(bind(srv, (void *)&a, sizeof a) == 0 && listen(srv, 1) == 0, "listen");
	pthread_create(&t, 0, server, 0);
	int s = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	ck((fcntl(s, F_GETFL) & O_NONBLOCK) && (fcntl(s, F_GETFD) & FD_CLOEXEC), "flags are kept");
	ck(connect(s, (void *)&a, sizeof a) == 0, "connect");
	ck(write(s, "ping", 4) == 4, "write");
	char b[256];
	long t0 = ms();
	errno = 0;
	long r = read(s, b, sizeof b);
	ck(r == -1 && errno == EAGAIN && ms() - t0 < 1000,
	   "read on a quiet socket returns at once");
	struct pollfd p = {s, POLLIN, 0};
	ck(poll(&p, 1, 8000) == 1 && read(s, b, sizeof b) == 4 && !memcmp(b, "pong", 4),
	   "the answer still arrives");
	close(s);
	pthread_join(t, 0);

	struct sockaddr_in u = a;
	u.sin_port = htons(28734);
	int us = socket(AF_INET, SOCK_DGRAM, 0),
	    uc = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
	ck(bind(us, (void *)&u, sizeof u) == 0 && connect(uc, (void *)&u, sizeof u) == 0,
	   "udp sockets");
	int good = 1;
	for(int i = 0; i < 50; i++)
		if(send(uc, "0123456789", 10, 0) != 10)
			good = 0;
	for(int i = 0; i < 50 && good; i++)
		if(recvfrom(us, b, sizeof b, 0, 0, 0) != 10)
			good = 0;
	ck(good, "50 datagrams arrive as 50");
	close(uc);
	close(us);

	int f[2];
	static char big[1 << 20];
	long put = 0, got = 0;
	int same = 1;
	ck(pipe2(f, 0) == 0 && fcntl(f[1], F_SETFL, O_NONBLOCK) == 0, "pipe");
	for(long i = 0; i < (long)sizeof big; i++)
		big[i] = (char)(i * 7 + (i >> 9));
	for(int idle = 0; idle < 20 && put < (long)sizeof big;) {
		r = write(f[1], big + put, sizeof big - put);
		if(r > 0) {
			put += r;
			idle = 0;
		} else {
			idle++;
			usleep(10000);
		}
	}
	ck(put > 65536 && put < (long)sizeof big, "an unread pipe fills up");
	t0 = ms();
	close(f[1]);
	ck(ms() - t0 < 500, "close does not wait for the reader");
	int g[2];
	pipe2(g, 0); /* reuse the number just closed */
	static char in[65536];
	while((r = read(f[0], in, sizeof in)) > 0) {
		if(memcmp(in, big + got, r))
			same = 0;
		got += r;
	}
	ck(same && got == put, "every byte arrives after close, then end of file");
	printf("nonblock_gate %d/%d %s\n", pass, total, pass == total ? "PASS" : "FAIL");
	fflush(stdout);
	_exit(pass != total);
}
