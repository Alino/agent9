/* netcompat.c — the no-kernel-needed slice of the BSD net API.
 *
 * inet_pton/ntop/aton/ntoa are pure string<->bytes conversions, implemented
 * for real. gethostbyname is now real too, layered on net9.c's getaddrinfo
 * (/net/cs). gethostbyaddr and getservby-star remain honest failures — reverse
 * DNS and a services db aren't wired. Datagram send/recv live in net9.c. */

#include <errno.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

extern int sprintf(char *, const char *, ...);
extern int snprintf(char *, unsigned long, const char *, ...);

int h_errno;

/* ---- IPv4 presentation <-> network ---- */

int inet_aton(const char *s, struct in_addr *a) {
	unsigned long parts[4];
	int n = 0;
	while (n < 4) {
		unsigned long v = 0;
		int digits = 0;
		while (*s >= '0' && *s <= '9') { v = v*10 + (*s++ - '0'); digits++; }
		if (!digits || v > 255) return 0;
		parts[n++] = v;
		if (*s == '.') { s++; continue; }
		break;
	}
	if (n != 4 || *s != '\0') return 0;
	a->s_addr = (in_addr_t)((parts[0]<<24)|(parts[1]<<16)|(parts[2]<<8)|parts[3]);
	a->s_addr = ((a->s_addr & 0xff) << 24) | ((a->s_addr & 0xff00) << 8) |
	            ((a->s_addr >> 8) & 0xff00) | ((a->s_addr >> 24) & 0xff); /* to BE */
	return 1;
}

in_addr_t inet_addr(const char *s) {
	struct in_addr a;
	return inet_aton(s, &a) ? a.s_addr : (in_addr_t)-1;
}

char *inet_ntoa(struct in_addr a) {
	static char buf[16];
	unsigned char *p = (unsigned char *)&a.s_addr;
	sprintf(buf, "%d.%d.%d.%d", p[0], p[1], p[2], p[3]);
	return buf;
}

int inet_pton(int af, const char *s, void *dst) {
	if (af == AF_INET) {
		struct in_addr a;
		if (!inet_aton(s, &a)) return 0;
		*(in_addr_t *)dst = a.s_addr;
		return 1;
	}
	if (af == AF_INET6) {
		/* groups of 16-bit hex, one optional "::" gap, optional v4 tail */
		unsigned char out[16];
		unsigned short grp[8];
		int ngrp = 0, gap = -1;
		if (s[0] == ':' && s[1] == ':') { gap = 0; s += 2; }
		while (*s && ngrp < 8) {
			const char *start = s;
			unsigned long v = 0;
			int digits = 0;
			while (digits < 4) {
				int c = *s;
				if (c >= '0' && c <= '9') v = v*16 + (c - '0');
				else if (c >= 'a' && c <= 'f') v = v*16 + (c - 'a' + 10);
				else if (c >= 'A' && c <= 'F') v = v*16 + (c - 'A' + 10);
				else break;
				s++; digits++;
			}
			if (!digits) return 0;
			if (*s == '.') {                    /* v4-mapped tail */
				struct in_addr a4;
				if (ngrp > 6 || !inet_aton(start, &a4)) return 0;
				grp[ngrp++] = (unsigned short)(((unsigned char *)&a4.s_addr)[0] << 8 |
				                               ((unsigned char *)&a4.s_addr)[1]);
				grp[ngrp++] = (unsigned short)(((unsigned char *)&a4.s_addr)[2] << 8 |
				                               ((unsigned char *)&a4.s_addr)[3]);
				while (*s) s++;                 /* the tail is the rest of the string (this used to stop at its first dot, so every such address was refused) */
				break;
			}
			grp[ngrp++] = (unsigned short)v;
			if (*s == ':') {
				s++;
				if (*s == ':') {
					if (gap >= 0) return 0;
					gap = ngrp; s++;
					if (!*s) break;
				} else if (!*s) return 0;
			} else if (*s) return 0;
		}
		if (*s) return 0;
		if (gap < 0 && ngrp != 8) return 0;
		if (gap >= 0 && ngrp >= 8) return 0;
		{
			int i, o = 0, pad = 8 - ngrp;
			for (i = 0; i < 8; i++) {
				unsigned short v;
				if (gap >= 0 && i >= gap && i < gap + pad) v = 0;
				else v = grp[i < gap || gap < 0 ? i : i - pad];
				out[o++] = (unsigned char)(v >> 8);
				out[o++] = (unsigned char)(v & 0xff);
			}
		}
		{ int i; for (i = 0; i < 16; i++) ((unsigned char *)dst)[i] = out[i]; }
		return 1;
	}
	errno = EAFNOSUPPORT;
	return -1;
}

