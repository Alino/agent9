/* net9.c — BSD sockets over Plan 9's /net (the dial(2)/announce(2) protocol).
 *
 * Replaces the historical ENOSYS stubs. Ported from the proven Rust
 * implementation in rust9 (std/sys/net/connection/plan9.rs):
 *
 *   TCP connect:  open /net/tcp/clone -> read conn N ->
 *                 write "connect ip!port" -> open /net/tcp/N/data
 *   TCP announce: write "announce local!port" -> open /net/tcp/N/listen
 *                 (open blocks; the returned fd is the NEW conn's ctl)
 *   resolve:      write "tcp!host!port" to /net/cs, read
 *                 "/net/tcp/clone ip!port" lines back
 *   UDP:          announce + "headers"; each datagram on the data file
 *                 carries a 52-byte Udphdr (raddr/laddr/ifcaddr/rport/lport)
 *
 * The BSD fd contract is kept with a dup2 shuffle: socket() hands out the
 * clone ctl fd; connect()/accept() dup2 the data fd onto that number so
 * read/write/poll on the caller's fd hit the byte stream, while the ctl fd
 * lives on in a side table (shutdown/getsockname need it).
 *
 * Honest limits: connect() is synchronous even on O_NONBLOCK sockets (a /net
 * connect can't be polled); an option /net has no knob for fails with
 * ENOPROTOOPT rather than being swallowed (see setsockopt). */

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>

extern long n9_open(const char *, int);
extern long n9_close(int);
extern long n9_pread(int, void *, long, long long);
extern long n9_pwrite(int, const void *, long, long long);
extern long n9_dup(int, int);
extern long n9_fstat(int, unsigned char *, int);
extern int cc9_errno_from_errstr(void);
extern int cc9_errno_from_errstr_or(int);
extern void n9_semacquire(int *, int);
extern void n9_semrelease(int *, int);

#define NS_MAX 1024   /* was 64: a test suite or a busy server holds more sockets than that (EMFILE) */

typedef struct {
	int fd;          /* the caller's socket fd (-1 = free) */
	int ctl;         /* the /net ctl fd once connected/announced (-1 early: fd IS ctl) */
	int conn;        /* /net conn number */
	int type;        /* SOCK_STREAM / SOCK_DGRAM */
	int state;       /* 0 fresh, 1 bound, 2 announced, 3 connected, 4 udp-headers */
	int err;         /* latched connect errno, read-and-cleared by SO_ERROR */
	int ka_on;       /* SO_KEEPALIVE requested (pending until Established) */
	int ka_ms;       /* TCP_KEEPIDLE interval in ms, 0 = /net default */
	unsigned short bind_port;
	unsigned int bind_ip;    /* network order */
	char bind_addr[48];      /* stream socket: the address bind() named, as text; "" = any */
	int af6;         /* created AF_INET6 (else AF_INET: addresses are reported as IPv4) */
	/* listener, once polled or made non-blocking (see ns_acceptor) */
	int optbits;     /* bit 0 SO_REUSEADDR, bit 1 SO_REUSEPORT, as last set */
	int acc;         /* 1: an acceptor thread is running, 2: it has exited */
	int lpend;       /* the ctl fd of an accepted call nobody has taken yet (-1: none) */
	int lclosing;    /* close() is tearing the listener down */
	int lsem;        /* acceptor sleeps here until its pending call is taken */
	int lready;      /* a blocking accept() sleeps here until a call is pending */
	int ldone;       /* acceptor signals its exit to close() */
	int rdblk;       /* threads now inside recv() on this socket */
	int nodelay;     /* TCP_NODELAY: 0 not asked yet, 1 off, 2 on */
	int linger_on, linger_s;   /* SO_LINGER as last set, for getsockopt */
	int lport;       /* a listener's port, once asked for (ns_local_accepted); 0: not yet */
	int has_peer;    /* a datagram socket in headers mode that connect() gave a peer */
	unsigned char peer[16]; unsigned short peer_port;   /* that peer: IPv6 form (IPv4 mapped), host-order port */
} ns_ent;

static ns_ent ns_tab[NS_MAX];
static int ns_inited;
/* ONE global lock over the whole ns_tab. Contract: held ONLY around structural
 * table ops (init/lookup/alloc/free), which are O(NS_MAX) scans with no blocking
 * I/O — NEVER across the /net ctl reads/writes in connect/accept/bind that sleep,
 * or all socket I/O would serialize. The known connect-vs-close race (a helper in
 * connect(fd) while another thread closes fd) is out of scope: ns_get hands back a
 * pointer that outlives the lock. ponytail: single lock; per-entry only if socket
 * churn ever shows contention. */
static int ns_lock = 1;

static void ns_init(void) {   /* caller holds ns_lock */
	if (ns_inited) return;
	for (int i = 0; i < NS_MAX; i++) { ns_tab[i].fd = -1; ns_tab[i].lpend = -1; }   /* lpend 0 would be stdin */
	ns_inited = 1;
}

/* lock-free scan; caller must hold ns_lock */
static ns_ent *ns_find(int fd) {
	if (!ns_inited || fd < 0) return 0;   /* (-1 and -2 mark free and retired slots: never a caller's fd) */
	for (int i = 0; i < NS_MAX; i++)
		if (ns_tab[i].fd == fd) return &ns_tab[i];
	return 0;
}

/* Descriptor numbers that have ever been in the table, set as one goes in and
 * never cleared. ns_get is asked about every descriptor that is polled or read
 * through the poll layer, nearly all of them not sockets, and the lock is two
 * system calls and the table a 1,024-entry scan: on a pipe that was most of
 * the cost of a small message. A number not marked here is not a socket. (A
 * socket whose number is being marked by another thread has not been returned
 * to anyone yet.) */
#define NS_SEEN 4096
static unsigned char ns_seen[NS_SEEN / 8];
static void ns_mark(int fd) { if (fd >= 0 && fd < NS_SEEN) __sync_fetch_and_or(&ns_seen[fd >> 3], (unsigned char)(1 << (fd & 7))); }

static ns_ent *ns_get(int fd) {
	if (fd < 0 || (fd < NS_SEEN && !(ns_seen[fd >> 3] & (1 << (fd & 7))))) return 0;
	n9_semacquire(&ns_lock, 1);
	ns_ent *e = ns_find(fd);
	n9_semrelease(&ns_lock, 1);
	return e;
}

/* errno for "not one of ours": ENOTSOCK if it is some other open file, EBADF if
 * it is not open at all (a closed socket's fd, -1). */
static int ns_nosock(int fd) {
	unsigned char st[128];
	return fd >= 0 && n9_fstat(fd, st, sizeof st) >= 0 ? ENOTSOCK : EBADF;
}
static ns_ent *ns_new(int fd) {
	n9_semacquire(&ns_lock, 1);   /* scan-for-free + claim must be atomic, else two
	                                 socket()s double-claim one slot */
	ns_init();
	for (int i = 0; i < NS_MAX; i++)
		if (ns_tab[i].fd < 0) {
			memset(&ns_tab[i], 0, sizeof ns_tab[i]);
			ns_tab[i].fd = fd; ns_mark(fd);
			ns_tab[i].ctl = -1;
			ns_tab[i].lpend = -1;
			n9_semrelease(&ns_lock, 1);
			return &ns_tab[i];
		}
	n9_semrelease(&ns_lock, 1);
	return 0;
}

/* fs.c close() calls this so a reused fd number can't hit a stale entry. Frees the
 * slot under the lock; closes the parked ctl OUTSIDE it (close is I/O). */
static int read_endpoint(ns_ent *e, const char *which, void *sa, socklen_t *salen);
extern int close(int);
/* Place a call to a listener's own port, to get its acceptor thread out of the
 * open of the listen file. The address is the listener's own, in its own
 * family: this used to dial an IPv4 address whatever the listener was, and for
 * one bound to ::1 that was an address nobody answers, so closing it took the
 * 75 seconds a connect takes to give up. 0 if there was nowhere to call. */
static int ns_self_dial(ns_ent *e) {
	unsigned char ss[64]; socklen_t al = sizeof ss;
	memset(ss, 0, sizeof ss);
	if (read_endpoint(e, "local", ss, &al) != 0) return 0;
	struct sockaddr *sa = (struct sockaddr *)ss;
	int fam = sa->sa_family;
	if (fam == AF_INET6) {
		struct sockaddr_in6 *a6 = (struct sockaddr_in6 *)ss;
		static const unsigned char z[16];
		if (!memcmp(&a6->sin6_addr, z, 16)) ((unsigned char *)&a6->sin6_addr)[15] = 1;   /* any -> ::1 */
		al = sizeof *a6;
	} else {
		struct sockaddr_in *a = (struct sockaddr_in *)ss;
		if (a->sin_addr.s_addr == 0) a->sin_addr.s_addr = htonl(0x7f000001);
		fam = AF_INET; al = sizeof *a;
	}
	int w = socket(fam, SOCK_STREAM, 0);
	if (w >= 0) { connect(w, sa, al); close(w); }
	return 1;
}
/* A datagram socket in headers mode whose reader thread sits in a read: send
 * the socket an empty datagram from itself, which is the only thing that ends
 * the read (h9 does not interrupt it, and there is no conversation to hang
 * up). The reader has been told to stop and exits when the read returns. */