const char *inet_ntop(int af, const void *src, char *dst, socklen_t size) {
	if (af == AF_INET) {
		const unsigned char *p = src;
		if (snprintf(dst, size, "%d.%d.%d.%d", p[0], p[1], p[2], p[3]) >= (int)size) {
			errno = ENOSPC;
			return 0;
		}
		return dst;
	}
	if (af == AF_INET6) {
		/* longest zero run -> "::", RFC 5952-ish (no v4 special case) */
		const unsigned char *p = src;
		unsigned short g[8];
		int i, best = -1, bestlen = 0, run = -1, runlen = 0;
		char buf[46], *o = buf;
		for (i = 0; i < 8; i++) g[i] = (unsigned short)(p[2*i] << 8 | p[2*i+1]);
		for (i = 0; i < 8; i++) {
			if (g[i] == 0) { if (run < 0) { run = i; runlen = 0; } runlen++;
				if (runlen > bestlen) { best = run; bestlen = runlen; } }
			else run = -1;
		}
		if (bestlen < 2) best = -1;
		for (i = 0; i < 8; i++) {
			if (best >= 0 && i == best) { *o++ = ':'; if (i == 0) *o++ = ':'; i += bestlen - 1; continue; }
			o += sprintf(o, "%x", g[i]);
			if (i != 7) *o++ = ':';
		}
		*o = '\0';
		if ((socklen_t)(o - buf + 1) > size) { errno = ENOSPC; return 0; }
		{ char *d = dst; const char *s2 = buf; while ((*d++ = *s2++)); }
		return dst;
	}
	errno = EAFNOSUPPORT;
	return 0;
}

/* ---- resolver: gethostbyname over getaddrinfo; the rest honest-fail ---- */

const char *hstrerror(int e) {
	switch (e) {
	case HOST_NOT_FOUND: return "host not found";
	case TRY_AGAIN:      return "try again";
	case NO_RECOVERY:    return "no recovery";
	case NO_DATA:        return "no data";
	}
	return "resolver error";
}

/* gethostbyname: classic contract — NOT thread-safe, returns a pointer into static
 * storage that the next call overwrites. Real now: resolves via getaddrinfo
 * (/net/cs) and reports the first IPv4 answer. */
struct hostent *gethostbyname(const char *n) {
	static struct hostent he;
	static char namebuf[256];
	static struct in_addr addr;
	static char *addr_list[2];
	static char *aliases[1];
	struct addrinfo hints, *res = 0, *ai;

	memset(&hints, 0, sizeof hints);
	hints.ai_family = AF_INET;
	if (!n || getaddrinfo(n, 0, &hints, &res) != 0 || !res) {
		h_errno = HOST_NOT_FOUND;
		return 0;
	}
	for (ai = res; ai; ai = ai->ai_next)
		if (ai->ai_family == AF_INET) break;
	if (!ai) { freeaddrinfo(res); h_errno = NO_DATA; return 0; }
	addr = ((struct sockaddr_in *)ai->ai_addr)->sin_addr;
	freeaddrinfo(res);

	snprintf(namebuf, sizeof namebuf, "%s", n);
	aliases[0] = 0;
	addr_list[0] = (char *)&addr;
	addr_list[1] = 0;
	he.h_name = namebuf;
	he.h_aliases = aliases;
	he.h_addrtype = AF_INET;
	he.h_length = 4;
	he.h_addr_list = addr_list;
	return &he;
}
/* gethostbyaddr: reverse (PTR) lookup needs a /net/dns round-trip that isn't wired,
 * and getnameinfo only reformats the numeric address — nothing honest to return, so
 * kept failing rather than handing back a fake name. */
/* (Now answered from the network database, as far as it goes: an address that
 * has an entry in /lib/ndb/local gets that entry's name, and loopback is
 * "localhost". There is still no PTR query.)
 *
 * ---- /lib/ndb: services (common) and this network's systems (local) ----
 * An entry is a line of attr=value pairs, continued by indented lines. */
extern long n9_open(const char *, int);
extern long n9_pread(int, void *, long, long long);
extern long n9_close(int);
static char *ndb_slurp(const char *path) {
	long fd = n9_open(path, 0);
	if (fd < 0) return 0;
	unsigned long cap = 65536, len = 0;
	char *b = malloc(cap + 1);
	while (b) {
		long r = n9_pread((int)fd, b + len, (long)(cap - len), (long long)len);
		if (r <= 0) break;
		len += (unsigned long)r;
		if (len == cap) { char *nb = malloc(cap * 2 + 1); if (!nb) break; memcpy(nb, b, len); free(b); b = nb; cap *= 2; }
	}
	n9_close((int)fd);
	if (b) b[len] = 0;
	return b;
}
/* The value of attr in the entry at e (which ends at the next line that does
 * not start with white space), copied to out; 0 if it has none. */
static int ndb_attr(const char *e, const char *attr, char *out, int outsz) {
	unsigned long al = strlen(attr);
	const char *p = e;
	for (;;) {
		while (*p == ' ' || *p == '\t') p++;
		while (*p && *p != '\n') {
			const char *tok = p;
			while (*p && *p != ' ' && *p != '\t' && *p != '\n') p++;
			if ((unsigned long)(p - tok) > al && !strncmp(tok, attr, al) && tok[al] == '=') {
				int n = (int)(p - tok - al - 1);
				if (n >= outsz) n = outsz - 1;
				memcpy(out, tok + al + 1, (unsigned long)n); out[n] = 0;
				return 1;
			}
			while (*p == ' ' || *p == '\t') p++;
		}
		if (*p != '\n' || (p[1] != ' ' && p[1] != '\t')) return 0;
		p++;
	}
}
static const char *ndb_next(const char *e) {
	for (;;) {
		while (*e && *e != '\n') e++;
		if (!*e) return 0;
		e++;
		if (*e != ' ' && *e != '\t') return *e ? e : 0;
	}
}
struct hostent *gethostbyaddr(const void *a, socklen_t l, int t) {
	static struct hostent he;
	static char namebuf[256];
	static unsigned char addr[16];
	static char *addr_list[2];
	static char *aliases[1];
	char txt[64], val[256];
	if (!a || !((t == AF_INET && l >= 4) || (t == AF_INET6 && l >= 16)) || !inet_ntop(t, a, txt, sizeof txt)) { h_errno = NO_RECOVERY; return 0; }
	namebuf[0] = 0;
	char *db = ndb_slurp("/lib/ndb/local");
	for (const char *e = db; e && !namebuf[0]; e = ndb_next(e)) {
		if (*e == '#' || !ndb_attr(e, "ip", val, sizeof val) || strcmp(val, txt) != 0) continue;
		if (ndb_attr(e, "dom", val, sizeof val) || ndb_attr(e, "sys", val, sizeof val)) snprintf(namebuf, sizeof namebuf, "%s", val);
	}
	free(db);
	if (!namebuf[0]) {
		static const unsigned char lo6[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
		if ((t == AF_INET && ((const unsigned char *)a)[0] == 127) || (t == AF_INET6 && !memcmp(a, lo6, 16))) snprintf(namebuf, sizeof namebuf, "localhost");
		else { h_errno = HOST_NOT_FOUND; return 0; }
	}
	int n = t == AF_INET ? 4 : 16;
	memcpy(addr, a, (unsigned long)n);
	aliases[0] = 0; addr_list[0] = (char *)addr; addr_list[1] = 0;
	he.h_name = namebuf; he.h_aliases = aliases; he.h_addrtype = t; he.h_length = n; he.h_addr_list = addr_list;
	return &he;
}
/* Services, from /lib/ndb/common: "tcp=http port=80". By name (port < 0) or by
 * port (name null); the name found goes to out. Returns the port, or -1. */
static int ndb_serv(const char *proto, const char *name, int port, char *out, int outsz) {
	char val[64], pv[16];
	int found = -1;
	char *db = ndb_slurp("/lib/ndb/common");
	for (const char *e = db; e && found < 0; e = ndb_next(e)) {
		if (*e == '#' || !ndb_attr(e, proto, val, sizeof val) || !ndb_attr(e, "port", pv, sizeof pv)) continue;
		int pn = atoi(pv);
		if (name ? strcmp(val, name) == 0 : pn == port) { found = pn; snprintf(out, (unsigned long)outsz, "%s", val); }
	}
	free(db);
	return found;
}
static struct servent *serv_fill(const char *name, int port, const char *proto) {
	static struct servent se;
	static char nbuf[64], pbuf[8];
	static char *aliases[1];
	snprintf(nbuf, sizeof nbuf, "%s", name);
	snprintf(pbuf, sizeof pbuf, "%s", proto);
	aliases[0] = 0;
	se.s_name = nbuf; se.s_aliases = aliases; se.s_port = htons((unsigned short)port); se.s_proto = pbuf;
	return &se;
}
struct servent *getservbyname(const char *n, const char *p) {
	static const char *both[] = { "tcp", "udp", 0 };
	char nm[64];
	if (!n) return 0;
	for (int i = 0; both[i]; i++) {
		if (p && strcmp(p, both[i]) != 0) continue;
		int port = ndb_serv(both[i], n, -1, nm, sizeof nm);
		if (port >= 0) return serv_fill(nm, port, both[i]);
	}
	return 0;
}
struct servent *getservbyport(int p, const char *pr) {
	static const char *both[] = { "tcp", "udp", 0 };
	char nm[64];
	int port = ntohs((unsigned short)p);
	for (int i = 0; both[i]; i++) {
		if (pr && strcmp(pr, both[i]) != 0) continue;
		if (ndb_serv(both[i], 0, port, nm, sizeof nm) >= 0) return serv_fill(nm, port, both[i]);
	}
	return 0;
}

/* sendto/recvfrom are real in net9.c */