static void udp_peer_of(const struct sockaddr *sa, unsigned char ip[16], unsigned short *port);
static void udp_self_wake(ns_ent *e, int fd) {
	unsigned char ss[64], pkt[52]; socklen_t al = sizeof ss;
	unsigned short port = 0;
	memset(ss, 0, sizeof ss); memset(pkt, 0, sizeof pkt);
	if (read_endpoint(e, "local", ss, &al) != 0) return;
	udp_peer_of((struct sockaddr *)ss, pkt, &port);
	if (!port) return;
	pkt[48] = (unsigned char)(port >> 8); pkt[49] = (unsigned char)(port & 0xff);
	static const unsigned char z[16];
	int v4any = !memcmp(pkt, z, 10) && pkt[10] == 0xff && pkt[11] == 0xff && !memcmp(pkt + 12, z, 4);
	if (!memcmp(pkt, z, 16) || v4any) {            /* bound to any address: by loopback, either family */
		memset(pkt, 0, 16); pkt[10] = pkt[11] = 0xff; pkt[12] = 127; pkt[15] = 1;
		if (n9_pwrite(fd, pkt, sizeof pkt, -1) >= 0) return;
		memset(pkt, 0, 16); pkt[15] = 1;
	}
	n9_pwrite(fd, pkt, sizeof pkt, -1);
}
void cc9_net_onclose(int fd) {
	int ctl = -1;
	n9_semacquire(&ns_lock, 1);
	ns_ent *e = ns_find(fd);
	int live = 0;
	if (e && e->acc == 1) {
		/* A listener with an acceptor thread: the thread is (usually) asleep in
		 * the open of /net/tcp/N/listen, which nothing but an incoming call
		 * ends. So place one: dial our own port. The acceptor sees lclosing,
		 * drops the call and exits; only then is the entry free to reuse. */
		e->lclosing = 1;
		n9_semrelease(&ns_lock, 1);
		n9_semrelease(&e->lsem, 1);                    /* if it is waiting for a taker instead */
		int woke = 0;
		if (ns_self_dial(e)) {
			extern int n9_tsemacquire(int *, long);
			woke = n9_tsemacquire(&e->ldone, 3000) == 1;
		}
		if (!woke) {                                   /* never woke: retire the entry, don't reuse it under the thread */
			n9_semacquire(&ns_lock, 1);
			ctl = e->ctl; e->fd = -2;
			n9_semrelease(&ns_lock, 1);
			if (ctl >= 0) n9_close(ctl);
			return;
		}
		n9_semacquire(&ns_lock, 1);
		if (e->lpend >= 0) { n9_close(e->lpend); e->lpend = -1; }
	}
	if (e) {
		ctl = e->ctl; live = e->state == 3 || e->state == 4; e->fd = -1;
		/* a dup() of this socket is still open: the conversation is its now */
		for (int i = 0; live && i < NS_MAX; i++)
			if (ns_tab[i].fd >= 0 && &ns_tab[i] != e && ns_tab[i].state == e->state &&
			    ns_tab[i].type == e->type && ns_tab[i].conn == e->conn) live = 0;
	}
	n9_semrelease(&ns_lock, 1);
	if (e && live && e->state == 4) {              /* headers mode: no conversation to hang up */
		extern int cc9_poll_reader_stuck(int);
		if (cc9_poll_reader_stuck(fd)) udp_self_wake(e, fd);
		live = 0;
	}
	/* A socket that was ever polled or given a timeout has a poll-layer reader
	 * thread parked in pread() on a private dup of the data file. Closing the
	 * app's fd leaves that dup open, so the conversation stays up: the peer
	 * never sees EOF (an HTTP client waiting for the server's close hung for
	 * ever) and the reader never wakes. Tear the conversation down explicitly:
	 * 9front's "hangup", or h9's "shutdown rdwr" where hangup is not a ctl
	 * message. Only when the reader exists in THIS process, so a forked child
	 * closing its copy of a parent's socket does not cut the parent off. */
	{ extern int cc9_poll_reader_stuck(int);
	  if (ctl >= 0 && live && cc9_poll_reader_stuck(fd))
		if (n9_pwrite(ctl, "hangup", 6, -1) < 0) n9_pwrite(ctl, "shutdown rdwr", 13, -1); }
	if (ctl >= 0) n9_close(ctl);
}

/* dup() / fcntl(F_DUPFD) of a socket: the new descriptor is a socket too.
 * It used not to be: only the data file was duplicated, the table knew
 * nothing of the new number, and every socket call on it failed ENOTSOCK
 * (socket.dup(), and so socket.socket(fileno=os.dup(...))). The copy gets
 * its own duplicate of the ctl file, so either descriptor can be closed
 * first; cc9_net_onclose leaves the conversation up while a copy remains.
 * A listener's copy starts without an acceptor thread and gets one of its
 * own if it is polled. dup2() onto a chosen number is not covered: it is
 * what a child does between fork and exec, where opening another descriptor
 * (the ctl copy) would land on a number the caller is about to use. */
void cc9_net_carry_dup(int o, int n) {
	if (o == n || n < 0) return;
	n9_semacquire(&ns_lock, 1);
	ns_ent *e = ns_inited ? ns_find(o) : 0;
	ns_ent *ne = 0;
	if (e) {
		ns_ent *old = ns_find(n);
		if (old) old->fd = -1;                 /* n was closed behind the table's back */
		for (int i = 0; i < NS_MAX; i++)
			if (ns_tab[i].fd == -1) { ne = &ns_tab[i]; break; }
		if (ne) {
			*ne = *e;
			ne->fd = n; ns_mark(n);
			ne->acc = 0; ne->lpend = -1; ne->lclosing = 0;
			ne->lsem = ne->lready = ne->ldone = 0; ne->rdblk = 0;
			ne->ctl = -1;
		}
	}
	int ctl = e ? e->ctl : -1;
	n9_semrelease(&ns_lock, 1);
	if (ne && ctl >= 0) {
		int c = (int)n9_dup(ctl, -1);
		n9_semacquire(&ns_lock, 1);
		if (ne->fd == n) ne->ctl = c; else if (c >= 0) { n9_close(c); }
		n9_semrelease(&ns_lock, 1);
	}
}

/* socketpair: a Plan 9 pipe is full-duplex, exactly a connected SOCK_STREAM
 * pair. Both ends go in the socket table (state 5) so the socket calls that
 * only inspect the fd (getsockname, getsockopt SO_TYPE/SO_ERROR, shutdown)
 * answer instead of failing ENOTSOCK. */
#define NS_PAIR 5
int socketpair(int af, int type, int proto, int sv[2]) {
	(void)af; (void)proto;
	extern int pipe2(int[2], int);
	if (pipe2(sv, type & (0x1000|0x2000) /*SOCK_NONBLOCK|SOCK_CLOEXEC*/) < 0) return -1;
	for (int i = 0; i < 2; i++) {
		ns_ent *e = ns_new(sv[i]);
		if (!e) { close(sv[0]); close(sv[1]); errno = EMFILE; return -1; }
		e->type = type & 0xf;
		e->state = NS_PAIR;
	}
	return 0;
}
/* fork() holds ns_lock across rfork (see cc9_malloc_fork in n9libc.c). */
void cc9_net_fork(int phase) {
	if (phase == 0) n9_semacquire(&ns_lock, 1);
	else if (phase == 1) n9_semrelease(&ns_lock, 1);
	else {
		ns_lock = 1;
		/* the child has none of the parent's acceptor threads */
		if (ns_inited) for (int i = 0; i < NS_MAX; i++) {
			if (ns_tab[i].fd == -2) ns_tab[i].fd = -1;
			/* Only a slot in use holds a pending connection. A never-used slot's
			 * lpend was 0, and closing that closed the forked child's stdin (the
			 * first fork after the first socket), which went unseen for as long
			 * as the cached clock fd happened to take number 0 afterwards. */
			if (ns_tab[i].fd >= 0 && ns_tab[i].lpend >= 0) n9_close(ns_tab[i].lpend);
			ns_tab[i].lpend = -1; ns_tab[i].acc = 0; ns_tab[i].lclosing = 0;
			ns_tab[i].lsem = ns_tab[i].lready = ns_tab[i].ldone = 0;
		}
	}
}
/* 1 if fd is a connected /net stream socket (fs.c read() hands those to the poll layer) */
int cc9_net_stream_connected(int fd) {
	if (!ns_inited) return 0;
	ns_ent *e = ns_get(fd);
	return e && e->type == SOCK_STREAM && e->state == 3;
}
/* 1 if fd is a /net socket (not a socketpair pipe): write() keeps ECONNRESET for those. */
int cc9_net_isdgram(int fd) {
	ns_ent *e = ns_get(fd);
	return e && e->type == SOCK_DGRAM && e->state != NS_PAIR;
}
int cc9_net_issock(int fd) {
	ns_ent *e = ns_get(fd);
	return e && e->state != NS_PAIR;
}
static int pair_name(struct sockaddr *sa, socklen_t *salen) {
	if (sa && salen) {
		unsigned short fam = AF_UNIX;
		if (*salen >= sizeof fam) memcpy(sa, &fam, sizeof fam);
		*salen = sizeof fam;
	}
	return 0;
}

static const char *ns_proto(const ns_ent *e) {
	return e->type == SOCK_DGRAM ? "udp" : "tcp";
}

/* read the decimal conn number a fresh clone ctl reports */
static int read_conn_number(int fd) {
	char buf[64];
	long n = n9_pread(fd, buf, sizeof buf - 1, 0);
	if (n <= 0) return -1;
	buf[n] = 0;
	int num = -1;
	for (char *p = buf; *p; p++)
		if (*p >= '0' && *p <= '9') { num = atoi(p); break; }
	return num;
}

/* `dflt` is the errno for an errstr this build doesn't recognise. It must be per
 * call site: cc9_errno_from_errstr()'s own default is ENOENT, which is right for
 * a failed open and useless for a failed connect. */
static int ctl_write(int fd, const char *msg, int dflt) {
	long n = n9_pwrite(fd, msg, (long)strlen(msg), -1);
	if (n < 0) { errno = cc9_errno_from_errstr_or(dflt); return -1; }
	return 0;
}

/* The ctl fd: the caller's fd IS the clone ctl until connect()/bind() swaps the
 * data file onto that number and parks ctl aside. */
static int ns_ctl(const ns_ent *e, int fd) { return e->ctl >= 0 ? e->ctl : fd; }

/* 9front's tcpctl (sys/src/9/ip/tcp.c) takes "keepalive [ms]" — but tcpstartka
 * refuses unless the conn is Established, so a pre-connect request is held in
 * ka_on/ka_ms and issued by connect(). */
static int ka_apply(ns_ent *e, int fd) {
	char msg[32];
	if (e->ka_ms > 0) snprintf(msg, sizeof msg, "keepalive %d", e->ka_ms);
	else snprintf(msg, sizeof msg, "keepalive");
	return ctl_write(ns_ctl(e, fd), msg, EIO);
}

static void addr_to_str(const void *sa, char *out, unsigned long cap) {
	const struct sockaddr *s = sa;
	if (s->sa_family == AF_INET6) {
		const struct sockaddr_in6 *a = sa;
		char ip[INET6_ADDRSTRLEN];
		inet_ntop(AF_INET6, &a->sin6_addr, ip, sizeof ip);
		snprintf(out, cap, "%s!%d", ip, ntohs(a->sin6_port));
	} else {
		const struct sockaddr_in *a = sa;
		char ip[INET_ADDRSTRLEN];
		inet_ntop(AF_INET, &a->sin_addr, ip, sizeof ip);
		snprintf(out, cap, "%s!%d", ip, ntohs(a->sin_port));
	}
}

/* parse "ip!port" into a sockaddr; returns length or 0 */
static socklen_t str_to_addr(const char *s, void *out) {
	char ip[64];
	const char *bang = strrchr(s, '!');
	if (!bang || (unsigned long)(bang - s) >= sizeof ip) return 0;
	memcpy(ip, s, bang - s);
	ip[bang - s] = 0;
	int port = atoi(bang + 1);
	struct in_addr a4;
	if (inet_pton(AF_INET, ip, &a4) == 1) {
		struct sockaddr_in *sa = out;
		memset(sa, 0, sizeof *sa);
		sa->sin_family = AF_INET;
		sa->sin_port = htons((unsigned short)port);
		sa->sin_addr = a4;
		return sizeof *sa;
	}
	struct in6_addr a6;
	if (inet_pton(AF_INET6, ip, &a6) == 1) {
		struct sockaddr_in6 *sa = out;
		memset(sa, 0, sizeof *sa);
		sa->sin6_family = AF_INET6;
		sa->sin6_port = htons((unsigned short)port);
		sa->sin6_addr = a6;
		return sizeof *sa;
	}
	return 0;
}

int socket(int af, int type, int proto) {
	(void)proto;
	if (af != AF_INET && af != AF_INET6) { errno = EAFNOSUPPORT; return -1; }
	int tflags = type & (0x1000 | 0x2000);   /* SOCK_NONBLOCK | SOCK_CLOEXEC: applied below */
	type &= 0xf;
	if (type != SOCK_STREAM && type != SOCK_DGRAM) { errno = EPROTONOSUPPORT; return -1; }
	char path[32];
	snprintf(path, sizeof path, "/net/%s/clone", type == SOCK_DGRAM ? "udp" : "tcp");
	long fd = n9_open(path, O_RDWR);
	if (fd < 0) { errno = cc9_errno_from_errstr(); return -1; }
	int conn = read_conn_number((int)fd);
	if (conn < 0) { n9_close((int)fd); errno = EIO; return -1; }
	ns_ent *e = ns_new((int)fd);
	if (!e) { n9_close((int)fd); errno = EMFILE; return -1; }
	e->conn = conn;
	e->type = type;
	e->af6 = af == AF_INET6;
	/* These two used to be dropped: a socket asked for with SOCK_CLOEXEC (every
	 * socket Python makes) was inherited by exec'd children, and one asked for
	 * with SOCK_NONBLOCK blocked. */
	if (tflags & 0x1000) fcntl((int)fd, F_SETFL, O_NONBLOCK);
	if (tflags & 0x2000) fcntl((int)fd, F_SETFD, FD_CLOEXEC);
	return (int)fd;
}

/* swap the caller-visible fd over to the conn's data file, park ctl aside */
static int swap_in_data(ns_ent *e, int fd) {
	char path[48];
	snprintf(path, sizeof path, "/net/%s/%d/data", ns_proto(e), e->conn);
	long data = n9_open(path, O_RDWR);
	if (data < 0) { errno = cc9_errno_from_errstr(); return -1; }
	long ctl = n9_dup(fd, -1);
	if (ctl < 0) { n9_close((int)data); errno = EMFILE; return -1; }
	if (n9_dup((int)data, fd) < 0) {
		n9_close((int)data); n9_close((int)ctl);
		errno = EMFILE;
		return -1;
	}
	n9_close((int)data);
	e->ctl = (int)ctl;
	return 0;
}

/* A sockaddr as a Udphdr has it: 16 bytes (IPv4 as ::ffff:a.b.c.d), and the port. */
static void udp_peer_of(const struct sockaddr *sa, unsigned char ip[16], unsigned short *port) {
	memset(ip, 0, 16);
	if (sa->sa_family == AF_INET6) {
		const struct sockaddr_in6 *a6 = (const struct sockaddr_in6 *)sa;
		memcpy(ip, &a6->sin6_addr, 16);
		*port = ntohs(a6->sin6_port);
	} else {
		const struct sockaddr_in *a = (const struct sockaddr_in *)sa;
		ip[10] = ip[11] = 0xff;
		memcpy(ip + 12, &a->sin_addr.s_addr, 4);
		*port = ntohs(a->sin_port);
	}
}
/* A connection to a listener in this process is known to that listener by the
 * time connect() returns on a POSIX system: its next poll says "readable". Here
 * the listener's acceptor thread has to come back from the kernel with the call
 * first, a moment later, and a program that connects and at once closes or
 * polls its own server (asyncio's tests do) found no call there. So wait for
 * the acceptor to have it. Bounded: a listener shared with another process may
 * lose the call to that process's acceptor. */
static void ns_local_accepted(const struct sockaddr *sa) {
	extern long n9_sleep(long);
	int port;
	if (sa->sa_family == AF_INET6) {
		const struct sockaddr_in6 *a = (const void *)sa;
		static const unsigned char lo6[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
		if (memcmp(&a->sin6_addr, lo6, 16)) return;
		port = ntohs(a->sin6_port);
	} else {
		const struct sockaddr_in *a = (const void *)sa;
		if ((ntohl(a->sin_addr.s_addr) >> 24) != 127) return;
		port = ntohs(a->sin_port);
	}
	for (int i = 0; i < NS_MAX; i++) {
		ns_ent *l = &ns_tab[i];
		if (l->fd < 0 || l->state != 2 || l->type != SOCK_STREAM || l->acc != 1 || l->lclosing) continue;
		if (!l->lport) {
			unsigned char ss[64]; socklen_t al = sizeof ss;
			memset(ss, 0, sizeof ss);
			if (read_endpoint(l, "local", ss, &al) != 0) continue;
			l->lport = ((struct sockaddr *)ss)->sa_family == AF_INET6 ? ntohs(((struct sockaddr_in6 *)ss)->sin6_port) : ntohs(((struct sockaddr_in *)ss)->sin_port);
		}
		if (l->lport != port) continue;
		for (int k = 0; k < 110 && l->lpend < 0 && l->acc == 1 && !l->lclosing; k++) n9_sleep(k < 100 ? 0 : 1);
		return;
	}
}

int connect(int fd, const struct sockaddr *sa, socklen_t len) {
	(void)len;
	ns_ent *e = ns_get(fd);
	if (!e) { errno = ns_nosock(fd); return -1; }
	if (e->state == 3) { errno = EISCONN; return -1; }
	if (e->state == 4) {
		/* A datagram socket that is already bound (so in headers mode, where
		 * /net has no "connect"): connect() only names the peer. send() goes
		 * to it, recv() takes datagrams from it alone, getpeername() reports
		 * it, and AF_UNSPEC dissolves it. */
		if (!sa || sa->sa_family == AF_UNSPEC) { e->has_peer = 0; return 0; }
		udp_peer_of(sa, e->peer, &e->peer_port);
		e->has_peer = 1;
		return 0;
	}
	char addr[80], msg[96];
	addr_to_str(sa, addr, sizeof addr);
	if (e->state == 1 && e->type == SOCK_STREAM && e->bind_port)   /* bound: leave from that port */
		snprintf(msg, sizeof msg, "connect %s %d", addr, e->bind_port);
	else
		snprintf(msg, sizeof msg, "connect %s", addr);
	/* The ctl write is where the connect result arrives: connectctlmsg (devip.c)
	 * sleeps until the conv leaves Connecting, then errors with the conv's cerr
	 * ("connection refused", "connection timed out", an ICMP "host unreachable"
	 * …). Latch it — SO_ERROR is the only way a non-blocking caller can ever get
	 * it back, and reporting 0 there tells the app a refused connect CONNECTED. */
	if (ctl_write(fd, msg, ECONNREFUSED) < 0) { e->err = errno; return -1; }
	if (swap_in_data(e, fd) < 0) { e->err = errno; return -1; }
	e->state = 3;
	ns_local_accepted(sa);
	/* Now Established (the ctl write above waited for it), so a keepalive held
	 * by setsockopt applies here. It can only fail if the peer already tore the
	 * conn down, in which case keepalive is moot. */
	if (e->ka_on) ka_apply(e, fd);
	return 0;
}

/* ---- what bind() means for a stream socket ----
 * POSIX bind() gives the socket its port at once: getsockname() reports it, a
 * second bind to it fails with EADDRINUSE, a connect() from the socket leaves
 * from it, and (on Linux, which programs are written against) a connect TO it
 * is refused until listen(). /net has one message that takes a port and starts
 * listening on it, "announce". This layer used to send it at the first
 * getsockname(), so a bound socket accepted connections it would never
 * answer (a client "connected" and then waited for ever), a port in use was
 * not noticed until listen(), and a source port was ignored by connect().
 *
 * Now bind() tries the port in a second, throwaway conversation: it announces
 * there (which fails if the port is taken) and closes the conversation at
 * once, so nothing listens. The port is then only remembered, here: listen() announces it for
 * real, and connect() passes it as the local port. Other sockets of this
 * process see it as taken (bind_taken); another process could take it between
 * bind() and listen(), and then listen() fails with EADDRINUSE. */
static int bind_taken(ns_ent *me, int port) {
	for (int i = 0; i < NS_MAX; i++) {
		ns_ent *o = &ns_tab[i];
		if (o == me || o->fd < 0 || o->type != SOCK_STREAM || o->bind_port != port) continue;
		if (o->state == 2) return 1;
		if (o->state == 1 && !(o->optbits & me->optbits & 3)) return 1;   /* both SO_REUSEADDR or both SO_REUSEPORT: allowed */
	}
	return 0;
}
/* Port 0 asks for any free port. The host would pick one for "announce *!0",
 * but it hands them out in order, so two processes that bind at the same
 * moment are each given the number the other has just released, and the
 * second listen() fails. So the candidates are drawn at random from the
 * dynamic range, and the announce only says whether one is free. */
static int bind_probe(ns_ent *e, int want) {
	extern unsigned int arc4random(void);
	int err = EADDRINUSE;
	for (int tries = 0; tries < (want ? 1 : 32); tries++) {
		int cand = want ? want : 49152 + (int)(arc4random() % 16384u);
		if (bind_taken(e, cand)) continue;
		long c = n9_open("/net/tcp/clone", O_RDWR);
		if (c < 0) { err = cc9_errno_from_errstr(); break; }
		char msg[64];
		snprintf(msg, sizeof msg, "announce *!%d", cand);
		long w = n9_pwrite((int)c, msg, (long)strlen(msg), -1);
		if (w < 0) err = cc9_errno_from_errstr_or(EADDRINUSE);
		n9_close((int)c);                        /* nothing listens: the port is only remembered */
		if (w >= 0) return cand;
		if (err != EADDRINUSE) break;            /* not allowed, or /net is gone: no other port will do */
	}
	errno = err;
	return -1;
}
int bind(int fd, const struct sockaddr *sa, socklen_t len) {
	(void)len;
	ns_ent *e = ns_get(fd);
	if (!e) { errno = ns_nosock(fd); return -1; }
	const struct sockaddr_in *a = (const struct sockaddr_in *)sa;
	if (e->type == SOCK_STREAM) {
		if (e->state != 0) { errno = EINVAL; return -1; }    /* already bound or in use */
		int port = bind_probe(e, ntohs(a->sin_port));
		if (port < 0) return -1;
		e->bind_port = (unsigned short)port;
		e->bind_ip = (a->sin_family == AF_INET) ? a->sin_addr.s_addr : 0;
		/* keep the address: listen() announces on it, so a socket bound to
		 * loopback is not reachable from outside, and getsockname() reports
		 * it (an IPv6 socket bound to ::1 used to report "::") */
		e->bind_addr[0] = 0;
		if (a->sin_family == AF_INET6) {
			const struct sockaddr_in6 *a6 = (const struct sockaddr_in6 *)sa;
			static const unsigned char zero16[16];
			if (memcmp(&a6->sin6_addr, zero16, 16) != 0) inet_ntop(AF_INET6, &a6->sin6_addr, e->bind_addr, sizeof e->bind_addr);
		} else if (a->sin_addr.s_addr != 0)
			inet_ntop(AF_INET, &a->sin_addr, e->bind_addr, sizeof e->bind_addr);
		e->state = 1;
		return 0;
	}
	e->bind_port = ntohs(a->sin_port);
	e->bind_ip = (a->sin_family == AF_INET) ? a->sin_addr.s_addr : 0;
	e->state = 1;
	if (e->type == SOCK_DGRAM) {
		/* UDP binds for real now: announce + headers mode */
		/* ...on the address given, so a socket bound to loopback is not
		 * reachable from outside and getsockname() reports it */
		char msg[112], at[64];
		at[0] = '*'; at[1] = 0;
		if (a->sin_family == AF_INET6) {
			const struct sockaddr_in6 *a6 = (const struct sockaddr_in6 *)sa;
			static const unsigned char zero16[16];
			if (memcmp(&a6->sin6_addr, zero16, 16) != 0) inet_ntop(AF_INET6, &a6->sin6_addr, at, sizeof at);
			e->bind_port = ntohs(a6->sin6_port);
		} else if (a->sin_addr.s_addr != 0)
			inet_ntop(AF_INET, &a->sin_addr, at, sizeof at);
		snprintf(msg, sizeof msg, "announce %s!%d", at, e->bind_port);
		if (ctl_write(fd, msg, EADDRINUSE) < 0) return -1;
		if (ctl_write(fd, "headers", EIO) < 0) return -1;
		if (swap_in_data(e, fd) < 0) return -1;
		e->state = 4;
	}
	return 0;
}

int listen(int fd, int backlog) {
	(void)backlog;
	ns_ent *e = ns_get(fd);
	if (!e) { errno = ns_nosock(fd); return -1; }
	/* getsockname() may already have announced this socket (see there): /net
	 * rejects a second announce, so listen() must be idempotent about it. */
	if (e->state >= 2) return 0;
	char msg[96];
	snprintf(msg, sizeof msg, "announce %s!%d", e->state == 1 && e->bind_addr[0] ? e->bind_addr : "*", e->bind_port);
	if (ctl_write(fd, msg, EADDRINUSE) < 0) { errno = EADDRINUSE; return -1; }
	e->state = 2;
	return 0;
}

int accept4(int fd, struct sockaddr *sa, socklen_t *salen, int flags) {
	extern int accept(int, struct sockaddr *, socklen_t *);
	extern int fcntl(int, int, ...);
	int nfd = accept(fd, sa, salen);
	if (nfd >= 0 && flags) {
		if (flags & 0x1000 /*SOCK_NONBLOCK == O_NONBLOCK here*/)
			fcntl(nfd, 4 /*F_SETFL*/, 0x1000);
		if (flags & 0x2000 /*SOCK_CLOEXEC*/)
			fcntl(nfd, 2 /*F_SETFD*/, 1 /*FD_CLOEXEC*/);
	}
	return nfd;
}

/* ---- listeners under poll ----
 * A call arrives on Plan 9 as the return of a blocking open of
 * /net/tcp/N/listen; there is nothing to poll. The poll layer used to put its
 * reader thread on the listener's fd, which is the conversation's ctl file and
 * always has bytes to read, so poll/select reported every listener readable at
 * all times and the accept() that followed blocked for ever (socketserver's
 * serve_forever could not be shut down; asyncio's accept loop froze the event
 * loop, since a non-blocking accept blocked too).
 *
 * So a listener that is polled or made non-blocking gets an acceptor thread,
 * which sits in that open and parks each call's fd in lpend. poll reports the
 * listener readable exactly while a call is parked; accept() takes it, or fails
 * EAGAIN on a non-blocking socket with none. One call is taken ahead at a time;
 * the rest wait in the /net backlog. */
extern int cc9_poll_wowned(int);
extern void cc9_poll_wake_all(void);
extern int pthread_create(unsigned long *, const void *, void *(*)(void *), void *);
extern int pthread_detach(unsigned long);
static void *ns_acceptor(void *arg) {
	ns_ent *e = arg;
	char path[48];
	snprintf(path, sizeof path, "/net/%s/%d/listen", ns_proto(e), e->conn);
	for (;;) {
		long lfd = e->lclosing ? -1 : n9_open(path, O_RDWR);   /* blocks until a caller arrives */
		if (e->lclosing || lfd < 0) { if (lfd >= 0) n9_close((int)lfd); break; }
		n9_semacquire(&ns_lock, 1);
		e->lpend = (int)lfd;
		n9_semrelease(&ns_lock, 1);
		n9_semrelease(&e->lready, 1);
		cc9_poll_wake_all();
		n9_semacquire(&e->lsem, 1);                             /* until accept() takes it (or close) */
	}
	e->acc = 2;
	n9_semrelease(&e->lready, 1);                               /* a blocked accept() must notice */
	cc9_poll_wake_all();
	n9_semrelease(&e->ldone, 1);
	return 0;
}
static void ns_start_acceptor(ns_ent *e) {
	n9_semacquire(&ns_lock, 1);
	int start = e->acc == 0;
	if (start) e->acc = 1;
	n9_semrelease(&ns_lock, 1);
	if (!start) return;
	unsigned long t;
	if (pthread_create(&t, 0, ns_acceptor, e) == 0) pthread_detach(t);
	else e->acc = 0;
}
/* poll(): -1 = fd is not a listening socket; else whether a call is waiting. */
int cc9_net_listen_poll(int fd) {
	ns_ent *e = ns_get(fd);
	if (!e || e->state != 2 || e->type != SOCK_STREAM) return -1;
	ns_start_acceptor(e);
	return e->lpend >= 0 || e->acc != 1;        /* a dead acceptor reads as ready: accept() reports the error */
}

int accept(int fd, struct sockaddr *sa, socklen_t *salen) {
	ns_ent *e = ns_get(fd);
	if (!e || e->state != 2) { errno = e ? EINVAL : ENOTSOCK; return -1; }
	char path[48];
	long lfd = -1;
	int nb = cc9_poll_wowned(fd);
	/* Always through the acceptor thread. The caller used to sit in the open
	 * of the listen file itself when the socket was blocking, and under h9
	 * neither a note nor ctl "kill" ends a proc there: a signal could not
	 * interrupt accept(), and a process that exited with a thread in accept()
	 * left that thread behind, holding every fd open. The acceptor is woken
	 * at close and at exit by a call to its own port (cc9_net_exit). */
	ns_start_acceptor(e);
	if (e->acc == 1) {
		for (;;) {
			n9_semacquire(&ns_lock, 1);
			lfd = e->lpend; e->lpend = -1;
			n9_semrelease(&ns_lock, 1);
			if (lfd >= 0) { n9_semrelease(&e->lsem, 1); break; }   /* acceptor: go and listen again */
			if (e->acc != 1) { errno = EINVAL; return -1; }        /* listener torn down under us */
			if (nb) { errno = EAGAIN; return -1; }
			{ extern long n9raw_semacquire(int *, int);
			  extern volatile unsigned cc9_sig_gen;
			  unsigned gen = cc9_sig_gen;
			  while (n9raw_semacquire(&e->lready, 1) < 0)   /* a note: EINTR if a signal handler ran */
				if (cc9_sig_gen != gen) { errno = EINTR; return -1; } }
		}
	} else {
		snprintf(path, sizeof path, "/net/%s/%d/listen", ns_proto(e), e->conn);
		lfd = n9_open(path, O_RDWR);   /* blocks until a caller arrives */
		if (lfd < 0) { errno = cc9_errno_from_errstr(); return -1; }
	}
	int newconn = read_conn_number((int)lfd);
	if (newconn < 0) { n9_close((int)lfd); errno = EIO; return -1; }
	snprintf(path, sizeof path, "/net/%s/%d/data", ns_proto(e), newconn);
	long data = n9_open(path, O_RDWR);
	if (data < 0) { n9_close((int)lfd); errno = cc9_errno_from_errstr(); return -1; }
	ns_ent *ne = ns_new((int)data);
	if (!ne) { n9_close((int)lfd); n9_close((int)data); errno = EMFILE; return -1; }
	ne->conn = newconn;
	ne->type = e->type;
	ne->af6 = e->af6;
	ne->state = 3;
	ne->ctl = (int)lfd;   /* the listen fd IS the new conn's ctl */
	if (sa && salen) {
		getpeername((int)data, sa, salen);
	}
	return (int)data;
}

static int read_endpoint(ns_ent *e, const char *which, void *sa, socklen_t *salen) {
	char path[48], buf[128];
	snprintf(path, sizeof path, "/net/%s/%d/%s", ns_proto(e), e->conn, which);
	long fd = n9_open(path, O_RDONLY);
	if (fd < 0) { errno = cc9_errno_from_errstr(); return -1; }
	long n = n9_pread((int)fd, buf, sizeof buf - 1, 0);
	n9_close((int)fd);
	if (n <= 0) { errno = EIO; return -1; }
	buf[n] = 0;
	char *sp = strchr(buf, ' ');
	if (sp) *sp = 0;
	char *nl = strchr(buf, '\n');
	if (nl) *nl = 0;
	struct sockaddr_storage tmp;
	socklen_t l = str_to_addr(buf, &tmp);
	if (!l) { errno = EIO; return -1; }
	/* /net prints every address in IPv6 form when it can ("::!80" for an
	 * unbound listener, "::ffff:1.2.3.4!80" on some stacks). An AF_INET socket
	 * must still get a sockaddr_in back: the caller's buffer is that size, and
	 * a truncated sockaddr_in6 reads as garbage (Python's getsockname() gave a
	 * 4-tuple of noise, so no socketserver-based server could be reached). */
	if (!e->af6 && ((struct sockaddr *)&tmp)->sa_family == AF_INET6) {
		struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&tmp;
		const unsigned char *b = (const unsigned char *)&s6->sin6_addr;
		struct sockaddr_in a;
		int i, zero10 = 1;
		for (i = 0; i < 10; i++) if (b[i]) zero10 = 0;
		memset(&a, 0, sizeof a);
		a.sin_family = AF_INET;
		a.sin_port = s6->sin6_port;
		if (zero10 && b[10] == 0xff && b[11] == 0xff) memcpy(&a.sin_addr.s_addr, b + 12, 4);   /* v4-mapped */
		else if (which[0] == 'l') a.sin_addr.s_addr = e->bind_ip;                            /* "::": what bind() asked for */
		memset(&tmp, 0, sizeof tmp);
		memcpy(&tmp, &a, sizeof a);
		l = sizeof a;
	}
	if (sa && salen) {
		socklen_t c = *salen < l ? *salen : l;
		memcpy(sa, &tmp, c);
		*salen = l;
	}
	return 0;
}

int getsockname(int fd, struct sockaddr *sa, socklen_t *salen) {
	ns_ent *e = ns_get(fd);
	if (!e) { errno = ns_nosock(fd); return -1; }
	if (e->state == NS_PAIR) return pair_name(sa, salen);
	/* A TCP socket bound to port 0 has no port until /net announces it, and cc9
	 * defers the announce to listen(). POSIX says bind() ASSIGNS the port, so a
	 * getsockname() before listen() must already report it — and that is exactly
	 * what servers do: Python's socketserver.TCPServer.server_bind() records
	 * `self.server_address = self.socket.getsockname()` between bind() and
	 * listen(). Reporting the intent there handed it port 0, so the server
	 * advertised port 0 and nothing could ever reach it. (This is what made
	 * Ladybird's HTTP test fixture unreachable: it accepted connections on its
	 * real port but published 0, so every [LoadFromHttpServer] test hung.)
	 *
	 * So announce on demand: the first getsockname() on a bound-but-unannounced
	 * stream socket performs the announce, after which the real address is read
	 * from /net like any other. listen() below is idempotent about this. */
	/* (Superseded: bind() now learns the port itself, see "what bind() means",
	 * so a bound socket has its number without listening.) */
	if (e->state == 1 && e->type == SOCK_STREAM) {   /* bound: the address and port bind() settled on */
		char txt[80]; unsigned char out[64];
		snprintf(txt, sizeof txt, "%s!%d", e->bind_addr[0] ? e->bind_addr : (e->af6 ? "::" : "0.0.0.0"), e->bind_port);
		socklen_t n = str_to_addr(txt, out);
		if (n) {
			socklen_t c = *salen < n ? *salen : n;
			memcpy(sa, out, c);
			*salen = n;
			return 0;
		}
	}
	if (e->state < 2) {   /* not announced yet: report what bind() got */
		struct sockaddr_in a;
		memset(&a, 0, sizeof a);
		a.sin_family = AF_INET;
		a.sin_port = htons(e->bind_port);
		a.sin_addr.s_addr = e->bind_ip;
		socklen_t c = *salen < sizeof a ? *salen : (socklen_t)sizeof a;
		memcpy(sa, &a, c);
		*salen = sizeof a;
		return 0;
	}
	return read_endpoint(e, "local", sa, salen);
}

/* A Udphdr address as the socket's family reports it. */
static void udp_addr_out(const ns_ent *e, const unsigned char ip[16], unsigned short port, void *sa, socklen_t *salen) {
	if (!sa || !salen) return;
	if (e->af6) {
		struct sockaddr_in6 a6;
		memset(&a6, 0, sizeof a6);
		a6.sin6_family = AF_INET6;
		memcpy(&a6.sin6_addr, ip, 16);
		a6.sin6_port = htons(port);
		socklen_t c = *salen < sizeof a6 ? *salen : (socklen_t)sizeof a6;
		memcpy(sa, &a6, c);
		*salen = sizeof a6;
	} else {
		struct sockaddr_in a;
		memset(&a, 0, sizeof a);
		a.sin_family = AF_INET;
		memcpy(&a.sin_addr.s_addr, ip + 12, 4);   /* v4-mapped tail */
		a.sin_port = htons(port);
		socklen_t c = *salen < sizeof a ? *salen : (socklen_t)sizeof a;
		memcpy(sa, &a, c);
		*salen = sizeof a;
	}
}
int getpeername(int fd, struct sockaddr *sa, socklen_t *salen) {
	ns_ent *e = ns_get(fd);
	if (!e) { errno = ns_nosock(fd); return -1; }
	if (e->state == NS_PAIR) return pair_name(sa, salen);
	if (e->state == 4 && e->has_peer) { udp_addr_out(e, e->peer, e->peer_port, sa, salen); return 0; }
	if (e->state != 3) { errno = ENOTCONN; return -1; }
	return read_endpoint(e, "remote", sa, salen);
}

int shutdown(int fd, int how) {
	ns_ent *e = ns_get(fd);
	if (!e) { errno = ns_nosock(fd); return -1; }
	/* /net has no half-close: the only teardown is "hangup", which closes BOTH
	 * directions. So (mirroring rust9's net overlay):
	 *  - SHUT_RD: no-op. Hanging up here would also kill the WRITE side and break
	 *    send-then-read-response / TLS close_notify. (Trade-off: shutdown(RD) can no
	 *    longer unblock another thread's blocking read; use a timeout / close.)
	 *  - SHUT_WR / SHUT_RDWR: hangup. Lossy for SHUT_WR (it also stops reads), but
	 *    it's the only way to signal EOF to the peer on /net. */
	if (how == SHUT_RD) return 0;
	if (e->ctl < 0) return 0;
	/* h9's /net has a real half-close ("shutdown wr"), and no "hangup": prefer
	 * it — the peer gets EOF and this side can still read the reply. */
	{ extern void cc9_poll_wflush(int); cc9_poll_wflush(fd); }   /* what write() took goes out first */
	if (how == SHUT_WR && n9_pwrite(e->ctl, "shutdown wr", 11, -1) >= 0) return 0;
	if (n9_pwrite(e->ctl, "hangup", 6, -1) < 0) n9_pwrite(e->ctl, "shutdown rdwr", 13, -1);
	return 0;
}

/* MSG_* on a /net read. /net has neither a peek nor a per-read non-block knob:
 *  - MSG_PEEK:     EOPNOTSUPP. A /net read CONSUMES the bytes; faking a peek would
 *                  silently eat the caller's stream, so refuse honestly instead.
 *  - MSG_WAITALL:  loop until the whole buffer is filled (or EOF/error).
 *  - MSG_DONTWAIT: no true one-shot non-block on /net; the read stays BLOCKING —
 *                  documented, not pretended. Other MSG_* bits are ignored. */
static long net_read_flags(int fd, void *buf, unsigned long n, int flags) {
	if (flags & MSG_PEEK) { extern long cc9_poll_peek(int, void *, long); return cc9_poll_peek(fd, buf, (long)n); }
	if ((flags & MSG_WAITALL) && n) {
		unsigned long got = 0;
		while (got < n) {
			long r = read(fd, (char *)buf + got, n - got);
			if (r < 0) return got ? (long)got : -1;   /* report progress; errno on retry */
			if (r == 0) break;                         /* EOF: short count */
			got += (unsigned long)r;
		}
		return (long)got;
	}
	return read(fd, buf, n);
}

long send(int fd, const void *buf, unsigned long n, int flags) {
	/* /net has no urgent/out-of-band channel, so MSG_OOB can't be honored — refuse
	 * rather than sending it inline as normal data. MSG_NOSIGNAL (Plan 9 write just
	 * errors, no SIGPIPE) and MSG_MORE (a coalescing hint) are safe to ignore;
	 * MSG_DONTWAIT stays blocking (see net_read_flags). */
	if (flags & MSG_OOB) { errno = EOPNOTSUPP; return -1; }
	{ ns_ent *e = ns_get(fd); if (e && e->state == 4) return sendto(fd, buf, n, flags, 0, 0); }   /* a datagram needs its header */
	return write(fd, buf, n);
}

long recv(int fd, void *buf, unsigned long n, int flags) {
	/* A stream socket that is not connected has only its ctl file open, and a
	 * read of that returns the connection's number as text: recv() handed that
	 * back as data (Python's ssl took it for bytes that arrived before the
	 * handshake). POSIX: ENOTCONN. */
	ns_ent *e = ns_get(fd);
	if (e && e->type == SOCK_STREAM && e->state != 3 && e->state != NS_PAIR) { errno = ENOTCONN; return -1; }
	if (e && e->state == 4) return recvfrom(fd, buf, n, flags, 0, 0);   /* a datagram behind its header */
	if (!e) return net_read_flags(fd, buf, n, flags);
	__sync_fetch_and_add(&e->rdblk, 1);            /* see cc9_net_exit */
	long r = net_read_flags(fd, buf, n, flags);
	int en = errno;
	__sync_fetch_and_sub(&e->rdblk, 1);
	errno = en;
	return r;
}

/* The process is about to exit (exit and _exit both, before the threads are
 * killed). A thread that sits in the kernel on a /net file cannot be ended by a
 * note under h9, and a thread left behind keeps the process's fds open, so
 * whoever waits for end of file on one of them (a parent reading our stdout)
 * waits for ever. Get those threads out first:
 *  - an acceptor in the open of a listen file: call our own port, as close does;
 *  - a thread inside recv(), or a poll reader, on a connection: shut the
 *    connection down, as close does. */
void cc9_net_exit(void) {
	extern int n9_tsemacquire(int *, long);
	extern int cc9_poll_reader_stuck(int);
	if (!ns_inited) return;
	for (int i = 0; i < NS_MAX; i++) {
		ns_ent *e = &ns_tab[i];
		if (e->fd < 0) continue;
		if (e->acc == 1) {
			e->lclosing = 1;
			n9_semrelease(&e->lsem, 1);
			for (int tries = 0; tries < 3; tries++) {   /* another process's acceptor may take the call */
				if (!ns_self_dial(e)) break;
				if (n9_tsemacquire(&e->ldone, 200) == 1) break;
			}
		} else if (e->state == 3 && e->ctl >= 0 && (e->rdblk > 0 || cc9_poll_reader_stuck(e->fd))) {
			if (n9_pwrite(e->ctl, "hangup", 6, -1) < 0) n9_pwrite(e->ctl, "shutdown rdwr", 13, -1);
		} else if (e->state == 4 && (e->rdblk > 0 || cc9_poll_reader_stuck(e->fd))) {
			udp_self_wake(e, e->fd);
		}
	}
}

/* ---- socket options ---------------------------------------------------------
 *
 * What /net's ctl files actually accept, read off the 9front kernel source:
 *
 *   devip.c ipwrite/Qctl:  connect announce bind ttl tos ignoreadvice
 *                          addmulti delmulti|remmulti, then the proto's own ctl
 *   tcp.c   tcpctl:        close hangup keepalive [ms] checksum   — and nothing
 *                          else; anything unlisted errors "unknown control
 *                          request", so writing it would fail, not silently work.
 *
 * There is NO "nodelay" verb, because 9front's TCP has no Nagle to switch off:
 * tcpoutput() sends whatever the write queue holds. TCP_NODELAY=1 is therefore
 * already the truth on this stack — accepting it states a fact rather than
 * hiding one. Every other unlisted option fails with ENOPROTOOPT: an option
 * accepted and thrown away (the pthread_attr_setstacksize mistake) turns into a
 * silent misbehaviour thousands of lines from the setsockopt call. */
int setsockopt(int fd, int level, int opt, const void *val, socklen_t len) {
	ns_ent *e = ns_get(fd);
	if (!e) { errno = ns_nosock(fd); return -1; }
	int v = (val && len >= 4) ? *(const int *)val : 0;
	char msg[32];

	if (level == SOL_SOCKET) switch (opt) {
	case SO_KEEPALIVE:
		if (!v) {
			/* tcpctl can start the ka timer but has no verb to stop it. */
			if (e->ka_on && e->state == 3) { errno = ENOPROTOOPT; return -1; }
			e->ka_on = 0;
			return 0;
		}
		e->ka_on = 1;
		return e->state == 3 ? ka_apply(e, fd) : 0;   /* else connect() applies it */
	case SO_REUSEADDR:
	case SO_REUSEPORT:
		/* remembered only so getsockopt() can report what was set */
		if (val && len >= 4) { int on; memcpy(&on, val, 4); if (on) e->optbits |= 1 << (opt == SO_REUSEPORT); else e->optbits &= ~(1 << (opt == SO_REUSEPORT)); }
		/* No knob, and none needed: /net decides port reuse itself in
		 * Fsstdannounce — there is no state for this flag to change, so
		 * accepting it discards nothing. Servers set it unconditionally. */
		return 0;
	case SO_SNDBUF:
	case SO_RCVBUF:
		return 0;   /* a hint; /net sizes its own queues */
	case SO_BROADCAST:
		/* Likewise: /net/udp needs no per-socket permission to broadcast. */
		if (v) e->optbits |= 4; else e->optbits &= ~4;   /* kept so getsockopt() reports it */
		return 0;
	case SO_LINGER: {
		/* What close() does with unsent data: wait up to l_linger seconds, or
		 * with 0 drop it and reset the connection. h9's /net takes it as a
		 * socket option; a /net without that verb refuses, and so do we. */
		struct linger lg;
		if (!val || len < sizeof lg) { errno = EINVAL; return -1; }
		memcpy(&lg, val, sizeof lg);
		if (e->type != SOCK_STREAM) return 0;      /* a datagram socket has nothing unsent */
		snprintf(msg, sizeof msg, "sockopt linger %d", lg.l_onoff ? (lg.l_linger < 0 ? 0 : lg.l_linger) : -1);
		if (ctl_write(ns_ctl(e, fd), msg, ENOPROTOOPT) < 0) return -1;
		e->linger_on = lg.l_onoff != 0; e->linger_s = lg.l_linger;
		return 0;
	}
	case SO_OOBINLINE:
		/* "Deliver urgent data in line with the rest." /net has no urgent
		 * data: none can arrive, and a send with MSG_OOB is refused. So
		 * there is nothing for this flag to change either way, and
		 * accepting it discards nothing. (An FTP server sets it for ABOR.) */
		return 0;
	}

	if (level == IPPROTO_TCP) switch (opt) {
	case TCP_NODELAY:
		/* h9's /net is the host's TCP, which does have Nagle, and its ctl
		 * takes "sockopt nodelay N". 9front's ctl refuses that verb: there
		 * the option is always on (see above) and cannot be turned off. */
		snprintf(msg, sizeof msg, "sockopt nodelay %d", v ? 1 : 0);
		if (ctl_write(ns_ctl(e, fd), msg, ENOPROTOOPT) == 0) { e->nodelay = v ? 2 : 1; return 0; }
		e->nodelay = 2;
		if (v) return 0;
		errno = ENOPROTOOPT;
		return -1;
	case TCP_KEEPIDLE:
		e->ka_ms = v * 1000;   /* tcpstartka takes ms; ignores < MSPTICK */
		return (e->ka_on && e->state == 3) ? ka_apply(e, fd) : 0;
	}

	/* IPV6_V6ONLY on: "this IPv6 socket takes no IPv4 peers". True of a socket
	 * bound or connected to an IPv6 address, which is what the callers that
	 * set it do next (socket.create_server sets it on every IPv6 listener).
	 * Not enforced for a wildcard bind: /net has no knob for it. Turning it
	 * OFF asks for a dual-stack listener, which cannot be promised, so that
	 * is refused (Python then reports that dual stack is unavailable). */
	if (level == IPPROTO_IPV6 && opt == IPV6_V6ONLY) {
		if (e->af6 && v) return 0;
		errno = ENOPROTOOPT;
		return -1;
	}

	/* devip's generic per-conv knobs, on any proto, in any state. */
	if ((level == IPPROTO_IP && opt == IP_TTL) ||
	    (level == IPPROTO_IPV6 && opt == IPV6_UNICAST_HOPS)) {
		snprintf(msg, sizeof msg, "ttl %d", v);
		return ctl_write(ns_ctl(e, fd), msg, EINVAL);
	}
	if (level == IPPROTO_IP && opt == IP_TOS) {
		snprintf(msg, sizeof msg, "tos %d", v);
		return ctl_write(ns_ctl(e, fd), msg, EINVAL);
	}

	errno = ENOPROTOOPT;
	return -1;
}

int getsockopt(int fd, int level, int opt, void *val, socklen_t *len) {
	ns_ent *e = ns_get(fd);
	if (!e) { errno = ns_nosock(fd); return -1; }
	if (!val || !len || *len < 4) { errno = EINVAL; return -1; }
	int v;

	if (level == IPPROTO_TCP && opt == TCP_NODELAY) {
		/* Not set yet: off where the stack has Nagle (h9, whose ctl takes the
		 * verb; writing "off" there changes nothing), on where it has none. */
		if (!e->nodelay) { int sv = errno; e->nodelay = ctl_write(ns_ctl(e, fd), "sockopt nodelay 0", ENOPROTOOPT) == 0 ? 1 : 2; errno = sv; }
		v = e->nodelay == 2;
	}
	else if (level == IPPROTO_IPV6 && opt == IPV6_V6ONLY && e->af6) v = 1;   /* never dual-stack: see setsockopt */
	else if (level != SOL_SOCKET) { errno = ENOPROTOOPT; return -1; }
	else if (opt == SO_ERROR) {
		/* The result of a non-blocking connect, and the ONLY route back to it:
		 * connect() -> poll writable -> getsockopt(SO_ERROR) is what Rust's
		 * TcpStream, libuv and asyncio all do. POSIX says read-and-clear. */
		v = e->err;
		e->err = 0;
	}
	else if (opt == SO_TYPE)      v = e->type;
	else if (opt == SO_KEEPALIVE) v = e->ka_on;
	/* Options setsockopt() accepts must read back (CPython's test helpers
	 * refuse a socket whose SO_REUSEADDR cannot be queried). */
	else if (opt == SO_REUSEADDR) v = e->optbits & 1;
	else if (opt == SO_REUSEPORT) v = (e->optbits >> 1) & 1;
	else if (opt == SO_BROADCAST) v = (e->optbits >> 2) & 1;
	else if (opt == SO_LINGER) {
		struct linger lg = { e->linger_on, e->linger_s };
		if (!val || !len || *len < sizeof lg) { errno = EINVAL; return -1; }
		memcpy(val, &lg, sizeof lg); *len = sizeof lg;
		return 0;
	}
	else if (opt == SO_SNDBUF || opt == SO_RCVBUF) v = 65536;   /* /net's queue size is not ours to tune */
	else { errno = ENOPROTOOPT; return -1; }

	memcpy(val, &v, 4);
	*len = 4;
	return 0;
}

/* ---- UDP datagrams: 52-byte Udphdr in headers mode ---- */

#define UDPHDR 52

long sendto(int fd, const void *buf, unsigned long n, int flags,
            const void *sa0, socklen_t salen) {
	const struct sockaddr *sa = sa0;
	(void)flags; (void)salen;
	ns_ent *e = ns_get(fd);
	if (!e) { errno = ns_nosock(fd); return -1; }
	unsigned char to[16]; unsigned short toport = 0;
	if (e->state == 4 && !sa) {
		if (!e->has_peer) { errno = EDESTADDRREQ; return -1; }
		memcpy(to, e->peer, 16); toport = e->peer_port;
	} else {
		if (e->state == 3 || !sa) return write(fd, buf, n);
		if (e->type != SOCK_DGRAM) { errno = EDESTADDRREQ; return -1; }
		udp_peer_of(sa, to, &toport);
	}
	if (e->state != 4) {   /* implicit bind, as BSD does */
		struct sockaddr_in any;
		memset(&any, 0, sizeof any);
		any.sin_family = AF_INET;
		if (bind(fd, (struct sockaddr *)&any, sizeof any) < 0) return -1;
	}
	unsigned char pkt[UDPHDR + 65536];
	if (n > sizeof pkt - UDPHDR) { errno = EMSGSIZE; return -1; }
	memset(pkt, 0, UDPHDR);
	memcpy(pkt, to, 16);                              /* raddr: IPv4 in v4-mapped form, as /net writes it */
	pkt[48] = (unsigned char)(toport >> 8);           /* rport: after 3x16B addrs */
	pkt[49] = (unsigned char)(toport & 0xff);
	memcpy(pkt + UDPHDR, buf, n);
	/* straight to /net: the poll layer's write ring is a byte stream, and two
	 * datagrams queued in it went out as one */
	long w = n9_pwrite(fd, pkt, (long)(UDPHDR + n), -1);
	if (w < 0) { errno = cc9_errno_from_errstr_or(EIO); return -1; }
	return w - UDPHDR;
}

static __thread int udp_last_trunc;   /* the last datagram this thread read did not fit */
long recvfrom(int fd, void *buf, unsigned long n, int flags,
              void *sa0, socklen_t *salen) {
	void *sa = sa0;
	ns_ent *e = ns_get(fd);
	if (!e) { errno = ns_nosock(fd); return -1; }
	if (e->state == 3 || (!sa && e->state != 4)) return net_read_flags(fd, buf, n, flags);
	if (e->state != 4) { errno = ENOTCONN; return -1; }
	unsigned char pkt[UDPHDR + 65536];
	long r, payload;
	for (;;) {
		/* always ask for a whole datagram: what does not fit the caller's
		 * buffer is dropped, as POSIX does, not left for the next read */
		__sync_fetch_and_add(&e->rdblk, 1);            /* see cc9_net_exit */
		if (flags & MSG_PEEK) { extern long cc9_poll_peek(int, void *, long); r = cc9_poll_peek(fd, pkt, sizeof pkt); }
		else r = read(fd, pkt, sizeof pkt);
		{ int en = errno; __sync_fetch_and_sub(&e->rdblk, 1); errno = en; }
		if (r < 0) return r;
		if (r < UDPHDR) { errno = EIO; return -1; }
		/* connect()ed: datagrams from anyone else are not for this socket */
		if (e->has_peer && (memcmp(pkt, e->peer, 16) != 0 || (unsigned short)((pkt[48] << 8) | pkt[49]) != e->peer_port)) {
			if (flags & MSG_PEEK) read(fd, pkt, sizeof pkt);   /* take the stranger's datagram off the queue */
			continue;
		}
		break;
	}
	payload = r - UDPHDR;
	udp_last_trunc = (unsigned long)payload > n;      /* for recvmsg's MSG_TRUNC */
	if ((unsigned long)payload > n) payload = (flags & MSG_TRUNC) ? payload : (long)n;
	if ((unsigned long)payload > n) { memcpy(buf, pkt + UDPHDR, n); udp_addr_out(e, pkt, (unsigned short)((pkt[48] << 8) | pkt[49]), sa, salen); return payload; }
	memcpy(buf, pkt + UDPHDR, (unsigned long)payload);
	udp_addr_out(e, pkt, (unsigned short)((pkt[48] << 8) | pkt[49]), sa, salen);
	return payload;
}

/* ---- resolver: /net/cs, with a numeric fast path ---- */

static struct addrinfo *ai_one(const char *ipport, int socktype) {
	struct sockaddr_storage tmp;
	socklen_t l = str_to_addr(ipport, &tmp);
	if (!l) return 0;
	struct addrinfo *ai = calloc(1, sizeof *ai + sizeof tmp);
	if (!ai) return 0;
	ai->ai_addr = (struct sockaddr *)(ai + 1);
	memcpy(ai->ai_addr, &tmp, l);
	ai->ai_addrlen = l;
	ai->ai_family = ((struct sockaddr *)&tmp)->sa_family;
	ai->ai_socktype = socktype ? socktype : SOCK_STREAM;
	ai->ai_protocol = ai->ai_socktype == SOCK_DGRAM ? IPPROTO_UDP : IPPROTO_TCP;
	return ai;
}

int getaddrinfo(const char *host, const char *serv,
                const struct addrinfo *hints, struct addrinfo **res) {
	int socktype = hints ? hints->ai_socktype : 0;
	int family = hints ? hints->ai_family : AF_UNSPEC;
	const char *proto = socktype == SOCK_DGRAM ? "udp" : "tcp";
	const char *port = serv && *serv ? serv : "0";
	char buf[192];
	*res = 0;

	/* AI_NUMERICSERV / AI_NUMERICHOST: no lookup may be made, so a name is an error */
	if (hints && (hints->ai_flags & AI_NUMERICSERV) && serv && *serv) {
		for (const char *q = serv; *q; q++) if (*q < '0' || *q > '9') return EAI_NONAME;
	}
	if (hints && (hints->ai_flags & AI_NUMERICHOST) && host && *host) {
		struct sockaddr_storage nt; char nb[160];
		const char *pc = strchr(host, '%');
		snprintf(nb, sizeof nb, "%.*s!0", pc ? (int)(pc - host) : 120, host);
		if (!str_to_addr(nb, &nt)) return EAI_NONAME;
	}

	if (!host || !*host)
		/* no host: the wildcard address for a socket that will bind (AI_PASSIVE),
		 * else loopback. (The wildcard used to be asked of /net/cs as "*", which
		 * it does not know, so bind(("", port)) failed to resolve.) */
		host = (hints && (hints->ai_flags & AI_PASSIVE)) ? (family == AF_INET6 ? "::" : "0.0.0.0")
		                                                  : (family == AF_INET6 ? "::1" : "127.0.0.1");

	/* RFC 6761 6.3: "localhost" and ANY name ending in ".localhost" are reserved
	 * and must resolve to loopback. Every mainstream resolver synthesizes this;
	 * 9front's /net/cs does not — /lib/ndb/local carries a literal "localhost"
	 * entry and nothing else, so a subdomain never resolves.
	 *
	 * That is load-bearing, not pedantry: Ladybird's test harness serves its
	 * HTTP tests from http://test-web-<random-uuid>.localhost:<port>/, a fresh
	 * UUID per run, which cannot be pre-registered in ndb by construction. With
	 * no answer the fetch never completes and every [LoadFromHttpServer] test
	 * hangs until the harness times it out.
	 *
	 * Only the exact label is matched ("localhost" or "<something>.localhost"),
	 * so a real host like "localhost.example.com" still goes to cs. */
	{
		unsigned long hl = strlen(host);
		int is_localhost = (hl == 9 && strcmp(host, "localhost") == 0)
		                || (hl > 10 && strcmp(host + hl - 10, ".localhost") == 0);
		if (is_localhost && family != AF_INET6) {
			char lb[64];
			snprintf(lb, sizeof lb, "127.0.0.1!%s", port);
			*res = ai_one(lb, socktype);
			return *res ? 0 : EAI_MEMORY;
		}
	}

	/* "fe80::1%3": an IPv6 zone. Only a numeric zone is understood (there are
	 * no interface names to look one up by); it goes into sin6_scope_id. */
	char zhost[80]; unsigned zone = 0; int haszone = 0;
	{
		const char *pc = strchr(host, '%');
		if (pc && pc[1] >= '0' && pc[1] <= '9' && (unsigned long)(pc - host) < sizeof zhost) {
			const char *q = pc + 1; unsigned z = 0;
			while (*q >= '0' && *q <= '9') z = z * 10 + (unsigned)(*q++ - '0');
			if (!*q) {
				memcpy(zhost, host, (unsigned long)(pc - host)); zhost[pc - host] = 0;
				host = zhost; zone = z; haszone = 1;
			}
		}
	}

	/* numeric ip + numeric port: no cs round-trip */
	struct sockaddr_storage tmp;
	snprintf(buf, sizeof buf, "%s!%s", host, port);
	if (port[0] >= '0' && port[0] <= '9' && str_to_addr(buf, &tmp)) {
		/* honor hints->ai_family here too (same contract as the cs path below):
		 * a literal-IP host with a family restriction must reject the wrong
		 * family, else LibDNS's parallel v4/v6 lookups both get the v4 record. */
		if (family != AF_UNSPEC && family != 0
		    && ((struct sockaddr *)&tmp)->sa_family != family)
			return EAI_NONAME;
		*res = ai_one(buf, socktype);
		if (*res && haszone && (*res)->ai_family == AF_INET6)
			((struct sockaddr_in6 *)(*res)->ai_addr)->sin6_scope_id = zone;
		return *res ? 0 : EAI_MEMORY;
	}

	long cs = n9_open("/net/cs", O_RDWR);
	if (cs < 0) return EAI_FAIL;
	snprintf(buf, sizeof buf, "%s!%s!%s", proto, host, port);
	if (n9_pwrite((int)cs, buf, (long)strlen(buf), -1) < 0) {
		n9_close((int)cs);
		return EAI_NONAME;
	}
	struct addrinfo *head = 0, **tail = &head;
	long n;
	long long off = 0;
	char line[192];
	while ((n = n9_pread((int)cs, line, sizeof line - 1, off)) > 0) {
		off += n;
		line[n] = 0;
		/* "/net/tcp/clone 1.2.3.4!80" */
		char *sp = strchr(line, ' ');
		if (!sp) continue;
		char *nl = strchr(sp + 1, '\n');
		if (nl) *nl = 0;
		struct addrinfo *ai = ai_one(sp + 1, socktype);
		if (!ai) continue;
		/* honor hints->ai_family (POSIX): cs answers mix A and AAAA; a
		 * caller asking for one family must not get the other (LibDNS
		 * splits v4/v6 into parallel lookups and would double every
		 * record + hand v6 to hosts with no v6 route). */
		if (family != AF_UNSPEC && family != 0 && ai->ai_family != family) {
			freeaddrinfo(ai);
			continue;
		}
		*tail = ai; tail = &ai->ai_next;
	}
	n9_close((int)cs);
	if (!head) return EAI_NONAME;
	*res = head;
	return 0;
}

void freeaddrinfo(struct addrinfo *ai) {
	while (ai) {
		struct addrinfo *next = ai->ai_next;
		free(ai);
		ai = next;
	}
}

int getnameinfo(const struct sockaddr *sa, socklen_t salen, char *host,
                socklen_t hostlen, char *serv, socklen_t servlen, int flags) {
	(void)salen; (void)flags;
	char addr[80];
	addr_to_str(sa, addr, sizeof addr);
	char *bang = strrchr(addr, '!');
	if (!bang) return EAI_FAIL;
	*bang = 0;
	if (host && hostlen) snprintf(host, hostlen, "%s", addr);
	if (serv && servlen) snprintf(serv, servlen, "%s", bang + 1);
	return 0;
}

const char *gai_strerror(int e) {
	switch (e) {
	case EAI_NONAME: return "name or service not known";
	case EAI_FAIL:   return "non-recoverable resolver failure (/net/cs)";
	case EAI_MEMORY: return "out of memory";
	}
	return "resolver error";
}

/* ---- sendmsg / recvmsg -----------------------------------------------------
 *
 * These were ENOSYS stubs in posix_llvm.c (Plan 9 has no cmsg, so the original
 * shim refused outright). But socket2 — and therefore anything above it — uses
 * them for ordinary VECTORED I/O, which /net does support: the msghdr's iovec
 * array maps straight onto readv/writev, and msg_name onto sendto/recvfrom.
 *
 * What genuinely cannot work is ancillary data (msg_control): SCM_RIGHTS fd
 * passing has no /net equivalent — Plan 9 passes channels via /srv, not over a
 * connection. A caller asking for that gets EOPNOTSUPP rather than a silent
 * drop, which would look like a lost fd at the far end.
 */

extern long readv(int, const struct iovec *, int);
extern long writev(int, const struct iovec *, int);

/* Total bytes across an iovec array, or -1 on overflow. */
static long iov_total(const struct iovec *iov, int n) {
	unsigned long t = 0;
	for (int i = 0; i < n; i++) {
		unsigned long l = iov[i].iov_len;
		if (t + l < t) return -1;
		t += l;
	}
	return (long)t;
}

long sendmsg(int fd, const struct msghdr *m, int flags) {
	if (!m) { errno = EINVAL; return -1; }
	if (m->msg_control && m->msg_controllen) {
		/* Ancillary data (SCM_RIGHTS et al). Plan 9 passes channels through
		 * /srv, not inside a connection; there is nothing to translate to. */
		errno = EOPNOTSUPP;
		return -1;
	}
	const struct iovec *iov = m->msg_iov;
	int niov = m->msg_iovlen;
	if (niov < 0 || (niov > 0 && !iov)) { errno = EINVAL; return -1; }

	ns_ent *e = ns_get(fd);
	if (!e) { errno = ns_nosock(fd); return -1; }

	/* Unconnected datagram with a destination: sendto needs one flat buffer,
	 * because the /net header must precede the payload in a single write. */
	if (e->type == SOCK_DGRAM && ((m->msg_name && m->msg_namelen && e->state != 3) || e->state == 4)) {
		long total = iov_total(iov, niov);
		if (total < 0) { errno = EINVAL; return -1; }
		char *tmp = malloc((unsigned long)total ? (unsigned long)total : 1);
		if (!tmp) { errno = ENOMEM; return -1; }
		long off = 0;
		for (int i = 0; i < niov; i++) {
			memcpy(tmp + off, iov[i].iov_base, iov[i].iov_len);
			off += (long)iov[i].iov_len;
		}
		long r = sendto(fd, tmp, (unsigned long)total, flags,
		                m->msg_namelen ? m->msg_name : 0, m->msg_namelen);
		free(tmp);
		return r;
	}

	/* Connected (or stream): the iovec array is exactly writev's argument. */
	return writev(fd, iov, niov);
}

long recvmsg(int fd, struct msghdr *m, int flags) {
	if (!m) { errno = EINVAL; return -1; }
	struct iovec *iov = m->msg_iov;
	int niov = m->msg_iovlen;
	if (niov < 0 || (niov > 0 && !iov)) { errno = EINVAL; return -1; }

	/* No ancillary data is ever produced; say so rather than leave the
	 * caller's controllen holding a stale value it might parse. */
	m->msg_controllen = 0;
	m->msg_flags = 0;

	ns_ent *e = ns_get(fd);
	if (!e) { errno = ns_nosock(fd); return -1; }

	/* Datagram where the caller wants the sender's address: recvfrom strips the
	 * /net Udphdr for us, so read flat and scatter afterwards. */
	if (e->type == SOCK_DGRAM && ((m->msg_name && m->msg_namelen && e->state != 3) || e->state == 4)) {
		long total = iov_total(iov, niov);
		if (total < 0) { errno = EINVAL; return -1; }
		char *tmp = malloc((unsigned long)total ? (unsigned long)total : 1);
		if (!tmp) { errno = ENOMEM; return -1; }
		socklen_t nl = m->msg_namelen;
		udp_last_trunc = 0;
		long r = recvfrom(fd, tmp, (unsigned long)total, flags & ~MSG_TRUNC, m->msg_name && nl ? m->msg_name : 0, &nl);
		if (r < 0) { free(tmp); return -1; }
		if (m->msg_name && m->msg_namelen) m->msg_namelen = nl;
		if (udp_last_trunc) m->msg_flags |= MSG_TRUNC;
		long off = 0, left = r;
		for (int i = 0; i < niov && left > 0; i++) {
			unsigned long take = iov[i].iov_len < (unsigned long)left
			                   ? iov[i].iov_len : (unsigned long)left;
			memcpy(iov[i].iov_base, tmp + off, take);
			off += (long)take;
			left -= (long)take;
		}
		free(tmp);
		return r;
	}

	if (m->msg_name) m->msg_namelen = 0;
	if (flags & (MSG_PEEK | MSG_WAITALL)) {   /* flags readv has no place for: read flat, then scatter */
		long total = iov_total(iov, niov);
		if (total < 0) { errno = EINVAL; return -1; }
		char *tmp = malloc((unsigned long)total ? (unsigned long)total : 1);
		if (!tmp) { errno = ENOMEM; return -1; }
		long r = recv(fd, tmp, (unsigned long)total, flags);
		long off = 0, left = r;
		for (int i = 0; i < niov && left > 0; i++) {
			unsigned long take = iov[i].iov_len < (unsigned long)left ? iov[i].iov_len : (unsigned long)left;
			memcpy(iov[i].iov_base, tmp + off, take);
			off += (long)take; left -= (long)take;
		}
		free(tmp);
		return r;
	}
	return readv(fd, iov, niov);
}
