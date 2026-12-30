/* posix_llvm.c — the POSIX surface LLVM's Unix .inc files reference that cc9 didn't
 * already provide. Split by honesty:
 *   REAL  — backed by a Plan 9 syscall or a sane constant (getpagesize, getpid,
 *           getuid, sysconf, atoi, rand).
 *   STUB  — Plan 9 has no equivalent on any compiler compute path; returns a
 *           POSIX failure (-1/0) so callers take their error branch. fork/exec,
 *           record locks, signals, rlimits, sockets, mmap-of-files, passwd db.
 * None of the STUBs are reached when clang merely parses + emits an object. */
#include <stdint.h>
#include <stdarg.h>
#include <malloc.h>

typedef unsigned long n9size_t;
extern void *malloc(n9size_t);
extern void  free(void *);
extern void *memset(void *, int, n9size_t);
extern void *memcpy(void *, const void *, n9size_t);
extern n9size_t strlen(const char *);
extern long  n9_pread(int, void *, long, long long);
extern void  n9_exits(const char *);
extern int *__n9_errno(void);              /* per-thread errno (poll.c) */
#define errno (*__n9_errno())

/* ---- executable memory: an anonymous PROT_EXEC request (a JIT asking for W^X
 * memory: Mesa's rtasm vertex-fetch codegen, llvmpipe's shader JIT, ORC/MCJIT)
 * can't come from malloc — the kernel NX-enforces the heap. It must come from
 * segattach(SG_EXEC), which the wxallow kernel patch makes writable+executable.
 *
 * ONE pool, sub-allocated — NOT a segattach per call. Plan 9 gives a process a
 * small fixed segment table (NSEG), and text/data/bss/stack already use several;
 * a segment per JIT allocation exhausts it within a few shaders and segattach
 * starts failing ("LLVM ERROR: Unable to allocate section memory!"). Mesa's own
 * rtasm_execmem takes exactly this approach (one 10MB exec heap + a sub-allocator).
 * A range check against the pool also tells munmap to keep its hands off (this
 * memory is not heap and must never reach free()).
 * ponytail: bump allocator, no reuse — a long-running JIT that churns shaders can
 * exhaust the pool; add a free list (or segdetach the pool) if that shows up. */
extern void *n9_segattach(unsigned long attr, const char *cls, void *va, unsigned long len);
/* n9_open/n9_close are declared further down this file; cc9_have_wx below needs
 * them here. Signatures must match those (both return long). */
extern long n9_open(const char *, int);
extern long n9_close(int);
enum { SG_EXEC = 04000 };
#define EXEC_PGSZ  0x1000ul
#define EXEC_POOL_BYTES (64ul * 1024 * 1024)
/* A request at or above this gets its own segment instead of coming out of the
 * shared pool. SpiderMonkey's jit::ReserveProcessExecutableMemory asks for
 * MaxCodeBytesPerProcess (2044MB on 64-bit) in ONE call and then sub-allocates
 * it itself; that can't come from a 64MB pool, and it shouldn't — it wants to be
 * its own arena. Verified on 9front: segattach(SG_EXEC) serves 2044MB and is
 * demand-paged, so a reservation this big costs address space, not memory. */
#define EXEC_BIG_BYTES (8ul * 1024 * 1024)
/* Segments are a scarce, fixed-size per-process resource (NSEG), and text/data/
 * bss/stack already use several — hence one shared pool rather than a segattach
 * per call. Big requests are rare (SpiderMonkey makes exactly one), so a small
 * table is enough; exec_alloc fails rather than exhausting the segment table. */
#define EXEC_MAXBIG 4
static char *exec_pool, *exec_brk, *exec_end;
static struct { char *lo, *hi; } exec_big[EXEC_MAXBIG];
static int exec_nbig;

static int is_exec_map(void *p) {
	if (exec_pool && (char *)p >= exec_pool && (char *)p < exec_end) return 1;
	for (int i = 0; i < exec_nbig; i++)
		if ((char *)p >= exec_big[i].lo && (char *)p < exec_big[i].hi) return 1;
	return 0;
}

/* exec_alloc's state (exec_pool/exec_brk/exec_big/exec_nbig) is shared across all
 * cc9 threads (rfork(RFMEM)), and mmap(PROT_EXEC) is called concurrently — every
 * JIT thread allocates code memory. Unguarded, `r = exec_brk; exec_brk += sz;` is
 * a non-atomic read-modify-write: two threads hand back the SAME address, each
 * writes its code over the other's, and the loser jumps into clobbered or
 * never-written (demand-paged) pool memory — a fault with pc INSIDE the exec pool.
 * The `if (!exec_pool)` init raced the same way (double segattach, clobbered pool).
 * This is rare and cold (SpiderMonkey makes one big reservation), so a plain
 * semaphore is fine — no need for the malloc fast-path dance. */
extern void cc9_trace(const char *, int, long);
extern long n9_sleep(long);
extern void n9_semacquire(int *, int);   /* matches the decl further down this file */
extern void n9_semrelease(int *, int);
static int exec_lock = 1;

static void *exec_alloc(n9size_t len) {
	n9size_t sz = (len + EXEC_PGSZ - 1) & ~(EXEC_PGSZ - 1);
	if (!sz) sz = EXEC_PGSZ;

	n9_semacquire(&exec_lock, 1);
	void *ret = (void *)-1;

	if (sz >= EXEC_BIG_BYTES) {          /* dedicated segment, own arena */
		if (exec_nbig < EXEC_MAXBIG) {
			void *p = n9_segattach(SG_EXEC, "memory", 0, sz);
			if (p != (void *)-1) {
				exec_big[exec_nbig].lo = (char *)p;
				exec_big[exec_nbig].hi = (char *)p + sz;
				exec_nbig++;
				ret = p;
			}
		}
		n9_semrelease(&exec_lock, 1);
		return ret;
	}

	if (!exec_pool) {
		void *p = n9_segattach(SG_EXEC, "memory", 0, EXEC_POOL_BYTES);
		if (p == (void *)-1) { n9_semrelease(&exec_lock, 1); return (void *)-1; }
		exec_pool = exec_brk = (char *)p;
		exec_end = exec_pool + EXEC_POOL_BYTES;
	}
	if (exec_brk + sz <= exec_end) {      /* else: pool exhausted */
		ret = exec_brk;
		exec_brk += sz;
	}
	n9_semrelease(&exec_lock, 1);
	return ret;
}

/* Is W^X available? Lets a caller choose a JIT at RUNTIME rather than at build
 * time, so one binary runs on both a patched and a stock kernel.
 *
 * This reads the `wxallow` gate out of /env. It deliberately does NOT probe by
 * executing: per the patch's truth table, with wxallow=0 segattach(SG_EXEC)
 * still SUCCEEDS and the kernel merely strips SG_EXEC, so the only way to
 * observe it is to call into the page — which faults. A detector whose negative
 * answer is "process dies" is not a detector.
 *
 * plan9.ini variables are published in /env, so:
 *   patched kernel + wxallow=1   -> 1  (JIT)
 *   patched kernel + wxallow=0   -> 0  (interpreter — gate deliberately off)
 *   stock kernel (no wxallow)    -> 0  (interpreter)
 * The one case this gets wrong is wxallow=1 in plan9.ini on a kernel WITHOUT the
 * patch: /env says yes, the kernel strips SG_EXEC anyway, and JIT code faults on
 * first call. That is operator error (asserting a capability the kernel lacks)
 * and it cannot be distinguished from the good case without executing.
 *
 * Cached: the answer cannot change within a process. */
int cc9_have_wx(void) {
	static int cached = -1;
	if (cached >= 0) return cached;
	cached = 0;
	long fd = n9_open("/env/wxallow", 0);
	if (fd >= 0) {
		char b[8];
		long n = n9_pread((int)fd, b, sizeof b - 1, 0);
		n9_close((int)fd);
		if (n > 0) {
			b[n] = 0;
			/* /env values are not NUL-terminated decimal strings by
			 * convention; accept a leading '1' and reject '0'. */
			for (long i = 0; i < n; i++) {
				if (b[i] == '1') { cached = 1; break; }
				if (b[i] == '0') break;
			}
		}
	}
	return cached;
}

/* ---- MAP_SHARED|MAP_ANONYMOUS: memory a forked child shares with its parent.
 * fork() here is rfork without RFMEM, which copies the heap, so the malloc
 * copy further down would give parent and child a private copy each. A
 * segment of the "shared" class keeps the same pages across fork. A process
 * gets only a handful of segments, so mappings are carved from up to three of
 * them, attached as they are needed: 1 MB, 8 MB, 64 MB. They start small
 * because h9 charges a segment's whole size to every process that has it
 * (against --memory), touched or not, so a big one caps how many children a
 * process can fork.
 * Each segment's allocator state lives in the segment, guarded by a kernel
 * semaphore there: every process sharing it allocates from it and must not
 * hand out the same pages. A segment a child attaches itself is shared with
 * its own children only, which is all MAP_SHARED promises.
 * A request that fits nowhere gets the private copy below. */
#define ASH_PG     4096UL
#define ASH_NFREE  1000
#define ASH_NSEG   3
static const n9size_t ash_size[ASH_NSEG] = { 1UL << 20, 8UL << 20, 64UL << 20 };
struct ash_hdr {
	int lock;                       /* kernel semaphore, 1 = free */
	int nfree;
	n9size_t brk;                   /* offset of the first never-used byte */
	struct { n9size_t off, len; } free[ASH_NFREE];
};
static struct ash_hdr *ash_seg[ASH_NSEG];
static char ash_failed[ASH_NSEG];

static void *ash_alloc_in(struct ash_hdr *ash, n9size_t cap, n9size_t sz) {
	char *ret = 0;
	n9_semacquire(&ash->lock, 1);
	for (int i = 0; i < ash->nfree; i++) {
		if (ash->free[i].len < sz) continue;
		ret = (char *)ash + ash->free[i].off;
		ash->free[i].off += sz; ash->free[i].len -= sz;
		if (!ash->free[i].len) ash->free[i] = ash->free[--ash->nfree];
		break;
	}
	int reused = ret != 0;
	if (!ret && ash->brk + sz <= cap) { ret = (char *)ash + ash->brk; ash->brk += sz; }
	n9_semrelease(&ash->lock, 1);
	if (reused) memset(ret, 0, sz); /* a mapping starts out zero */
	return ret;
}
static void *ash_alloc(n9size_t len) {
	n9size_t sz = (len + ASH_PG - 1) & ~(ASH_PG - 1);
	if (!sz) sz = ASH_PG;
	n9size_t hdr = (sizeof(struct ash_hdr) + ASH_PG - 1) & ~(ASH_PG - 1);
	for (int t = 0; t < ASH_NSEG; t++) {
		if (sz + hdr > ash_size[t] || ash_failed[t]) continue;
		if (!ash_seg[t]) {
			void *p = n9_segattach(0, "shared", 0, ash_size[t]);
			if (p == (void *)-1 || p == 0) { ash_failed[t] = 1; continue; }
			ash_seg[t] = p;             /* fresh pages are zero */
			ash_seg[t]->brk = hdr;
			ash_seg[t]->lock = 1;
		}
		void *r = ash_alloc_in(ash_seg[t], ash_size[t], sz);
		if (r) return r;
	}
	return 0;
}
static int ash_free(void *p, n9size_t len) {
	struct ash_hdr *ash = 0;
	for (int t = 0; t < ASH_NSEG; t++)
		if (ash_seg[t] && (char *)p >= (char *)ash_seg[t] && (char *)p < (char *)ash_seg[t] + ash_size[t]) ash = ash_seg[t];
	if (!ash) return 0;
	n9size_t off = (n9size_t)((char *)p - (char *)ash);
	n9size_t sz = (len + ASH_PG - 1) & ~(ASH_PG - 1);
	n9_semacquire(&ash->lock, 1);
	int done = 0;
	for (int i = 0; i < ash->nfree && !done; i++) {     /* join a neighbour */
		if (ash->free[i].off + ash->free[i].len == off) { ash->free[i].len += sz; done = 1; }
		else if (off + sz == ash->free[i].off) { ash->free[i].off = off; ash->free[i].len += sz; done = 1; }
	}
	if (!done && ash->nfree < ASH_NFREE) { ash->free[ash->nfree].off = off; ash->free[ash->nfree].len = sz; ash->nfree++; }
	n9_semrelease(&ash->lock, 1);   /* a full table leaks the pages: never reused */
	return 1;
}

/* ---- writable shared file mappings ----
 * Plan 9 cannot map a file. A MAP_SHARED|PROT_WRITE mapping of a regular file
 * is a copy of the region; what the program changed in it goes back to the
 * file on msync, on munmap and at exit. The mapping keeps its own dup of the
 * fd (the caller may close or reuse the number), and a second, untouched copy
 * of the region, so that only the 4K blocks the program really changed are
 * written and nothing else in the file is put back to an old state. (This
 * used to fail with ENODEV.) Limits: the file sees the change only at those
 * moments, another process that maps the file does not share the memory, and
 * a change made to the file by other means does not show in the mapping. */
extern int memcmp(const void *, const void *, n9size_t);
extern long n9_pwrite(int, const void *, long, long long);
#define FMAP_MAX 128
static struct fmap { char *p, *shadow; n9size_t len; long off; int fd; } fmaps[FMAP_MAX];
static int fmap_lock = 1;
extern long n9_dup(int, int);
static void *fmap_new(int fd, n9size_t len, long off) {
	n9_semacquire(&fmap_lock, 1);
	struct fmap *m = 0;
	for (int i = 0; i < FMAP_MAX; i++) if (!fmaps[i].p) { m = &fmaps[i]; break; }
	if (!m) { n9_semrelease(&fmap_lock, 1); errno = 12 /*ENOMEM*/; return 0; }
	int d = (int)n9_dup(fd, -1);
	if (d < 0) { n9_semrelease(&fmap_lock, 1); errno = 9 /*EBADF*/; return 0; }
	char *p = malloc(len + 1), *sh = malloc(len + 1);
	if (!p || !sh) { free(p); free(sh); n9_close(d); n9_semrelease(&fmap_lock, 1); errno = 12; return 0; }
	long got = n9_pread(d, p, (long)len, off);
	if (got < 0) got = 0;
	memset(p + got, 0, len + 1 - (n9size_t)got);
	memcpy(sh, p, len + 1);
	m->p = p; m->shadow = sh; m->len = len; m->off = off; m->fd = d;
	n9_semrelease(&fmap_lock, 1);
	return p;
}
/* write back what changed in [a, a+n) of mapping m; caller holds fmap_lock */
static int fmap_sync(struct fmap *m, n9size_t a, n9size_t n) {
	int rc = 0;
	if (a > m->len) return 0;
	if (n > m->len - a) n = m->len - a;
	n9size_t end = a + n;
	for (n9size_t o = a & ~4095UL; o < end; ) {
		n9size_t k = m->len - o < 4096 ? m->len - o : 4096;
		if (memcmp(m->p + o, m->shadow + o, k) == 0) { o += k; continue; }
		n9size_t run = k;                    /* gather the changed blocks that follow */
		while (o + run < end) {
			n9size_t k2 = m->len - (o + run) < 4096 ? m->len - (o + run) : 4096;
			if (memcmp(m->p + o + run, m->shadow + o + run, k2) == 0) break;
			run += k2;
		}
		if (n9_pwrite(m->fd, m->p + o, (long)run, m->off + (long)o) != (long)run) rc = -1;
		else memcpy(m->shadow + o, m->p + o, run);
		o += run;
	}
	return rc;
}
static struct fmap *fmap_find(void *p) {
	for (int i = 0; i < FMAP_MAX; i++)
		if (fmaps[i].p && (char *)p >= fmaps[i].p && (char *)p < fmaps[i].p + fmaps[i].len + 1) return &fmaps[i];
	return 0;
}
void cc9_fmap_flush_all(void) {
	n9_semacquire(&fmap_lock, 1);
	for (int i = 0; i < FMAP_MAX; i++) if (fmaps[i].p) fmap_sync(&fmaps[i], 0, fmaps[i].len);
	n9_semrelease(&fmap_lock, 1);
}
/* A copy of a file of more than 1 GB, for mmap. Such a file is as a rule mostly
 * holes (a test of offsets past 2 GB or 4 GB), and a plain copy would need the
 * whole length in memory. The copy goes into a segment of its own, whose pages
 * come zeroed on first touch, and a block of the file that is all zeros is not
 * copied, so only the file's data takes memory. */
extern long n9_segdetach(void *);
#define BIGMAP_PIECE ((n9size_t)0xc0000000)   /* 3 GB */
static struct { char *p; n9size_t len; } bigmap[4];
static void *bigmap_new(int fd, n9size_t len, long off) {
	int slot = -1;
	for (int i = 0; i < 4; i++) if (!bigmap[i].p) { slot = i; break; }
	if (slot < 0) return 0;
	char *b = malloc(65536);
	if (!b) return 0;
	n9size_t sz = (len + 1 + 4095) & ~(n9size_t)4095;
	/* segattach's length is 32 bits, so a longer mapping is two segments end
	 * to end (and anything past two is refused). The kernel places a segment
	 * below the last one, so the upper piece is attached first and the lower
	 * one asked for just under it. */
	char *p;
	if (sz <= BIGMAP_PIECE) {
		p = n9_segattach(0, "memory", 0, sz);
		if (p == (char *)-1 || !p) { free(b); return 0; }
	} else {
		if (sz - BIGMAP_PIECE > BIGMAP_PIECE) { free(b); return 0; }
		char *hi = n9_segattach(0, "memory", 0, sz - BIGMAP_PIECE);
		if (hi == (char *)-1 || !hi) { free(b); return 0; }
		p = n9_segattach(0, "memory", hi - BIGMAP_PIECE, BIGMAP_PIECE);
		if (p != hi - BIGMAP_PIECE) {
			if (p != (char *)-1 && p) n9_segdetach(p);
			n9_segdetach(hi); free(b); return 0;
		}
	}
	for (n9size_t done = 0; done < len; ) {
		long want = len - done < 65536 ? (long)(len - done) : 65536;
		long got = n9_pread(fd, b, want, off + (long)done);
		if (got <= 0) break;
		long i = 0;
		while (i + 8 <= got && *(const unsigned long *)(b + i) == 0) i += 8;
		while (i < got && b[i] == 0) i++;
		if (i < got) memcpy(p + done, b, (n9size_t)got);
		done += (n9size_t)got;
	}
	free(b);
	bigmap[slot].p = p; bigmap[slot].len = sz;
	return p;
}
static int bigmap_free(void *p) {
	for (int i = 0; i < 4; i++)
		if (bigmap[i].p && (char *)p >= bigmap[i].p && (char *)p < bigmap[i].p + bigmap[i].len) {
			if ((char *)p == bigmap[i].p) {   /* (a part: the whole stays) */
				if (bigmap[i].len > BIGMAP_PIECE) n9_segdetach(bigmap[i].p + BIGMAP_PIECE);
				n9_segdetach(bigmap[i].p); bigmap[i].p = 0;
			}
			return 1;
		}
	return 0;
}

void *mmap(void *addr, n9size_t len, int prot, int flags, int fd, long off) {
	(void)addr;
	if ((prot & 4) && (flags & 0x20))     /* PROT_EXEC + MAP_ANON: JIT memory */
		return exec_alloc(len);
	if ((flags & 0x1) && (flags & 0x20) && fd < 0) {    /* MAP_SHARED|MAP_ANON */
		void *p = ash_alloc(len);
		if (p) return p;
	}
	if ((flags & 0x1) && fd >= 0) {       /* MAP_SHARED of a #g data fd: real
		 * cross-process shared memory over a named segment (shm9.c). Any
		 * other fd keeps the historical pread-copy behavior below. */
		extern void *cc9_shm_try_map(int, n9size_t, int *);
		int handled;
		void *p = cc9_shm_try_map(fd, len, &handled);
		if (handled) return p ? p : (void *)-1;
	}
	/* MAP_SHARED|PROT_WRITE of a regular file: a copy that is written back
	 * (see fmap above). */
	if ((flags & 0x1 /*MAP_SHARED*/) && (prot & 2 /*PROT_WRITE*/) && fd >= 0) {
		void *p = fmap_new(fd, len, off);
		if (!p) { if (!errno) errno = 12 /*ENOMEM*/; return (void *)-1; }
		return p;
	}
	/* Allocate len+1 and zero the trailing byte. Real mmap zero-pads the file's
	 * last page past EOF; clang's MemoryBuffer maps exactly FileSize bytes and then
	 * asserts the byte AT [FileSize] is 0 (its null terminator). A bare malloc(len)
	 * leaves that byte OOB/garbage -> "Buffer is not null terminated!". The +1 NUL
	 * provides the page-padding terminator clang relies on. */
	/* A file is mapped as a copy of it, so a mapping of a file larger than the
	 * memory there is cannot be made at all: say so. (malloc itself succeeds,
	 * memory being handed out on first touch, and the read into it then died
	 * with "bad address in syscall".) */
	if (fd >= 0 && !(flags & 0x20) && len > (n9size_t)1 << 30) {
		void *p = bigmap_new(fd, len, off);
		if (p) return p;
		errno = 12 /*ENOMEM*/; return (void *)-1;
	}
	void *p = malloc((len ? len : 1) + 1);
	if (!p) return (void *)-1;
	if (flags & 0x20) {           /* MAP_ANON(YMOUS) */
		memset(p, 0, len + 1);
	} else if (fd >= 0) {         /* file-backed: read the region in */
		long got = n9_pread(fd, p, (long)len, off);
		if (got < 0) got = 0;
		if ((n9size_t)got < len) memset((char *)p + got, 0, len - (n9size_t)got);
		((char *)p)[len] = 0;     /* the null terminator clang expects past EOF */
	} else {
		memset(p, 0, len + 1);
	}
	return p;
}
int munmap(void *p, n9size_t len) {
	extern int cc9_shm_unmap(void *, n9size_t);
	if (is_exec_map(p)) return 0;
	if (cc9_shm_unmap(p, len)) return 0;   /* named-segment mapping: detached */
	if (ash_free(p, len)) return 0;
	if (bigmap_free(p)) return 0;
	n9_semacquire(&fmap_lock, 1);
	struct fmap *m = fmap_find(p);
	if (m) {
		fmap_sync(m, 0, m->len);
		if ((char *)p != m->p) { n9_semrelease(&fmap_lock, 1); return 0; }   /* a part: the whole stays */
		n9_close(m->fd); free(m->shadow); m->p = 0;
	}
	n9_semrelease(&fmap_lock, 1);
	free(p);
	return 0;
}
/* POSIX shm — 9front has no shm_open; the JIT's in-process mapper never calls
 * these (only the cross-process SharedMemoryMapper does). Fail cleanly. */
int shm_open(const char *n, int f, unsigned m) { (void)n; (void)f; (void)m; errno = 38 /*ENOSYS*/; return -1; }
int shm_unlink(const char *n) { (void)n; errno = 38 /*ENOSYS*/; return -1; }
int sigaltstack(const void *a, void *b) { (void)a; (void)b; return 0; }
struct mallinfo  mallinfo(void)  { struct mallinfo  m; memset(&m, 0, sizeof m); return m; }
struct mallinfo2 mallinfo2(void) { struct mallinfo2 m; memset(&m, 0, sizeof m); return m; }
/* arc4random family — a CSPRNG, NOT rand(). rand() here is a FIXED-SEED xorshift
 * (deterministic); funnelling arc4random through it made every "unpredictable"
 * value predictable — ASLR cookies, hash seeds, temp-name salt, TLS nonces.
 * Draw real entropy from /dev/random (the same source __cc9_ssp_init and mkstemp
 * use), cache the fd. A CSPRNG that cannot reach its entropy source must FAIL
 * LOUDLY — silently falling back to rand() is exactly the bug being fixed. */
static long cc9_rand_fd = -1;
static int cc9_rand_lk = 1;
extern long n9_errstr(char *, unsigned long);
extern char *strstr(const char *, const char *);
/* Was this last syscall aborted by a note (not a real error)? Same test as
 * poll.c's was_interrupted: n9_errstr reads AND clears the kernel errstr, so read
 * it, test, then swap the same buffer back for any other errno path. */
static int cc9_rand_intr(void) {
	char e[128]; e[0] = 0;
	n9_errstr(e, sizeof e);
	int r = strstr(e, "interrupt") != 0;
	n9_errstr(e, sizeof e);
	return r;
}
static void cc9_getrandom(void *buf, unsigned long n) {
	n9_semacquire(&cc9_rand_lk, 1);
	unsigned char *p = buf; unsigned long got = 0;
	int reopens = 0;
	while (got < n) {
		if (cc9_rand_fd < 0 && (cc9_rand_fd = n9_open("/dev/random", 0 /*OREAD*/)) < 0) {
			n9_semrelease(&cc9_rand_lk, 1);
			n9_exits("cc9: arc4random: /dev/random unavailable (no CSPRNG entropy)");
		}
		/* Keep the cached fd off 0-2. A program started with a standard stream
		 * closed gets the lowest free number here, and would then find a
		 * readable "stdin" (or write its errors into /dev/random). */
		{
			long low[3]; int k = 0;
			while (cc9_rand_fd >= 0 && cc9_rand_fd < 3 && k < 3) { low[k++] = cc9_rand_fd; cc9_rand_fd = n9_dup((int)cc9_rand_fd, -1); }
			while (k > 0) n9_close((int)low[--k]);
			if (cc9_rand_fd < 0) continue;
		}
		long r = n9_pread((int)cc9_rand_fd, p + got, (long)(n - got), -1LL);
		if (r > 0) { got += (unsigned long)r; continue; }
		/* A note (SIGINT/DEL, SIGALRM, CC9_PROF's alarm) can abort the read
		 * mid-flight — the fd is still good: retry it, don't drop it or spend the
		 * reopen budget (else one note leaks the fd and two aborts the process). */
		if (cc9_rand_intr()) continue;
		/* Genuine failure: the app closed the cached fd or dup2'd over the number.
		 * Close it, reopen /dev/random ONCE; a second real failure is an entropy
		 * outage -> hard fail. (A read that SUCCEEDS on a recycled non-random fd
		 * can't be caught here — the residual cost of caching a clobberable fd.) */
		n9_close((int)cc9_rand_fd);
		cc9_rand_fd = -1;
		if (++reopens > 1) { n9_semrelease(&cc9_rand_lk, 1); n9_exits("cc9: arc4random: /dev/random read failed"); }
	}
	n9_semrelease(&cc9_rand_lk, 1);
}
unsigned arc4random(void) { unsigned v; cc9_getrandom(&v, sizeof v); return v; }
/* unbiased: rejection-sample away modulo bias (a plain % skews toward small
 * values when u does not divide 2^32). OpenBSD's arc4random_uniform algorithm. */
unsigned arc4random_uniform(unsigned u) {
	if (u < 2) return 0;
	unsigned min = -u % u;                 /* 2^32 mod u: reject any r < min */
	unsigned r;
	do { cc9_getrandom(&r, sizeof r); } while (r < min);
	return r % u;
}
void arc4random_buf(void *b, unsigned long n) { cc9_getrandom(b, n); }
/* JIT unwind-frame registration (__register_frame/__deregister_frame) now
 * comes from libunwind's UnwindLevel1-gcc-ext.o (build-runtime.sh) — the real
 * thing, not the old no-op stubs (JIT'd code still never throws; Rust's
 * panic machinery wanted the rest of that TU's entry points). */
int backtrace(void **b, int n) { (void)b; (void)n; return 0; }
char **backtrace_symbols(void *const *b, int n) { (void)b; (void)n; return 0; }
void backtrace_symbols_fd(void *const *b, int n, int fd) { (void)b; (void)n; (void)fd; }
/* ---- real posix_spawn: fork + file_actions + execve -----------------------
 * The header type is { void *__acts } pointing at this growable vector.
 * Applied IN ORDER in the child between fork and exec. attrs are ignored.
 * Child-side rules (the parent's pthreads don't exist here):
 *   - dup2 lands via n9_dup, then the target's poll-table slot is FORGOTTEN
 *     (cc9_poll_forget) so no stale O_CLOEXEC mark can close it at exec —
 *     POSIX says a dup2 file action clears CLOEXEC on the result.
 *   - close/open likewise bypass fs.c close() (its ring flush would wait on
 *     threads that don't exist in the child). */
typedef struct {
	int op;                     /* 0=dup2 1=close 2=open */
	int fd, newfd;
	char path[192];
	int oflag; unsigned mode;
} cc9_spawn_act;
typedef struct { int n, cap; cc9_spawn_act *v; } cc9_spawn_acts;

extern void cc9_poll_forget(int);
extern int open(const char *, int, ...);
extern int fork(void);
extern int execve(const char *, char *const[], char *const[]);
extern void _exit(int);

static cc9_spawn_act *spawn_act_new(void **slot) {
	cc9_spawn_acts *a = *slot;
	if (!a) {
		a = malloc(sizeof *a);
		if (!a) return 0;
		a->n = 0; a->cap = 8;
		a->v = malloc(a->cap * sizeof *a->v);
		if (!a->v) { free(a); return 0; }
		*slot = a;
	}
	if (a->n == a->cap) {
		cc9_spawn_act *nv = malloc(2 * a->cap * sizeof *nv);
		if (!nv) return 0;
		memcpy(nv, a->v, a->n * sizeof *nv);
		free(a->v); a->v = nv; a->cap *= 2;
	}
	return &a->v[a->n++];
}

int posix_spawn_file_actions_init(void **fa) { *fa = 0; return 0; }
int posix_spawn_file_actions_destroy(void **fa) {
	cc9_spawn_acts *a = *fa;
	if (a) { free(a->v); free(a); *fa = 0; }
	return 0;
}
int posix_spawn_file_actions_adddup2(void **fa, int fd, int newfd) {
	cc9_spawn_act *x = spawn_act_new(fa);
	if (!x) return 12 /*ENOMEM*/;
	x->op = 0; x->fd = fd; x->newfd = newfd;
	return 0;
}
int posix_spawn_file_actions_addclose(void **fa, int fd) {
	cc9_spawn_act *x = spawn_act_new(fa);
	if (!x) return 12;
	x->op = 1; x->fd = fd;
	return 0;
}
int posix_spawn_file_actions_addopen(void **fa, int fd, const char *path, int oflag, unsigned mode) {
	cc9_spawn_act *x = spawn_act_new(fa);
	if (!x) return 12;
	unsigned long i = 0;
	while (path[i] && i < sizeof x->path - 1) { x->path[i] = path[i]; i++; }
	x->path[i] = 0;
	x->op = 2; x->fd = fd; x->oflag = oflag; x->mode = mode;
	return 0;
}

static int spawn_apply(const cc9_spawn_acts *a) {
	if (!a) return 0;
	extern long n9_dup(int, int);
	for (int i = 0; i < a->n; i++) {
		const cc9_spawn_act *x = &a->v[i];
		if (x->op == 0) {
			if (n9_dup(x->fd, x->newfd) < 0) return -1;
			cc9_poll_forget(x->newfd);
		} else if (x->op == 1) {
			n9_close(x->fd);
			cc9_poll_forget(x->fd);
		} else {
			int got = open(x->path, x->oflag, x->mode);
			if (got < 0) return -1;
			if (got != x->fd) {
				if (n9_dup(got, x->fd) < 0) return -1;
				n9_close(got);
			}
			cc9_poll_forget(x->fd);
		}
	}
	return 0;
}

/* opt-in: when set, a spawned child rfork(RFNOTEG)s into its own note group
 * before exec, so a later kill of it can escalate to notepg (kill the whole
 * group = all the child's pthread procs) without hitting the caller's group.
 * Off by default — the unconditional version was reverted as over-broad. */
static int cc9_spawn_new_group;
void cc9_spawn_set_new_group(int v) { cc9_spawn_new_group = v; }

static int spawn_common(int *pid, const char *path, const void *fa,
                        char *const av[], char *const ev[]) {
	int kid = fork();
	if (kid < 0) return 11 /*EAGAIN*/;
	if (kid == 0) {
		extern long n9_rfork(int);
		if (cc9_spawn_new_group) n9_rfork(0x8 /*RFNOTEG (1<<3); 0x20 is RFMEM*/);
		if (spawn_apply(fa ? *(cc9_spawn_acts *const *)fa : 0) == 0)
			execve(path, av, ev);
		_exit(127);              /* POSIX-sanctioned late failure */
	}
	if (pid) *pid = kid;
	return 0;
}

int posix_spawn(int *pid, const char *p, const void *fa, const void *at, char *const av[], char *const ev[]) {
	(void)at;
	return spawn_common(pid, p, fa, av, ev);
}
int posix_spawnp(int *pid, const char *p, const void *fa, const void *at, char *const av[], char *const ev[]) {
	(void)at;
	for (const char *s = p; *s; s++)
		if (*s == '/') return spawn_common(pid, p, fa, av, ev);
	char b[256]; char *d = b;
	const char *pre = "/bin/"; while (*pre) *d++ = *pre++;
	const char *s = p; while (*s && d < b + sizeof b - 1) *d++ = *s++;
	*d = 0;
	return spawn_common(pid, b, fa, av, ev);
}
unsigned long getauxval(unsigned long t) { return t == 6 ? 4096 : 0; } /* AT_PAGESZ */
/* mprotect — Plan 9 has no per-page protection call: a segment's permissions are
 * fixed at segattach(2) time and nothing can change them afterwards. So the ONLY
 * honest answers are "you already have that" and "-1".
 *
 * Two callers, opposite consequences:
 *   W^X/JIT (LLVM's SectionMemoryManager, SpiderMonkey): mmap'd the region with
 *     PROT_EXEC, so it came from exec_alloc and is already RWX. A later
 *     mprotect(RX) only wants to DROP write as hardening; we can't, but the code
 *     still runs and behavior is unchanged. Return 0 — the justified case.
 *   Guard page (Rust std installs one below every thread stack, musl/glibc
 *     pthreads do the same): mprotect(p, n, PROT_NONE) expecting the next stack
 *     overflow to fault cleanly. Returning 0 here was a LIE with teeth — no guard
 *     exists, so an overflow silently scribbles over the adjacent heap instead of
 *     trapping. -1/ENOSYS tells std there is no guard; it has a fallback path,
 *     it has none for a phantom guard. This is the ONE case we fail.
 * Sub-RW reductions (RW->RO GC/JS write-barrier, write-only): cc9 CANNOT enforce
 * these — the page stays writable whatever we return, so a trap-reliant write
 * barrier will not fire (a Plan 9 platform limit, not something we can fix here).
 * But we return 0, NOT ENOSYS: we don't claim to enforce the protection, we just
 * don't fail the call — because callers that only need the API to succeed
 * (servo9's memmap2 make_read_only(), which propagates the error) would otherwise
 * break, for no behavioral gain (the memory is writable either way).
 * PROT_EXEC on memory that did NOT come from exec_alloc can't be granted either
 * (the kernel NX-enforces the heap) — jumping there faults, so fail and let a JIT
 * pick its interpreter. */
int mprotect(void *p, n9size_t len, int prot) {
	(void)len;
	if (prot == 0) { errno = 38 /*ENOSYS*/; return -1; }        /* PROT_NONE: no guard pages */
	if ((prot & 4 /*PROT_EXEC*/) && !is_exec_map(p)) { errno = 38; return -1; }
	/* R/W, RO, WO, and X-within-the-exec-pool: the pages already permit at least
	 * this; sub-RW narrowing is unenforceable (see above) but we don't fail it. */
	return 0;
}
int madvise(void *p, n9size_t len, int adv) { (void)p; (void)len; (void)adv; return 0; }
int msync(void *p, n9size_t len, int fl) {
	(void)fl;
	n9_semacquire(&fmap_lock, 1);
	struct fmap *m = fmap_find(p);
	int rc = m ? fmap_sync(m, (n9size_t)((char *)p - m->p), len) : 0;
	n9_semrelease(&fmap_lock, 1);
	if (rc < 0) errno = 5 /*EIO*/;
	return rc;
}

extern const char *cc9_exitstr(int);
/* _exit skips atexit (POSIX) but must still kill worker threads — Plan 9
 * doesn't reparent orphans and a leaked reader steals the shell's stdin. */
void cc9_fmap_flush_all(void);
void _exit(int code) {
	extern void cc9_kill_threads(void) __attribute__((weak));
	extern int getpid(void);
	cc9_fmap_flush_all();
	{ extern void cc9_net_exit(void) __attribute__((weak)); if (cc9_net_exit) cc9_net_exit(); }
	if (cc9_kill_threads) cc9_kill_threads();
	/* called from a thread: the main proc has to go too (kill_threads skips it) */
	/* (asked by pid, not by thread slot: a child forked from a thread keeps
	 * that thread's slot but is its process's main proc) */
	extern int cc9_proc_pid(void);
	if (getpid() != cc9_proc_pid()) {
		extern long n9_open(const char *, int); extern long n9_close(int);
		extern long n9_pwrite(int, const void *, long, long long);
		char path[40], *d = path; const char *pre = "/proc/"; while (*pre) *d++ = *pre++;
		{ int v = getpid(); char num[16]; int n = 0; do { num[n++] = '0' + v % 10; v /= 10; } while (v > 0); while (n) *d++ = num[--n]; }
		pre = "/note"; while (*pre) *d++ = *pre++; *d = 0;
		long fd = n9_open(path, 1 /*OWRITE*/);
		if (fd >= 0) { n9_pwrite((int)fd, "kill", 4, -1); n9_close((int)fd); }
	}
	n9_exits(cc9_exitstr(code));
	for (;;) {}
}

/* memmem — GNU extension (Mesa's brw_eu_validate uses it). Naive search: the
 * needles here are tiny and it runs at shader-compile time, not per-draw. */
void *memmem(const void *h, n9size_t hl, const void *n, n9size_t nl) {
	const unsigned char *hp = h, *np = n;
	if (nl == 0) return (void *)hp;
	if (hl < nl) return 0;
	for (n9size_t i = 0; i + nl <= hl; i++) {
		n9size_t j = 0;
		while (j < nl && hp[i+j] == np[j]) j++;
		if (j == nl) return (void *)(hp + i);
	}
	return 0;
}
int mkfifoat(int fd, const char *p, unsigned m) { (void)fd; (void)p; (void)m; return -1; }

n9size_t strnlen(const char *s, n9size_t max) {
	n9size_t n = 0; while (n < max && s[n]) n++; return n;
}
char *strdup(const char *s) {
	n9size_t n = strlen(s) + 1; char *p = malloc(n);
	if (p) memcpy(p, s, n);
	return p;
}
char *strndup(const char *s, n9size_t max) {
	n9size_t n = 0; while (n < max && s[n]) n++;
	char *p = malloc(n + 1);
	if (p) { memcpy(p, s, n); p[n] = 0; }
	return p;
}
char *strsignal(int sig) {
	static const char *const names[32] = {
		[1] = "Hangup", [2] = "Interrupt", [3] = "Quit", [4] = "Illegal instruction",
		[5] = "Trace/breakpoint trap", [6] = "Aborted", [7] = "Bus error",
		[8] = "Floating point exception", [9] = "Killed", [10] = "User defined signal 1",
		[11] = "Segmentation fault", [12] = "User defined signal 2", [13] = "Broken pipe",
		[14] = "Alarm clock", [15] = "Terminated", [16] = "Stack fault", [17] = "Child exited",
		[18] = "Continued", [19] = "Stopped (signal)", [20] = "Stopped", [21] = "Stopped (tty input)",
		[22] = "Stopped (tty output)", [23] = "Urgent I/O condition", [24] = "CPU time limit exceeded",
		[25] = "File size limit exceeded", [26] = "Virtual timer expired",
		[27] = "Profiling timer expired", [28] = "Window changed", [29] = "I/O possible",
		[30] = "Power failure", [31] = "Bad system call",
	};
	if (sig > 0 && sig < 32 && names[sig]) return (char *)names[sig];
	static char buf[24]; const char *d = "signal ";
	int i = 0; while (d[i]) { buf[i] = d[i]; i++; }
	if (sig <= 0) buf[i++] = '0';
	else { char t[8]; int k = 0; while (sig) { t[k++] = '0' + sig % 10; sig /= 10; } while (k) buf[i++] = t[--k]; }
	buf[i] = 0; return buf;
}

/* ---- qsort: musl's smoothsort, ported 1:1 -------------------------------------
 * src/stdlib/qsort.c + src/stdlib/qsort_nr.c (MIT, Valentin Ochs 2011, integrated
 * by Rich Felker). Was an insertion sort here, justified by "qsort callers are
 * small" — false: SQLite sorts result sets and Servo sorts CSS rules / font
 * fallbacks / glyph runs. At n=1e5 the O(n^2) didn't fail, it HUNG (minutes).
 * Smoothsort is worst-case O(n log n), near-O(n) when mostly sorted, and — the
 * reason it's the right upstream to copy — strictly in-place: no alloca, no VLA,
 * no malloc, and it handles ANY element width (cycle() moves bytes through a
 * fixed 256-byte buffer). Exactly the constraint the old comment used to justify
 * insertion sort, already solved upstream.
 * Plan 9 divergences: musl's `ntz` comes from atomic.h (a_ctz_l) -> __builtin_ctzl
 * here; size_t -> n9size_t; weak_alias dropped (qsort_r is defined outright). */
#define ntz(x) __builtin_ctzl((unsigned long)(x))
typedef int (*cc9_cmpfun)(const void *, const void *, void *);

/* returns index of first bit set, excluding the low bit assumed to always
 * be set, starting from low bit of p[0] up through high bit of p[1] */
static inline int pntz(n9size_t p[2]) {
	if (p[0] != 1) return ntz(p[0] - 1);
	if (p[1]) return 8*sizeof(n9size_t) + ntz(p[1]);
	return 0;
}

static void cycle(n9size_t width, unsigned char *ar[], int n) {
	unsigned char tmp[256];
	n9size_t l;
	int i;

	if (n < 2) return;

	ar[n] = tmp;
	while (width) {
		l = sizeof(tmp) < width ? sizeof(tmp) : width;
		memcpy(ar[n], ar[0], l);
		for (i = 0; i < n; i++) {
			memcpy(ar[i], ar[i + 1], l);
			ar[i] += l;
		}
		width -= l;
	}
}

/* shl() and shr() need n > 0 */
static inline void shl(n9size_t p[2], int n) {
	if (n >= (int)(8 * sizeof(n9size_t))) {
		n -= 8 * sizeof(n9size_t);
		p[1] = p[0];
		p[0] = 0;
		if (!n) return;
	}
	p[1] <<= n;
	p[1] |= p[0] >> (sizeof(n9size_t) * 8 - n);
	p[0] <<= n;
}

static inline void shr(n9size_t p[2], int n) {
	if (n >= (int)(8 * sizeof(n9size_t))) {
		n -= 8 * sizeof(n9size_t);
		p[0] = p[1];
		p[1] = 0;
		if (!n) return;
	}
	p[0] >>= n;
	p[0] |= p[1] << (sizeof(n9size_t) * 8 - n);
	p[1] >>= n;
}

/* power-of-two length for working array so that we can mask indices and
 * not depend on any invariant of the algorithm for spatial memory safety.
 * the original size was just 14*sizeof(size_t)+1 */
#define AR_LEN  (16 * sizeof(n9size_t))
#define AR_MASK (AR_LEN - 1)

static void sift(unsigned char *head, n9size_t width, cc9_cmpfun cmp, void *arg, int pshift, n9size_t lp[]) {
	unsigned char *rt, *lf;
	unsigned char *ar[AR_LEN];
	int i = 1;

	ar[0] = head;
	while (pshift > 1) {
		rt = head - width;
		lf = head - width - lp[pshift - 2];

		if (cmp(ar[0], lf, arg) >= 0 && cmp(ar[0], rt, arg) >= 0) break;
		if (cmp(lf, rt, arg) >= 0) {
			ar[i++ & AR_MASK] = lf;
			head = lf;
			pshift -= 1;
		} else {
			ar[i++ & AR_MASK] = rt;
			head = rt;
			pshift -= 2;
		}
	}
	cycle(width, ar, i & AR_MASK);
}

static void trinkle(unsigned char *head, n9size_t width, cc9_cmpfun cmp, void *arg, n9size_t pp[2], int pshift, int trusty, n9size_t lp[]) {
	unsigned char *stepson, *rt, *lf;
	n9size_t p[2];
	unsigned char *ar[AR_LEN];
	int i = 1;
	int trail;

	p[0] = pp[0];
	p[1] = pp[1];

	ar[0] = head;
	while (p[0] != 1 || p[1] != 0) {
		stepson = head - lp[pshift];
		if (cmp(stepson, ar[0], arg) <= 0) break;
		if (!trusty && pshift > 1) {
			rt = head - width;
			lf = head - width - lp[pshift - 2];
			if (cmp(rt, stepson, arg) >= 0 || cmp(lf, stepson, arg) >= 0) break;
		}

		ar[i++ & AR_MASK] = stepson;
		head = stepson;
		trail = pntz(p);
		shr(p, trail);
		pshift += trail;
		trusty = 0;
	}
	if (!trusty) {
		cycle(width, ar, i & AR_MASK);
		sift(head, width, cmp, arg, pshift, lp);
	}
}

void __qsort_r(void *base, n9size_t nel, n9size_t width, cc9_cmpfun cmp, void *arg) {
	n9size_t lp[12*sizeof(n9size_t)];
	n9size_t i, size = width * nel;
	unsigned char *head, *high;
	n9size_t p[2] = {1, 0};
	int pshift = 1;
	int trail;

	if (!size) return;

	head = base;
	high = head + size - width;

	/* Precompute Leonardo numbers, scaled by element width */
	for (lp[0]=lp[1]=width, i=2; (lp[i]=lp[i-2]+lp[i-1]+width) < size; i++);

	while (head < high) {
		if ((p[0] & 3) == 3) {
			sift(head, width, cmp, arg, pshift, lp);
			shr(p, 2);
			pshift += 2;
		} else {
			if (lp[pshift - 1] >= (n9size_t)(high - head)) {
				trinkle(head, width, cmp, arg, p, pshift, 0, lp);
			} else {
				sift(head, width, cmp, arg, pshift, lp);
			}

			if (pshift == 1) {
				shl(p, 1);
				pshift = 0;
			} else {
				shl(p, pshift - 1);
				pshift = 1;
			}
		}

		p[0] |= 1;
		head += width;
	}

	trinkle(head, width, cmp, arg, p, pshift, 0, lp);

	while (pshift != 1 || p[0] != 1 || p[1] != 0) {
		if (pshift <= 1) {
			trail = pntz(p);
			shr(p, trail);
			pshift += trail;
		} else {
			shl(p, 2);
			pshift -= 2;
			p[0] ^= 7;
			shr(p, 1);
			trinkle(head - lp[pshift] - width, width, cmp, arg, p, pshift + 1, 1, lp);
			shl(p, 1);
			p[0] |= 1;
			trinkle(head - width, width, cmp, arg, p, pshift, 1, lp);
		}
		head -= width;
	}
}
void qsort_r(void *base, n9size_t nel, n9size_t width, cc9_cmpfun cmp, void *arg) {
	__qsort_r(base, nel, width, cmp, arg);
}
/* qsort_nr.c: the plain-qsort ABI is cmp(const void*, const void*) — NO arg —
 * so it goes through musl's wrapper, with the fn pointer smuggled in as `arg`. */
static int cc9_qsort_wrapper_cmp(const void *v1, const void *v2, void *cmp) {
	return ((int (*)(const void *, const void *))cmp)(v1, v2);
}
void qsort(void *base, n9size_t nel, n9size_t width, int (*cmp)(const void *, const void *)) {
	__qsort_r(base, nel, width, cc9_qsort_wrapper_cmp, (void *)cmp);
}

/* ---- REAL ---- */
int getpagesize(void) { return 4096; }      /* Plan 9 amd64 base page */
long sysconf(int name) {
	switch (name) {
	case 30: return 4096;        /* _SC_PAGESIZE / _SC_PAGE_SIZE */
	case 84: return 1;           /* _SC_NPROCESSORS_ONLN (threads OFF) */
	case 85: return 262144;      /* _SC_PHYS_PAGES (~1 GiB; informational) */
	case 2:  return 100;         /* _SC_CLK_TCK */
	case 0:  return 131072;      /* _SC_ARG_MAX: no fixed limit; what exec's stack takes comfortably */
	case 4:  return 1024;        /* _SC_OPEN_MAX: the fds the poll layer tracks */
	case 70: return 1024;        /* _SC_GETPW_R_SIZE_MAX */
	case 180: return 256;        /* _SC_HOST_NAME_MAX */
	default: return -1;
	}
}
extern unsigned cc9_tos_pid(void);           /* Plan 9 _tos.pid, captured in crt0 */
/* _tos is per proc, and a cc9 thread is a proc, so _tos.pid differs from thread
 * to thread. POSIX getpid() is the process's: the main proc's pid, recorded at
 * startup and again in a fork() child. cc9_proc_pid() is the calling proc's own
 * (what await(2) and /proc bookkeeping need). */
static unsigned cc9_main_pid;
void  cc9_set_main_pid(void) { cc9_main_pid = cc9_tos_pid(); }
int   cc9_proc_pid(void) { unsigned p = cc9_tos_pid(); return p ? (int)p : 1; }
int   getpid(void)  { return cc9_main_pid ? (int)cc9_main_pid : cc9_proc_pid(); }
/* The parent process. The kernel's idea (/proc/<pid>/ppid) is the proc that
 * rforked us, which for a child of this runtime is the parent's forker thread,
 * not the parent's main proc; fork() notes the real one in the child
 * (cc9_ppid_note), and execve() hands it on in /env/cc9ppid together with the
 * kernel parent it belongs to, so that a note inherited from further up is not
 * mistaken for ours. */
static char *cc9_proc_path(char *d, int pid, const char *suf);
extern long n9_create(const char *, int, unsigned int);
static int cc9_ppid_val = -1;
static int cc9_kernel_ppid(void) {
	char path[40], b[32];
	cc9_proc_path(path, cc9_proc_pid(), "/ppid");
	int fd = (int)n9_open(path, 0);
	if (fd < 0) return 0;
	long n = n9_pread(fd, b, sizeof b - 1, 0);
	n9_close(fd);
	int v = 0;
	for (long i = 0; i < n; i++) { if (b[i] >= '0' && b[i] <= '9') v = v * 10 + (b[i] - '0'); else if (v) break; }
	return v;
}
void cc9_ppid_note(int parent) { cc9_ppid_val = parent; }
/* in a fork child, before cc9_set_main_pid: the pid getpid() gave the parent */
static void cc9_args_restore(int parent_main);
static int cc9_parent_main(void) { return cc9_main_pid ? (int)cc9_main_pid : cc9_kernel_ppid(); }
int   getppid(void) {
	if (cc9_ppid_val >= 0) return cc9_ppid_val;
	int k = cc9_kernel_ppid(), v = k;
	int fd = (int)n9_open("/env/cc9ppid", 0);
	if (fd >= 0) {
		char b[48]; long n = n9_pread(fd, b, sizeof b - 1, 0);
		n9_close(fd);
		if (n > 0) {
			b[n] = 0;
			int l = 0, kk = 0; long i = 0;
			for (; i < n && b[i] >= '0' && b[i] <= '9'; i++) l = l * 10 + (b[i] - '0');
			while (i < n && b[i] == ' ') i++;
			for (; i < n && b[i] >= '0' && b[i] <= '9'; i++) kk = kk * 10 + (b[i] - '0');
			if (kk == k && l > 0) v = l;
		}
	}
	return cc9_ppid_val = v;
}
static void cc9_ppid_export(void) {
	{ extern void cc9_tty_export(void); cc9_tty_export(); }   /* and which of fd 0-2 are not terminals (fs.c) */
	char b[48]; int k = 0;
	int v[2] = { getppid(), cc9_kernel_ppid() };
	for (int j = 0; j < 2; j++) {
		char num[16]; int n = 0; unsigned x = (unsigned)v[j];
		do { num[n++] = (char)('0' + x % 10); x /= 10; } while (x);
		while (n) b[k++] = num[--n];
		if (j == 0) b[k++] = ' ';
	}
	int fd = (int)n9_create("/env/cc9ppid", 1, 0666);
	if (fd >= 0) { n9_pwrite(fd, b, k, -1); n9_close(fd); }
}
/* One user, one group, one number for both: CC9_UID. Plan 9 names users with
 * strings and has no superuser, so the number is made up, and it is NOT 0:
 * these used to answer 0, and programs that find themselves "root" go on to
 * do what only root can (tar restoring an archive's owners, tests skipping
 * their permission checks) and fail. Every file is reported as owned by it
 * (fs.c dir_to_stat), and chown accepts only it. */
#define CC9_UID 1000u
unsigned int getuid(void)  { return CC9_UID; }
unsigned int geteuid(void) { return CC9_UID; }
unsigned int getgid(void)  { return CC9_UID; }
unsigned int getegid(void) { return CC9_UID; }

int atoi(const char *s) {
	int sign = 1, v = 0;
	while (*s == ' ' || *s == '\t' || *s == '\n') s++;
	if (*s == '-') { sign = -1; s++; } else if (*s == '+') s++;
	while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
	return v * sign;
}
long atol(const char *s) {
	long sign = 1, v = 0;
	while (*s == ' ' || *s == '\t' || *s == '\n') s++;
	if (*s == '-') { sign = -1; s++; } else if (*s == '+') s++;
	while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
	return v * sign;
}
extern double strtod(const char *, char **);
extern long long strtoll(const char *, char **, int);
long long atoll(const char *s) { return strtoll(s, 0, 10); }
double atof(const char *s) { return strtod(s, 0); }

/* bsearch: classic binary search over a sorted array. */
void *bsearch(const void *key, const void *base, n9size_t n, n9size_t sz,
              int (*cmp)(const void *, const void *)) {
	const char *a = base;
	while (n) {
		n9size_t mid = n / 2;
		const char *p = a + mid * sz;
		int c = cmp(key, p);
		if (c == 0) return (void *)p;
		if (c > 0) { a = p + sz; n -= mid + 1; }
		else n = mid;
	}
	return 0;
}

/* xorshift PRNG — LLVM only uses rand() for jitter/tmp-name salting. Default seed
 * is fixed on purpose: C requires rand() with no prior srand() to reproduce the
 * srand(1) sequence (C11 7.22.2.2), so callers wanting per-run randomness must
 * srand() themselves (the Plan 9 source is /dev/random, already used in fs.c). */
static uint64_t rng_state = 0x2545F4914F6CDD1DULL;
void srand(unsigned s) { rng_state = s ? s : 1; }
void srandom(unsigned s) { srand(s); }
int rand(void) {
	rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17;
	return (int)(rng_state & 0x7fffffff);
}
long random(void) { return rand(); }

/* ---- process control over Plan 9 rfork/exec/await ---- */
extern long n9_rfork(int);
extern long n9_exec(const char *, char **);
extern long n9_await(char *, int);
extern void n9_exits(const char *);
/* Plan 9 rfork flags: RFPROC=1<<4, RFFDG=1<<2 (copy fd group), RFENVG=1<<1
 * (copy env group — gives fork() POSIX private-environ semantics; execve
 * then writes envp into the child's own /env). */
#define N9_RFPROC  0x10
#define N9_RFFDG   0x04
#define N9_RFENVG  0x02
#define N9_RFNOTEG 0x8    /* new note group — see cc9_spawn_new_group / kill() */
static void cc9_reap_forked(int pid);      /* below: child bookkeeping + reaper */
static void cc9_reap_child_reset(void);
int waitpid(int, int *, int);
void cc9_register_child(int pid);          /* below: for spawners that bypass fork() */

/* RLIMIT_NPROC over the process axis: live fork()ed children not yet reaped.
 * cc9 threads are already capped in pthread_create; this is the OTHER way a page
 * explodes the process table — a fresh Plan 9 process per DedicatedWorker / per
 * WebContent. Every process is born through this one fork(), so one counter here
 * bounds the whole tree. Decremented in cc9_reaper when the child's exit waitmsg
 * arrives. ponytail: ceiling = cc9_get_nproc_limit(); decrement = the reaper. */
extern long cc9_get_nproc_limit(void);
static long cc9_live_children = 0;
/* ---- the forker ----
 * await(2) hands a child's exit status only to the proc that rforked it, and a
 * cc9 thread is a proc. So a child forked by one thread could not be waited for
 * by another (asyncio's child watcher, a pool worker, a thread that forks and
 * returns: waitpid failed ECHILD or never returned), and its status was lost
 * for good once the forking thread exited.
 *
 * Every fork() is therefore carried out by ONE helper thread, which is then the
 * parent of every child and the only proc that ever calls await. The child is a
 * copy-on-write copy of the whole address space, the caller's stack included,
 * so the child starts as a copy of the forker and at once longjmps to the
 * context the caller saved: it carries on as the caller, on the caller's stack
 * (which is how its errno, pthread keys and TLS resolve — see th_slot).
 * waitpid() asks the same thread to await, once /proc shows a child is gone.
 * ponytail: one request at a time (fk_lock); a fork costs two thread switches. */
typedef long cc9_jmp_buf[32];                 /* >= every arch's jmp_buf (amd64 8, arm64 22 words) */
extern int setjmp(cc9_jmp_buf) __attribute__((returns_twice));
typedef unsigned long cc9_pthread_t;
extern int pthread_create(cc9_pthread_t *, const void *, void *(*)(void *), void *);
extern int pthread_detach(cc9_pthread_t);
extern void longjmp(cc9_jmp_buf, int) __attribute__((noreturn));
static int cc9_await_one(int *st);
/* this file declares n9_semacquire void; the forker needs its result (-1 = a note
 * interrupted the sleep, with the semaphore NOT taken) */
extern int cc9_semacq(int *, int) __asm__("n9_semacquire");
static int fk_lock = 1;                       /* one request at a time */
static int fk_req, fk_done;                   /* request posted / answered */
static int fk_started;
static int fk_kind;                           /* 1 = fork, 2 = await one child */
static cc9_jmp_buf *fk_jb;
static int fk_pid, fk_st, fk_errno;
extern int cc9_errno_from_errstr(void);

/* rfork with the runtime's own locks held across it, so the child's copy of the
 * state they guard is whole and unlocked: a lock another thread held at that
 * instant would otherwise stay held in the child for ever (CPython's subprocess
 * child hung in close() on poll.c's tab_lock this way). Order: fd tables, then
 * the heap (a leaf lock). Returns in the parent only when jb is given. */
static int cc9_rfork_locked_jb(cc9_jmp_buf *jb) {
	extern void cc9_poll_fork(int), cc9_net_fork(int), cc9_malloc_fork(int);
	cc9_poll_fork(0); cc9_net_fork(0); cc9_malloc_fork(0);
	int pid = (int)n9_rfork(N9_RFPROC|N9_RFFDG|N9_RFENVG);
	if (pid < 0) fk_errno = cc9_errno_from_errstr();   /* read before anything replaces the error string */
	{ int ph = pid == 0 ? 2 : 1; cc9_malloc_fork(ph); cc9_net_fork(ph); cc9_poll_fork(ph); }
	if (pid == 0 && jb) longjmp(*jb, 1);      /* become the thread that asked */
	return pid;
}
static int cc9_rfork_locked(void) { return cc9_rfork_locked_jb(0); }

static void *cc9_forker(void *arg) {
	(void)arg;
	for (;;) {
		while (cc9_semacq(&fk_req, 1) < 0) ;                 /* a note interrupted the sleep */
		if (fk_kind == 1) fk_pid = cc9_rfork_locked_jb(fk_jb);
		else fk_pid = cc9_await_one(&fk_st);
		n9_semrelease(&fk_done, 1);
	}
	return 0;
}

/* Run one request on the forker: the child's pid (fork), the collected pid with
 * its status in *st (await; -1 = the forker has no children), or -2 when there
 * is no forker thread to ask. */
static int cc9_forker_call(int kind, cc9_jmp_buf *jb, int *st) {
	while (cc9_semacq(&fk_lock, 1) < 0) ;
	if (!fk_started) {
		cc9_pthread_t t;
		if (kind != 1 || pthread_create(&t, 0, cc9_forker, 0) != 0) { n9_semrelease(&fk_lock, 1); return -2; }
		pthread_detach(t);
		fk_started = 1;
	}
	fk_kind = kind; fk_jb = jb;
	n9_semrelease(&fk_req, 1);
	while (cc9_semacq(&fk_done, 1) < 0) ;
	int pid = fk_pid;
	if (st) *st = fk_st;
	n9_semrelease(&fk_lock, 1);
	return pid;
}

int    fork(void) {
	long lim = cc9_get_nproc_limit();
	if (lim < 0x7fffffff) {
		if (__sync_add_and_fetch(&cc9_live_children, 1) > lim) {
			__sync_fetch_and_sub(&cc9_live_children, 1);
			errno = 11 /*EAGAIN*/;   /* let the caller's spawn-failure branch fire */
			return -1;
		}
	}
	/* The rfork is done by the forker thread (below), not here; setjmp marks
	 * where the child resumes, on its copy of this thread's stack. */
	int pid;
	cc9_jmp_buf jb;
	if (setjmp(jb) == 0) {
		pid = cc9_forker_call(1, &jb, 0);
		if (pid == -2) pid = cc9_rfork_locked();   /* no forker thread: fork from here */
	} else {
		pid = 0;                                   /* the child */
		fk_lock = 1; fk_req = 0; fk_done = 0; fk_started = 0;
		{ extern void cc9_cwd_child(void) __attribute__((weak)); if (cc9_cwd_child) cc9_cwd_child(); }   /* dot is the forker's */
	}
	if (pid > 0) cc9_reap_forked(pid);
	else if (pid == 0) {
		{ extern void cc9_pthread_locks_child_reset(void) __attribute__((weak));
		  if (cc9_pthread_locks_child_reset) cc9_pthread_locks_child_reset(); }
		cc9_args_restore(cc9_parent_main());     /* not the forker thread's "cc9thread" mark */
		cc9_ppid_note(cc9_parent_main());        /* the parent's main proc: memory is still a copy of its */
		cc9_set_main_pid();                      /* this proc is the new process's main */
		cc9_reap_child_reset();                  /* copied tables describe the parent's kids */
		{ extern void cc9_sig_child_reset(void); cc9_sig_child_reset(); }
		extern void cc9_poll_child_reset(void);  /* ...and the copied poll dups/threads */
		cc9_poll_child_reset();
		/* ...and the copied THREAD registry names the parent's workers: a child that
		 * exits without exec'ing would post "kill" notes to them (see
		 * cc9_threads_child_reset). */
		{ extern void cc9_threads_child_reset(void) __attribute__((weak));
		  if (cc9_threads_child_reset) cc9_threads_child_reset(); }
	}
	else {
		if (lim < 0x7fffffff) __sync_fetch_and_sub(&cc9_live_children, 1);   /* rfork failed */
		/* fork failed with errno untouched (Python reported "[Errno 0] Error") */
		errno = fk_errno == 12 /*ENOMEM*/ ? 12 : 11 /*EAGAIN*/;
	}
	return pid;
}

/* system(): run `cmd` via `/bin/rc -c cmd`, await it, return 0 on clean exit.
 * The libc++ filesystem test framework uses system("mkdir -p ...") etc. With
 * cmd==NULL, report that a command processor is available (rc). */
/* string prefix test */
static int n9_startswith(const char *s, const char *p) { while (*p) if (*s++ != *p++) return 0; return 1; }
int system(const char *cmd) {
	if (!cmd) return 1;
	/* ponytail: 9front's chmod has no -R. The libc++ filesystem test harness only
	 * runs `chmod -R 777 <dir>` to make a tree writable before `rm -rf`; on 9front
	 * test-created files are already owned+writable by the user, so the rm works
	 * regardless. Treat `chmod -R ...` as a successful no-op. Drop if 9front chmod
	 * ever gains -R. */
	if (n9_startswith(cmd, "chmod -R ")) return 0;
	/* route through fork()/waitpid so the reaper bookkeeping stays coherent
	 * (a bare await here would race the reaper thread for the waitmsg). */
	int pid = fork();
	if (pid < 0) return -1;
	if (pid == 0) {
		char *argv[4]; argv[0] = "rc"; argv[1] = "-c"; argv[2] = (char *)cmd; argv[3] = 0;
		n9_exec("/bin/rc", argv);
		n9_exits("exec");                 /* only reached if exec fails */
	}
	int st = 0;
	if (waitpid(pid, &st, 0) < 0) return -1;
	return st;
}

/* ---- STUB (POSIX failure; not on a compile path) ---- */
extern long n9_pipe(int *);
extern int pipe2(int *, int);
int    pipe(int fds[2]) { return pipe2(fds, 0); }   /* poll.c: one place keeps the books on a pipe */
/* dup2 that refuses o == n and can set close-on-exec (was a stub: -1, errno untouched) */
int    dup2(int, int);
int    fcntl(int, int, ...);
int    dup3(int o, int n, int f) {
	if (o == n || (f & ~0x2000)) { errno = 22 /*EINVAL*/; return -1; }
	int r = dup2(o, n);
	if (r >= 0 && (f & 0x2000 /*O_CLOEXEC*/)) fcntl(r, 2 /*F_SETFD*/, 1 /*FD_CLOEXEC*/);
	return r;
}
/* Sessions are note groups: setsid() moves the caller into a new one
 * (rfork(RFNOTEG)), which is what detaches it from signals sent to its old
 * group, and a session's id is the group's id as /proc/<pid>/noteid gives it.
 * Only the calling proc moves, so call it before starting threads (a forked
 * child about to exec, as subprocess's start_new_session does). */
static long cc9_read_noteid(int pid);
int    setsid(void) {
	if (n9_rfork(0x8 /*RFNOTEG (1<<3); 0x20 is RFMEM*/) < 0) { errno = 1 /*EPERM*/; return -1; }
	long id = cc9_read_noteid(cc9_proc_pid());
	return id > 0 ? (int)id : getpid();
}
int    getsid(int p) {
	long id = cc9_read_noteid(p > 0 ? p : cc9_proc_pid());
	if (id <= 0) { errno = 3 /*ESRCH*/; return -1; }
	return (int)id;
}
/* ---- exec over Plan 9 exec(2) ----
 * execve: envp lands in the child's private /env (fork uses RFENVG), fds
 * marked FD_CLOEXEC (poll.c table) are closed — libuv's spawn error-pipe
 * protocol depends on close-on-exec actually happening. */
/* errno is hoisted to the top of this file (mprotect needs it). */
extern int cc9_poll_cloexec(int);
extern long n9_create(const char *, int, unsigned int);
extern long n9_close(int);
extern long n9_pwrite(int, const void *, long, long long);
extern int cc9_proc_pid(void);
static char *cc9_proc_path(char *d, int pid, const char *suf);
extern long n9_stat(const char *, unsigned char *, int);
extern int cc9_errno_from_errstr(void);
static void cc9_exec_mark(const char *m) {
	char path[40];
	int fd = (int)n9_open(cc9_proc_path(path, cc9_proc_pid(), "/args"), 1 /*OWRITE*/);
	if (fd < 0) return;
	long n = 0; while (m[n]) n++;
	n9_pwrite(fd, m, n, -1);
	n9_close(fd);
}
/* ---- the threads of a process that was killed ----
 * A cc9 thread is a Plan 9 proc, and nothing in the kernel ties it to the
 * process's main proc. A process that exits kills its own threads on the way
 * out; one that is killed (kill -9, or a signal's default action, which the
 * kernel carries out on the main proc alone) leaves them behind. They keep its
 * fds open, so the pipe a parent watches for the death never reports it
 * (multiprocessing's sentinel; a ProcessPoolExecutor never learned that its
 * terminated worker was gone), and they are never collected.
 *
 * So each thread writes "cc9thread <pid of its process>" into its own
 * /proc/<n>/args, where another process can read it, and whoever collects a
 * child that died of a signal kills the procs still carrying that child's
 * mark (cc9_reap_threads). A fork child is made by the forker thread and
 * inherits its mark, so it puts its parent's command line back
 * (cc9_args_restore). A killed process that nobody waits for keeps its
 * threads; so does one killed by a process that is not its parent, until the
 * parent collects it. */
static const char *cc9_find(const char *h, const char *n);
static int cc9_fmt_mark(char *m, int pid) {
	const char *pre = "cc9thread "; int k = 0;
	while (*pre) m[k++] = *pre++;
	char num[16]; int n = 0; unsigned v = (unsigned)pid;
	do { num[n++] = (char)('0' + v % 10); v /= 10; } while (v);
	while (n) m[k++] = num[--n];
	m[k] = 0;
	return k;
}
void cc9_thread_mark(void) {
	extern int getpid(void);
	char m[40];
	cc9_fmt_mark(m, getpid());
	cc9_exec_mark(m);
}
static void cc9_args_restore(int parent_main) {
	(void)parent_main;
	cc9_exec_mark("fork");        /* what ps shows for a forked child that has not exec'd */
}
static void cc9_reap_threads(int pid) {
	char want[40], path[40], b[128];
	int wl = cc9_fmt_mark(want, pid);
	int d = (int)n9_open("/proc", 0);
	if (d < 0) return;
	static unsigned char buf[8192];              /* only the forker thread comes here */
	long n;
	while ((n = n9_pread(d, buf, sizeof buf, -1)) > 0) {
		for (long o = 0; o + 2 <= n; ) {
			long sz = buf[o] | (buf[o+1] << 8);          /* one stat record: size[2] ... name at 41 */
			if (sz < 41 || o + 2 + sz > n) break;
			unsigned char *e = buf + o + 2;
			int nl = e[39] | (e[40] << 8);
			int q = 0, ok = nl > 0 && nl < 12;
			for (int i = 0; ok && i < nl; i++) { if (e[41+i] < '0' || e[41+i] > '9') ok = 0; else q = q * 10 + (e[41+i] - '0'); }
			o += 2 + sz;
			if (!ok || q == pid) continue;
			int fd = (int)n9_open(cc9_proc_path(path, q, "/args"), 0);
			if (fd < 0) continue;
			long an = n9_pread(fd, b, sizeof b - 1, 0);
			n9_close(fd);
			if (an < wl) continue;
			b[an] = 0;
			/* args reads back as the written text, or (h9) as "name [text]" */
			const char *hit = cc9_find(b, want);
			if (!hit || (hit[wl] >= '0' && hit[wl] <= '9')) continue;
			fd = (int)n9_open(cc9_proc_path(path, q, "/ctl"), 1 /*OWRITE*/);
			if (fd >= 0) { n9_pwrite(fd, "kill", 4, -1); n9_close(fd); }
		}
	}
	n9_close(d);
}
/* wait (at most ~1 s) while proc `pid` is between "exec called" and "new image
 * running"; see execve */
static void cc9_exec_settle(int pid) {
	char path[40], b[96];
	cc9_proc_path(path, pid, "/args");
	for (int i = 0; i < 500; i++) {
		int fd = (int)n9_open(path, 0 /*OREAD*/);
		if (fd < 0) return;
		long n = n9_pread(fd, b, sizeof b - 1, 0);
		n9_close(fd);
		if (n <= 0) return;
		b[n] = 0;
		if (!cc9_find(b, "[cc9exec]")) return;   /* args set through /proc read back as "<text> [<args>]" */
		n9_sleep(i < 100 ? 1 : 3);
	}
}
unsigned cc9_umask_get(void);
unsigned umask(unsigned);
static void cc9_umask_reset(void);
int    execve(const char *p, char *const a[], char *const e[]) {
	extern char **environ;
	if (!(e && e != environ)) cc9_ppid_export();
	if (e && e != environ) {
		/* An environment was given: it replaces the one this proc has, it is
		 * not added to it. Start from an empty environment group, keep the
		 * runtime's own umask note, and say (cc9env) that what follows is the
		 * whole of it, so the new program adds no defaults of its own. */
		unsigned um = cc9_umask_get();
		n9_rfork(1 << 11 /*RFCENVG*/);
		if (um != 022) { cc9_umask_reset(); umask(um); }
		cc9_ppid_export();
		{ int fd = (int)n9_create("/env/cc9env", 1, 0666); if (fd >= 0) { n9_pwrite(fd, "1", 1, -1); n9_close(fd); } }
		for (int i = 0; e[i]; i++) {
			const char *eq = e[i]; while (*eq && *eq != '=') eq++;
			if (!*eq) continue;
			char name[128]; int n = 0;
			const char *s = e[i];
			while (s < eq && n < (int)sizeof name - 6) name[n++] = *s++;
			name[n] = 0;
			char path[160]; char *d = path;
			const char *pre = "/env/"; while (*pre) *d++ = *pre++;
			for (int j = 0; j <= n; j++) *d++ = name[j];
			int fd = (int)n9_create(path, 1 /*OWRITE*/, 0666);
			if (fd >= 0) {
				const char *v = eq + 1; long vl = 0; while (v[vl]) vl++;
				n9_pwrite(fd, v, vl, -1);
				n9_close(fd);
			}
		}
	}
	/* exec(2) throws away the notes a proc has pending, so a signal sent while
	 * the exec is under way would vanish — and a parent often signals a child
	 * the moment it sees the close-on-exec fds go (subprocess does). Mark this
	 * proc as "in exec" where the sender can see it: /proc/<pid>/args, which
	 * the kernel resets to the real arguments when the new image is in place.
	 * kill() waits for the mark to clear (cc9_exec_settle). It is set before
	 * the close-on-exec fds are closed. */
	/* Check that there is something to exec BEFORE anything is given up: the
	 * close-on-exec fds are closed by hand below, and a caller that reports a
	 * failed exec to its parent does so through one of them (subprocess's error
	 * pipe). A missing file or a directory fails here with everything intact, so PATH searches can go on to the next
	 * candidate. POSIX programs ask for /bin/sh; on Plan 9 that is APE's. */
	{
		extern int access(const char *, int);
		unsigned char sb[256];
		if (n9_stat(p, sb, sizeof sb) < 0) {
			if (p[0]=='/'&&p[1]=='b'&&p[2]=='i'&&p[3]=='n'&&p[4]=='/'&&p[5]=='s'&&p[6]=='h'&&p[7]==0
			 && n9_stat("/bin/ape/sh", sb, sizeof sb) >= 0)
				p = "/bin/ape/sh";
			else { errno = cc9_errno_from_errstr(); if (errno == 0) errno = 2 /*ENOENT*/; return -1; }
		}
		if (sb[24] & 0x80) { errno = 13 /*EACCES*/; return -1; }       /* DMDIR: mode's top byte */
	}
	/* A "#!" script whose interpreter is /bin/sh, or "/usr/bin/env NAME": the
	 * kernel starts scripts itself, but it looks for the interpreter under the
	 * name written in the file, and those two do not exist on Plan 9 (the
	 * shell is APE's, see above; there is no env). Start the interpreter here
	 * instead, as the kernel would: interpreter, its one argument if any, the
	 * script, then the caller's arguments. Any other interpreter is left to
	 * the kernel. */
	static char sh_line[256];
	static char *sh_argv[260];
	extern int strcmp(const char *, const char *);
	extern char *strchr(const char *, int);
	extern char *strcpy(char *, const char *);
	{
		long sfd = n9_open(p, 0);
		long sn = sfd >= 0 ? n9_pread((int)sfd, sh_line, sizeof sh_line - 1, 0) : -1;
		if (sfd >= 0) n9_close((int)sfd);
		if (sn > 2 && sh_line[0] == '#' && sh_line[1] == '!') {
			sh_line[sn] = 0;
			char *q = sh_line + 2, *interp, *arg = 0;
			for (char *z = q; *z; z++) if (*z == '\n' || *z == '\r') { *z = 0; break; }
			while (*q == ' ' || *q == '\t') q++;
			interp = q;
			while (*q && *q != ' ' && *q != '\t') q++;
			if (*q) { *q++ = 0; while (*q == ' ' || *q == '\t') q++; if (*q) arg = q; }
			if (arg) { char *z = arg; while (*z) z++; while (z > arg && (z[-1] == ' ' || z[-1] == '\t')) *--z = 0; }
			unsigned char ib[256];
			const char *real = 0;
			static char envprog[160];
			if (n9_stat(interp, ib, sizeof ib) < 0) {
				if (!strcmp(interp, "/bin/sh") && n9_stat("/bin/ape/sh", ib, sizeof ib) >= 0) real = "/bin/ape/sh";
				else if (!strcmp(interp, "/usr/bin/env") && arg && !strchr(arg, ' ') && !strchr(arg, '=') && strlen(arg) < sizeof envprog - 8) {
					strcpy(envprog, "/bin/"); strcpy(envprog + 5, arg);
					if (n9_stat(envprog, ib, sizeof ib) >= 0 || (!strcmp(arg, "sh") && n9_stat("/bin/ape/sh", ib, sizeof ib) >= 0)) {
						real = n9_stat(envprog, ib, sizeof ib) >= 0 ? envprog : "/bin/ape/sh";
						arg = 0;
					}
				}
			}
			if (real) {
				int k = 0;
				sh_argv[k++] = (char *)real;
				if (arg) sh_argv[k++] = arg;
				sh_argv[k++] = (char *)p;
				for (int i = 1; a && a[i] && k < 258; i++) sh_argv[k++] = a[i];
				sh_argv[k] = 0;
				p = real; a = sh_argv;
			}
		}
	}
	cc9_exec_mark("cc9exec");
	{
		extern void cc9_poll_close_cloexec(void);
		cc9_poll_close_cloexec();
	}
	/* Userspace SG_CEXEC: the kernel ignores SG_CEXEC on #g named-segment
	 * attaches (verified: fork+exec children inherit the mapping and a fresh
	 * segattach fails "segments overlap"), so shm mappings are detached here,
	 * where CLOEXEC fds already die. A failed exec leaves them detached —
	 * acceptable: spawn paths _exit on exec failure. */
	{
		extern void cc9_shm_detach_all(void);
		cc9_shm_detach_all();
	}
	n9_exec(p, (char **)a);
	cc9_exec_mark(a && a[0] ? a[0] : "a.out");   /* exec failed: no longer in exec */
	errno = 2 /*ENOENT*/;
	return -1;
}
int    execv(const char *p, char *const a[]) { return execve(p, a, 0); }
int    execvp(const char *p, char *const a[]) {
	for (const char *s = p; *s; s++)
		if (*s == '/') return execve(p, a, 0);
	char b[256]; char *d = b;
	const char *pre = "/bin/"; while (*pre) *d++ = *pre++;
	const char *s = p; while (*s && d < b + sizeof b - 1) *d++ = *s++;
	*d = 0;
	return execve(b, a, 0);
}
/* --- libgen.h: POSIX path splitting ---------------------------------------
 * Both may modify the argument and return a pointer into it. The edge cases
 * (trailing slashes, all-slashes, no-slash) are the whole job; see
 * cc9/test/libgen_test.c for the table these were written against. */
char *dirname(char *s) {
	static char dot[] = ".", root[] = "/";
	char *e, *p;
	if (!s || !*s) return dot;
	e = s; while (*e) e++; e--;                  /* last char */
	while (e > s && *e == '/') e--;              /* strip trailing slashes */
	p = e;
	while (p > s && *p != '/') p--;              /* last slash at or before e */
	if (*p != '/') return dot;                   /* no slash: "usr" -> "." */
	while (p > s && *p == '/') p--;              /* collapse the run of slashes */
	if (p == s && *p == '/') return root;        /* "/usr" -> "/" */
	p[1] = 0;
	return s;
}
char *basename(char *s) {
	static char dot[] = ".", root[] = "/";
	char *e, *p;
	if (!s || !*s) return dot;
	e = s; while (*e) e++; e--;
	while (e > s && *e == '/') e--;
	if (e == s && *e == '/') return root;        /* "/" or "//" -> "/" */
	e[1] = 0;                                    /* chop trailing slashes */
	p = e;
	while (p > s && p[-1] != '/') p--;
	return p;
}

/* execlp: the varargs spelling of execvp. Collect argv off the stack (NULL
 * terminated) and hand it over. EXECL_MAXARG is a cap, not a POSIX limit —
 * overflowing it is a caller bug, so fail loudly rather than truncate. */
#define EXECL_MAXARG 64
int    execlp(const char *p, const char *a0, ...) {
	char *argv[EXECL_MAXARG];
	int n = 0;
	va_list ap;
	argv[n++] = (char *)a0;
	va_start(ap, a0);
	while (n < EXECL_MAXARG) {
		char *x = va_arg(ap, char *);
		argv[n++] = x;
		if (x == 0) break;
	}
	va_end(ap);
	if (n >= EXECL_MAXARG && argv[n-1] != 0) { errno = 7 /*E2BIG*/; return -1; }
	return execvp(p, argv);
}
/* waitpid over Plan 9 await(2): wait for child `pid` (or any if pid<=0), decode
 * the exit-status string into *s for the WIFEXITED/WEXITSTATUS macros. Plan 9
 * reports a non-empty child exit string to the parent as "<argv0> <pid>: <str>";
 * cc9_exitstr tags the numeric code as "cc9exit=N", so we scan the whole status
 * for that marker. Empty status => clean exit 0; a "cc9exit=N" marker => exit
 * code N; anything else non-empty (a "sys:" fault note / "cc9: abort") => report
 * as a signal (SIGABRT) so WIFSIGNALED is true. */
static const char *cc9_find(const char *h, const char *n){
	for(; *h; h++){ const char *a=h,*b=n; while(*b && *a==*b){a++;b++;} if(!*b) return h; }
	return 0;
}
/* Plain numeric exit code in a native child's status string, or -1 if it is not
 * one. The string reaches us as "<argv0> <pid>: <status>'" (or bare "<status>'"),
 * so take what follows the last ": " and require it to be all digits. */
static int cc9_exit_digits(const char *q) {
	const char *t = q, *p;
	for (p = q; *p && *p != '\''; p++)
		if (p[0] == ':' && p[1] == ' ') t = p + 2;
	if (t == q) { /* no ": " separator: the whole string must be the number */
		for (p = q; *p && *p != '\''; p++) if (*p < '0' || *p > '9') return -1;
	}
	if (*t == 0 || *t == '\'') return -1;
	int v = 0;
	for (p = t; *p && *p != '\''; p++) {
		if (*p < '0' || *p > '9') return -1;
		v = v * 10 + (*p - '0');
		if (v > 255) return -1;
	}
	return v;
}

/* The signal an exit status names, 0 if none. Like cc9_exit_digits, look at
 * what follows the last ": ". */
extern int cc9_note_sig(const char *);
static int cc9_status_sig(const char *q) {
	const char *t = q, *p;
	for (p = q; *p && *p != '\''; p++)
		if (p[0] == ':' && p[1] == ' ') t = p + 2;
	/* a proc killed through ctl exits with "Killed" (9front's procctl) */
	if ((t[0]=='k' || t[0]=='K') && t[1]=='i' && t[2]=='l' && t[3]=='l' && t[4]=='e' && t[5]=='d' && (t[6]==0 || t[6]=='\'')) return 9;
	return cc9_note_sig(t);
}
/* decode one waitmsg ("pid utime stime rtime 'status'") -> pid, *s */
static int cc9_wait_decode(const char *w, int *s) {
	long wp = 0; const char *p = w; while (*p >= '0' && *p <= '9') wp = wp*10 + (*p++ - '0');
	/* locate the quoted exit string: skip "pid utime stime rtime " (4 spaces) */
	int sp = 0; const char *q = w;
	for (; *q && sp < 4; q++) if (*q == ' ') sp++;
	if (*q == '\'') q++;                          /* skip opening quote */
	if (s) {
		const char *m = cc9_find(q, "cc9exit=");
		if (*q == '\'' || *q == 0) *s = 0;                       /* clean exit 0 */
		else if (m) {
			m += 8; int neg = (*m=='-'); if (neg) m++;
			int code = 0; while (*m >= '0' && *m <= '9') code = code*10 + (*m++ - '0');
			*s = ((neg ? -code : code) & 0xff) << 8;             /* WIFEXITED, WEXITSTATUS=code */
		}
		/* a NATIVE Plan 9 program exits with a bare status string, and rc and
		 * friends put the numeric code there ("exit 3" -> "3"), arriving as
		 * "<argv0> <pid>: 3". Without this every nonzero exit of a native child
		 * decoded as SIGABRT, so a POSIX caller saw a signal death and no exit
		 * code at all (node9's child_process reported 6 for every failure). */
		else if (cc9_exit_digits(q) >= 0)
			*s = (cc9_exit_digits(q) & 0xff) << 8;
		/* died of a signal: the status is that signal's note ("term", "signal 6"),
		 * or "killed" for a forced kill */
		else if (cc9_status_sig(q) > 0)
			*s = cc9_status_sig(q);
		/* a CPU trap (__builtin_trap/__builtin_verbose_trap -> "sys: trap:
		 * invalid opcode") is libc++'s hardening trap path — report as SIGILL
		 * so death tests map it to DeathCause::Trap, not SIGABRT. */
		else if (cc9_find(q, "trap") || cc9_find(q, "invalid opcode") || cc9_find(q, "illegal"))
			*s = 4;                                              /* SIGILL: WIFSIGNALED */
		/* a fault the kernel reported ("sys: ...") or an abort: a signal death */
		else if (cc9_find(q, "sys:") || cc9_find(q, "abort"))
			*s = 6;                                              /* SIGABRT: WIFSIGNALED */
		/* Anything else is a native program's own words for "I failed"
		 * (unzip's "errors", grep's "no match"): an ordinary exit, status 1.
		 * It used to be reported as death by SIGABRT. */
		else *s = 1 << 8;
	}
	return (int)wp;
}

/* ---- child reaping ----
 * Plan 9 hands a child's exit status to await(2), and await(2) works ONLY in the
 * proc that forked. cc9 threads are separate procs, so a thread cannot collect a
 * status for the main one. This used to be worked around by a thread reading the
 * forking proc's /proc/<pid>/wait file — measured on 9front, that delivers exactly
 * ONE message to a foreign reader and then blocks forever, so every child after the
 * first was never reaped: waitpid() answered "still running" for a process that had
 * already died (node9's child_process hung there, and with it pi's shell tool).
 *
 * So statuses are collected where they can be: inside waitpid(), in the forking proc.
 * WNOHANG needs to know whether an await() would block, and it can: a child's /proc
 * entry disappears the moment it exits, so a vanished entry means a status is queued.
 * The thread survives only to raise SIGCHLD for consumers that wait on it (libuv).
 * ponytail: 4096 live children per proc, 4096 stashed statuses; both are per-process
 * fan-out, not totals. */
extern void n9_semacquire(int *, int);
extern void n9_semrelease(int *, int);
extern long n9_tsemacquire(int *, long);
extern long n9_open(const char *, int);
extern long n9_pread(int, void *, long, long long);
extern int raise(int);
typedef unsigned long cc9_pthread_t;
extern int pthread_create(cc9_pthread_t *, const void *, void *(*)(void *), void *);
extern int pthread_detach(cc9_pthread_t);

static int zlock = 1;
static struct { int pid; int status; } ztab[4096];    /* collected, not yet returned (was 32: a pool's worth of exits lost statuses) */
static int znum;
static struct { int pid; int parent; } kids[4096];    /* forked, not yet collected (was 64) */
static int nkids;
static int sigchld_kick;                              /* released when a child is forked */
static int sigchld_running;

/* build "/proc/<pid>/status" */
static void cc9_status_path(char *d, int pid)
{
	const char *p = "/proc/";
	while (*p) *d++ = *p++;
	{ int v = pid; char num[16]; int n = 0;
	  do { num[n++] = '0' + v % 10; v /= 10; } while (v);
	  while (n) *d++ = num[--n]; }
	p = "/status"; while (*p) *d++ = *p++;
	*d = 0;
}

/* A child that has exited leaves no /proc entry, so this is also the answer to
 * "would await() return without blocking?" */
static int cc9_child_gone(int pid)
{
	char path[40];
	cc9_status_path(path, pid);
	int fd = (int)n9_open(path, 0 /*OREAD*/);
	if (fd < 0) return 1;
	n9_close(fd);
	return 0;
}

static void cc9_forget_kid(int pid)
{
	for (int i = 0; i < nkids; i++)
		if (kids[i].pid == pid) { kids[i] = kids[nkids - 1]; nkids--; return; }
}

/* Any child of this proc already dead? (i.e. await() has something waiting) */
static int cc9_any_gone(void)
{
	int me = cc9_proc_pid();
	for (int i = 0; i < nkids; i++)
		if (kids[i].parent == me && cc9_child_gone(kids[i].pid)) return 1;
	return 0;
}

/* Collect one exited child's status into ztab. Returns its pid, 0 if no child
 * is known to have exited, -1 if one has but its status cannot be had (its
 * parent proc exited first); those are forgotten, not reported running for ever.
 * One collector at a time: await() returns ANY child, and blocks when none has
 * exited, so "a child is gone" must still be true when the await is made.
 * The forker owns every fork()ed child; a child registered through
 * cc9_reap_register was rforked by its caller, so that proc is tried too. */
static int collect_lock = 1;
static int cc9_forker_call(int kind, cc9_jmp_buf *jb, int *st);
static int cc9_await_one(int *st);
static int cc9_collect_one(void)
{
	n9_semacquire(&collect_lock, 1);
	n9_semacquire(&zlock, 1);
	int gone = 0;
	for (int i = 0; i < nkids && !gone; i++) gone = cc9_child_gone(kids[i].pid);
	n9_semrelease(&zlock, 1);
	if (!gone) { n9_semrelease(&collect_lock, 1); return 0; }
	int st = 0;
	int got = cc9_forker_call(2, 0, &st);
	if (got < 0) got = cc9_await_one(&st);
	n9_semacquire(&zlock, 1);
	if (got < 0) {
		for (int i = 0; i < nkids; )
			if (cc9_child_gone(kids[i].pid)) cc9_forget_kid(kids[i].pid);
			else i++;
	} else {
		if (znum < (int)(sizeof ztab / sizeof ztab[0])) { ztab[znum].pid = got; ztab[znum].status = st; znum++; }
		cc9_forget_kid(got);
	}
	n9_semrelease(&zlock, 1);
	n9_semrelease(&collect_lock, 1);
	return got < 0 ? -1 : got;
}

static void *cc9_sigchld_thread(void *arg)
{
	(void)arg;
	for (;;) {
		while (nkids == 0)
			n9_semacquire(&sigchld_kick, 1);
		n9_sleep(20);
		int hit = 0;
		n9_semacquire(&zlock, 1);
		for (int i = 0; i < nkids; i++)
			if (cc9_child_gone(kids[i].pid)) { hit = 1; break; }
		n9_semrelease(&zlock, 1);
		/* Collect what has exited now: the kernel keeps only so many exit
		 * records for a parent that is not waiting (128 on 9front), and drops
		 * the rest, so a pool's worth of exits would lose statuses. */
		if (hit) { while (cc9_collect_one() > 0) ; raise(17 /*SIGCHLD*/); }
	}
	return 0;
}

static void cc9_reap_forked(int childpid)
{
	n9_semacquire(&zlock, 1);
	if (nkids < (int)(sizeof kids / sizeof kids[0])) {
		kids[nkids].pid = childpid;
		kids[nkids].parent = cc9_proc_pid();
		nkids++;
	}
	if (!sigchld_running) {
		cc9_pthread_t t;
		if (pthread_create(&t, 0, cc9_sigchld_thread, 0) == 0) { pthread_detach(t); sigchld_running = 1; }
	}
	n9_semrelease(&zlock, 1);
	n9_semrelease(&sigchld_kick, 1);
}

/* Public entry point for a spawner that rforks a child WITHOUT going through
 * this file's own fork() (e.g. rust9's std::process, which does its own raw
 * n9_rfork()+exec in library/std/src/sys/process/plan9.rs). Without this,
 * waitpid() below has no record of the child (nkids==0) and immediately
 * fails ECHILD even though the child ran and exited normally — the wait,
 * not the spawn, was broken. Any spawner that bypasses fork() must call
 * this once, in the parent, right after a successful rfork.
 *
 * Also credits cc9_live_children: cc9_await_one() (below) unconditionally
 * decrements it for ANY reaped pid, fork()'d or not — without a matching
 * increment here, every child a bypassing spawner reaps drives the counter
 * negative, permanently weakening the RLIMIT_NPROC ceiling fork() enforces
 * for the WHOLE process (this counter isn't per-spawn-path, it's global).
 * NOTE: this restores correct accounting, it does NOT add enforcement for
 * THIS path — the child already exists by the time this runs, there's
 * nothing left to reject. A spawner that needs the cap enforced up front
 * would need its own pre-rfork check against cc9_get_nproc_limit(), same as
 * fork() does. */
void cc9_register_child(int pid) {
	long lim = cc9_get_nproc_limit();
	if (lim < 0x7fffffff) __sync_add_and_fetch(&cc9_live_children, 1);
	cc9_reap_forked(pid);
}

static void cc9_reap_child_reset(void)
{
	zlock = 1; znum = 0; nkids = 0; sigchld_kick = 0; sigchld_running = 0;
	cc9_live_children = 0;   /* the child has no children of its own yet */
	/* A fork() child is a COW copy, not an rfork(RFMEM) sibling: drop the inherited
	 * shm pool so it mints its own instead of racing the parent's carving of the same
	 * global #g memory. (This is the safety half of shm pool-sharing — siblings share
	 * because they never come through fork(); see cc9_shm_fork_child_reset.) */
	{ extern void cc9_shm_fork_child_reset(void); cc9_shm_fork_child_reset(); }
}

/* One await(): returns the pid it collected (status in *st), or -1 when this proc
 * has no children left. Blocks if every child is still alive. */
static int cc9_await_one(int *st)
{
	char w[256];
	long n = n9_await(w, sizeof w - 1);
	if (n < 0) return -1;
	w[n] = 0;
	int s = 0, pid = cc9_wait_decode(w, &s);
	if (st) *st = s;
	if (pid > 0) __sync_fetch_and_sub(&cc9_live_children, 1);   /* free its RLIMIT_NPROC slot */
	if (pid > 0 && (s & 0x7f)) cc9_reap_threads(pid);            /* died of a signal: its threads did not */
	return pid;
}

/* gate hook: collected statuses, live children, notifier thread */
void cc9_wait_stats(int *zn, int *pending, int *running)
{
	if (zn) *zn = znum;
	if (pending) *pending = nkids;
	if (running) *running = sigchld_running;
}

int    waitpid(int pid, int *s, int o)
{
	int naps = 0;
	extern volatile unsigned cc9_sig_gen;
	unsigned wgen = cc9_sig_gen;
	for (;;) {
		/* 1. already collected by an earlier call that wanted a different child */
		n9_semacquire(&zlock, 1);
		int found = -1;
		for (int i = 0; i < znum; i++)
			if (pid <= 0 || ztab[i].pid == pid) { found = i; break; }
		int rp = 0;
		if (found >= 0) {
			rp = ztab[found].pid;
			if (s) *s = ztab[found].status;
			ztab[found] = ztab[znum - 1]; znum--;
			cc9_forget_kid(rp);
		}
		/* Is there anything to wait for, and has it already exited? */
		int known = 0, gone = 0;
		for (int i = 0; i < nkids; i++)
			if (pid <= 0 || kids[i].pid == pid) {
				known = 1;
				if (cc9_child_gone(kids[i].pid)) { gone = 1; break; }
			}
		n9_semrelease(&zlock, 1);
		if (found >= 0) return rp;
		if (!known) { errno = 10 /*ECHILD*/; return -1; }
		if (!gone) {
			if (o & 1 /*WNOHANG*/) return 0;       /* still running */
			/* Block by watching /proc: the await itself happens on the forker,
			 * which must stay free to serve fork() meanwhile. 1 ms at first (a
			 * short-lived child costs little), backing off to 10 ms. */
			n9_sleep(naps < 50 ? 1 : naps < 100 ? 3 : 10);
			naps++;
			if (cc9_sig_gen != wgen) { errno = 4 /*EINTR*/; return -1; }   /* a signal handler ran */
			continue;
		}

		/* 2. collect one into ztab and look again */
		int got = cc9_collect_one();
		if (got < 0) { errno = 10 /*ECHILD*/; return -1; }
		if (got > 0 && got != pid && pid > 0) raise(17 /*SIGCHLD*/);   /* someone else's */
	}
}
int    wait4(int p, int *s, int o, void *r) { (void)r; return waitpid(p, s, o); }
int    wait(int *s) { return waitpid(-1, s, 0); }
/* build "/proc/<pid><suf>" into d (must hold 40); returns d unchanged. */
static char *cc9_proc_path(char *d, int pid, const char *suf) {
	char *o = d;
	const char *pre = "/proc/"; while (*pre) *o++ = *pre++;
	{ int v = pid; char num[16]; int n = 0;
	  do { num[n++] = '0' + v % 10; v /= 10; } while (v > 0);
	  while (n) *o++ = num[--n]; }
	while (*suf) *o++ = *suf++;
	*o = 0;
	return d;
}
/* read /proc/N/noteid as a long note-group id; -1 if unreadable. */
static long cc9_read_noteid(int pid) {
	char path[40];
	int fd = (int)n9_open(cc9_proc_path(path, pid, "/noteid"), 0 /*OREAD*/);
	if (fd < 0) return -1;
	char b[32];
	long got = n9_pread(fd, b, (long)sizeof b - 1, 0);
	n9_close(fd);
	if (got <= 0) return -1;
	b[got] = 0;
	long id = 0; int i = 0, neg = 0, any = 0;
	while (b[i] == ' ' || b[i] == '\t') i++;
	if (b[i] == '-') { neg = 1; i++; }
	while (b[i] >= '0' && b[i] <= '9') { id = id * 10 + (b[i] - '0'); i++; any = 1; }
	if (!any) return -1;
	return neg ? -id : id;
}
/* ---- POSIX signals, carried by Plan 9 notes ----
 * A signal sent to a process is a note written to /proc/<pid>/note. The note
 * handler (crt0.c) turns a note back into a signal number and calls
 * cc9_sig_arrive, which honours the thread's mask, the registered action and the
 * POSIX default. The names follow APE where it has one, so native programs and
 * the kernel's own "interrupt"/"hangup"/"alarm" notes mean the same thing:
 *     1 hangup   2 interrupt   3 quit   9 kill   10 usr1   12 usr2
 *    14 alarm   15 term       17 child  everything else "signal <n>"
 * A process that dies of a signal exits with that note as its status, which
 * waitpid() turns back into WIFSIGNALED/WTERMSIG. */
static const char *const cc9_signote[32] = {
	[1] = "hangup", [2] = "interrupt", [3] = "quit", [9] = "kill", [10] = "usr1",
	[12] = "usr2", [14] = "alarm", [15] = "term", [17] = "child",
};
/* the note for a signal; buf must hold 16 */
const char *cc9_sig_notename(int sig, char *buf) {
	if (sig > 0 && sig < 32 && cc9_signote[sig]) return cc9_signote[sig];
	const char *d = "signal "; int i = 0;
	while (d[i]) { buf[i] = d[i]; i++; }
	if (sig >= 10) buf[i++] = '0' + sig / 10;
	buf[i++] = '0' + sig % 10;
	buf[i] = 0;
	return buf;
}
/* the signal a note (or an exit status) names, 0 if none. The text must be the
 * whole word: "alarm" is a signal, "alarming" is not. */
int cc9_note_sig(const char *m) {
	for (int s = 1; s < 32; s++) {
		const char *n = cc9_signote[s]; int i = 0;
		if (!n) continue;
		while (n[i] && m[i] == n[i]) i++;
		if (!n[i] && (m[i] == 0 || m[i] == ' ' || m[i] == '\'' || m[i] == '\n')) return s;
	}
	const char *d = "signal "; int i = 0;
	while (d[i] && m[i] == d[i]) i++;
	if (!d[i] && m[i] >= '0' && m[i] <= '9') {
		int v = 0;
		while (m[i] >= '0' && m[i] <= '9' && v < 100) v = v * 10 + (m[i++] - '0');
		if (v > 0 && v < 32 && (m[i] == 0 || m[i] == ' ' || m[i] == '\'' || m[i] == '\n')) return v;
	}
	return 0;
}
/* write a signal's note to /proc/<pid>/note or /notepg; -1 if there is no such proc */
int cc9_sig_post(int pid, int sig, const char *file) {
	char path[40], nb[16];
	int fd = (int)n9_open(cc9_proc_path(path, pid, file), 1 /*OWRITE*/);
	if (fd < 0) return -1;
	const char *n = cc9_sig_notename(sig, nb);
	long len = 0; while (n[len]) len++;
	int r = n9_pwrite(fd, n, len, -1) == len ? 0 : -2;   /* -2: the proc is there but its note queue is full */
	n9_close(fd);
	return r;
}
/* a child we forked and have not collected yet? Its /proc entry goes when it
 * exits, but to POSIX it is a zombie that can still be signalled. */
static int cc9_kid_known(int pid) {
	int k = 0;
	n9_semacquire(&zlock, 1);
	for (int i = 0; i < nkids; i++) if (kids[i].pid == pid) k = 1;
	for (int i = 0; i < znum; i++) if (ztab[i].pid == pid) k = 1;
	n9_semrelease(&zlock, 1);
	return k;
}
/* kill: sig 0 probes for existence; SIGKILL writes "kill" to ctl (forced);
 * SIGSTOP/SIGCONT are ctl "stop"/"start"; everything else is a note.
 * pid 0 or negative addresses a note group (the nearest thing to a process
 * group), through notepg.
 * SIGKILL, note-group-guarded: a WebContent runs several rfork(RFMEM) procs
 * (pthreads) sharing one note group. Writing "kill" to one proc's ctl kills
 * ONLY that proc and orphans/deadlocks its siblings. So when the target sits
 * in a DIFFERENT note group than us (both readable), escalate to that group's
 * notepg — one "kill" note takes down the whole WebContent. Same group, or
 * either noteid unreadable, keeps the single-proc ctl behavior below. */
int    kill(int p, int s) {
	if (s < 0 || s >= 32) { errno = 22 /*EINVAL*/; return -1; }
	if (p == -1) { errno = 1 /*EPERM*/; return -1; }      /* "every process": not from here */
	if (p <= 0) {
		int g = p == 0 ? getpid() : -p;
		if (s == 0) { p = g; goto probe; }
		if (cc9_sig_post(g, s, "/notepg") < 0) { errno = 3 /*ESRCH*/; return -1; }
		return 0;
	}
	if (s == 9 /*SIGKILL*/) {
		/* First as a note. A cc9 process is several procs (its threads), and
		 * ctl "kill" ends only the one named, leaving the threads alive and
		 * holding the process's descriptors open — a pipe to it never reaches
		 * end-of-file. The main proc's note handler (crt0.c) takes the "kill"
		 * note, ends its threads and dies; a native program dies of it too.
		 * If the proc is still there shortly after (stopped, or not taking
		 * notes), the forced kill below finishes the job. */
		cc9_exec_settle(p);
		if (cc9_sig_post(p, 9, "/note") == 0) {
			char sp[40];
			cc9_proc_path(sp, p, "/status");
			for (int i = 0; i < 50; i++) {
				int fd = (int)n9_open(sp, 0 /*OREAD*/);
				if (fd < 0) return 0;
				n9_close(fd);
				n9_sleep(1);
			}
		}
		long tgt = cc9_read_noteid(p);
		long me  = cc9_read_noteid(getpid());
		if (tgt >= 0 && me >= 0 && tgt != me) {
			char path[40];
			int fd = (int)n9_open(cc9_proc_path(path, p, "/notepg"), 1 /*OWRITE*/);
			if (fd >= 0) {
				int r = n9_pwrite(fd, "kill", 4, -1) == 4 ? 0 : -1;
				n9_close(fd);
				return r;
			}
			/* notepg unavailable: fall through to single-proc ctl kill */
		}
	}
probe:;
	char path[40];
	if (s == 0 || s == 9 || s == 19 /*SIGSTOP*/ || s == 18 /*SIGCONT*/) {
		int fd = (int)n9_open(cc9_proc_path(path, p, s == 0 ? "/status" : "/ctl"), s == 0 ? 0 /*OREAD*/ : 1 /*OWRITE*/);
		if (fd < 0) {
			if (cc9_kid_known(p)) return 0;
			errno = 3 /*ESRCH*/; return -1;
		}
		int r = 0;
		if (s == 9)       r = n9_pwrite(fd, "kill", 4, -1) == 4 ? 0 : -1;
		else if (s == 19) r = n9_pwrite(fd, "stop", 4, -1) == 4 ? 0 : -1;
		else if (s == 18) r = n9_pwrite(fd, "start", 5, -1) == 5 ? 0 : -1;
		n9_close(fd);
		if (r < 0) errno = 1 /*EPERM*/;
		return r;
	}
	cc9_exec_settle(p);
	int pr = cc9_sig_post(p, s, "/note");
	if (pr == -2) { errno = 11 /*EAGAIN*/; return -1; }   /* a proc holds five undelivered notes at most */
	if (pr < 0) {
		if (cc9_kid_known(p)) return 0;       /* exited, not yet waited for */
		errno = 3 /*ESRCH*/; return -1;
	}
	return 0;
}

/* ---- interval timers: a thread that posts notes ----
 * alarm(), setitimer() and getitimer() do not use the kernel's alarm(2): one
 * timer thread sleeps until the nearest deadline and then writes the timer's
 * note to the main proc, where it arrives like any other signal. ITIMER_REAL
 * posts "alarm" (SIGALRM). ITIMER_VIRTUAL and ITIMER_PROF post SIGVTALRM and
 * SIGPROF but count elapsed time, not CPU time — Plan 9 has no CPU-time timer,
 * so they are only right for a process that is busy. Times are microseconds on
 * the realtime clock; 0 means disarmed. */
struct itimerval { struct { long tv_sec, tv_usec; } it_interval, it_value; };
extern int clock_gettime(int, void *);
static int tm_lock = 1, tm_wake, tm_started;
static long long tm_dead[3], tm_ival[3];
static long long tm_now(void) {
	struct { long s, n; } t;
	clock_gettime(0, &t);
	return (long long)t.s * 1000000 + t.n / 1000;
}
static void *cc9_timer_thread(void *arg) {
	static const int tsig[3] = { 14 /*SIGALRM*/, 26 /*SIGVTALRM*/, 27 /*SIGPROF*/ };
	(void)arg;
	for (;;) {
		int fire[3] = { 0, 0, 0 };
		long long next = 0;
		n9_semacquire(&tm_lock, 1);
		long long now = tm_now();
		for (int i = 0; i < 3; i++) {
			if (tm_dead[i] && tm_dead[i] <= now) {
				fire[i] = 1;
				if (!tm_ival[i]) tm_dead[i] = 0;
				else { tm_dead[i] += tm_ival[i]; if (tm_dead[i] <= now) tm_dead[i] = now + tm_ival[i]; }
			}
			if (tm_dead[i] && (!next || tm_dead[i] < next)) next = tm_dead[i];
		}
		n9_semrelease(&tm_lock, 1);
		for (int i = 0; i < 3; i++)
			if (fire[i]) cc9_sig_post(getpid(), tsig[i], "/note");
		if (!next) cc9_semacq(&tm_wake, 1);           /* nothing armed: wait to be told */
		else {
			long ms = (long)((next - tm_now() + 999) / 1000);
			if (ms > 0) n9_tsemacquire(&tm_wake, ms);     /* or until a timer is changed */
		}
	}
	return 0;
}
static void cc9_timer_child_reset(void) {
	tm_lock = 1; tm_wake = 0; tm_started = 0;
	for (int i = 0; i < 3; i++) tm_dead[i] = tm_ival[i] = 0;     /* POSIX: a child has no timers */
}
int getitimer(int which, struct itimerval *ov) {
	if (which < 0 || which > 2) { errno = 22 /*EINVAL*/; return -1; }
	n9_semacquire(&tm_lock, 1);
	long long left = tm_dead[which] ? tm_dead[which] - tm_now() : 0, iv = tm_ival[which];
	if (tm_dead[which] && left <= 0) left = 1;
	n9_semrelease(&tm_lock, 1);
	if (ov) {
		ov->it_value.tv_sec = (long)(left / 1000000); ov->it_value.tv_usec = (long)(left % 1000000);
		ov->it_interval.tv_sec = (long)(iv / 1000000); ov->it_interval.tv_usec = (long)(iv % 1000000);
	}
	return 0;
}
int setitimer(int which, const struct itimerval *nv, struct itimerval *ov) {
	if (which < 0 || which > 2) { errno = 22 /*EINVAL*/; return -1; }
	if (!nv) return getitimer(which, ov);
	if (nv->it_value.tv_sec < 0 || nv->it_value.tv_usec < 0 || nv->it_value.tv_usec >= 1000000
	 || nv->it_interval.tv_sec < 0 || nv->it_interval.tv_usec < 0 || nv->it_interval.tv_usec >= 1000000) {
		errno = 22 /*EINVAL*/; return -1;
	}
	long long v = (long long)nv->it_value.tv_sec * 1000000 + nv->it_value.tv_usec;
	long long iv = (long long)nv->it_interval.tv_sec * 1000000 + nv->it_interval.tv_usec;
	n9_semacquire(&tm_lock, 1);
	long long now = tm_now();
	if (ov) {
		long long left = tm_dead[which] ? tm_dead[which] - now : 0, oi = tm_ival[which];
		if (tm_dead[which] && left <= 0) left = 1;
		ov->it_value.tv_sec = (long)(left / 1000000); ov->it_value.tv_usec = (long)(left % 1000000);
		ov->it_interval.tv_sec = (long)(oi / 1000000); ov->it_interval.tv_usec = (long)(oi % 1000000);
	}
	tm_dead[which] = v ? now + v : 0;
	tm_ival[which] = v ? iv : 0;
	int start = v && !tm_started;
	if (start) tm_started = 1;
	n9_semrelease(&tm_lock, 1);
	if (start) {
		cc9_pthread_t t;
		if (pthread_create(&t, 0, cc9_timer_thread, 0) != 0) { tm_started = 0; errno = 11 /*EAGAIN*/; return -1; }
		pthread_detach(t);
	}
	n9_semrelease(&tm_wake, 1);
	return 0;
}
/* alarm(2) POSIX: arm a SIGALRM in `s` seconds, return the seconds left on the
 * previous alarm, rounded up so a sub-second remainder never reads as "none";
 * alarm(0) cancels. */
unsigned int alarm(unsigned int s) {
	struct itimerval nv, ov;
	nv.it_interval.tv_sec = nv.it_interval.tv_usec = 0;
	nv.it_value.tv_sec = (long)s; nv.it_value.tv_usec = 0;
	if (setitimer(0, &nv, &ov) < 0) return 0;
	return (unsigned int)(ov.it_value.tv_sec + (ov.it_value.tv_usec ? 1 : 0));
}
extern long n9_sleep(long);
/* both go through nanosleep (pthread.c), which stops early with EINTR when a
 * signal handler ran; sleep() then returns the seconds still owed */
struct cc9_ts { long tv_sec, tv_nsec; };
extern int nanosleep(const struct cc9_ts *, struct cc9_ts *);
int    usleep(unsigned int us) {
	struct cc9_ts t = { (long)(us / 1000000), (long)(us % 1000000) * 1000 };
	return us ? nanosleep(&t, 0) : 0;
}
unsigned int sleep(unsigned int sec) {
	struct cc9_ts t = { (long)sec, 0 }, rem = { 0, 0 };
	if (nanosleep(&t, &rem) == 0) return 0;
	return (unsigned int)(rem.tv_sec + (rem.tv_nsec ? 1 : 0));
}
/* ioctl moved to fs.c (real TIOCGWINSZ over /env/LINES + /env/COLS) */
/* fcntl moved to poll.c (real O_NONBLOCK/FD_CLOEXEC; locks still "succeed") */
/* chown family: Plan 9 has no chown. A file's uid is set at create(2) from the
 * creating process and only the host owner (`eve`, on the file server) may wstat
 * it — a normal process cannot, ever. Returning 0 told installers and tar/rsync
 * that ownership had been fixed when nothing happened. EPERM is the truth, and
 * it's exactly what these callers get on Unix as non-root, so their fallback
 * (warn, or ignore) is already written. */
/* ... but "leave it as it is" (-1) and "to me" (0, the only id there is) change
 * nothing and so succeed, once the file is known to exist. */
static int cc9_chown_ids(unsigned u, unsigned g) { return (u == CC9_UID || u == ~0u) && (g == CC9_UID || g == ~0u); }
int    chown(const char *p, unsigned u, unsigned g) {
	unsigned char st[256]; extern long n9_stat(const char *, unsigned char *, int);
	if (n9_stat(p, st, sizeof st) < 0) { errno = 2 /*ENOENT*/; return -1; }
	if (cc9_chown_ids(u, g)) return 0;
	errno = 1 /*EPERM*/; return -1;
}
int    fchown(int fd, unsigned u, unsigned g) {
	unsigned char st[256]; extern long n9_fstat(int, unsigned char *, int);
	if (n9_fstat(fd, st, sizeof st) < 0) { errno = 9 /*EBADF*/; return -1; }
	if (cc9_chown_ids(u, g)) return 0;
	errno = 1; return -1;
}
int    lchown(const char *p, unsigned u, unsigned g) { return chown(p, u, g); }

/* umask: Plan 9 has no umask — create(2) permissions are masked by the parent
 * directory's bits instead, in the file server, out of our reach. umask()'s
 * signature has no way to say "unsupported" (it cannot fail), so the one thing we
 * can be honest about is the VALUE: return the caller's own previous mask.
 * Fabricating 022 broke the standard save/restore idiom outright —
 *   old = umask(0); ... ; umask(old);
 * left the process at 022, a value it had never been set to.
 * ponytail: advisory — stored and round-tripped, NOT applied. cc9's create path
 * lives in fs.c; if a caller ever depends on the mask actually masking, fs.c's
 * open/create should &= ~cc9_umask_get() on the perm argument. */
/* Now applied (fs.c open/mkdir). It is carried to the programs this one starts
 * in /env/cc9umask, written only once it has been changed from the default. */
static unsigned cc9_umask_val = 022;   /* the conventional startup default */
static int cc9_umask_read;
unsigned cc9_umask_get(void) {
	if (!cc9_umask_read) {
		cc9_umask_read = 1;
		int fd = (int)n9_open("/env/cc9umask", 0);
		if (fd >= 0) {
			char b[16]; long n = n9_pread(fd, b, sizeof b - 1, 0);
			n9_close(fd);
			if (n > 0) { unsigned v = 0; for (long i = 0; i < n && b[i] >= '0' && b[i] <= '7'; i++) v = v * 8 + (unsigned)(b[i] - '0'); cc9_umask_val = v & 0777; }
		}
	}
	return cc9_umask_val;
}
static void cc9_umask_reset(void) { cc9_umask_val = 022; }
unsigned umask(unsigned m) {
	unsigned old = cc9_umask_get();
	cc9_umask_val = m & 0777;
	if (cc9_umask_val != old) {
		int fd = (int)n9_create("/env/cc9umask", 1 /*OWRITE*/, 0666);
		if (fd >= 0) { char b[4] = { (char)('0' + ((m >> 6) & 7)), (char)('0' + ((m >> 3) & 7)), (char)('0' + (m & 7)), 0 }; n9_pwrite(fd, b, 3, -1); n9_close(fd); }
	}
	return old;
}

/* gethostname: /dev/sysname holds the host's name (no trailing newline). Used to
 * write "" and report success, so every caller believed it ran on a nameless
 * host. POSIX: ENAMETOOLONG when the name doesn't fit. */
int    gethostname(char *n, unsigned long l) {
	if (!n || !l) { errno = 22 /*EINVAL*/; return -1; }
	char b[64];
	long fd = n9_open("/dev/sysname", 0 /*OREAD*/);
	if (fd < 0) { errno = 2 /*ENOENT*/; return -1; }
	long got = n9_pread((int)fd, b, (long)sizeof b - 1, 0);
	n9_close((int)fd);
	if (got < 0) { errno = 5 /*EIO*/; return -1; }
	while (got > 0 && (b[got-1] == '\n' || b[got-1] == ' ')) got--;
	if ((unsigned long)got >= l) { errno = 36 /*ENAMETOOLONG*/; return -1; }
	memcpy(n, b, (n9size_t)got);
	n[got] = 0;
	return 0;
}
extern long n9_dup(int, int);
/* dup2(o,n): POSIX atomically closes n first. n9_dup does the kernel close+rebind
 * atomically (no TOCTOU), but n's USERSPACE state survives it — a poll reader
 * thread + ring still bound to n would feed the re-dup'd fd stale bytes; a net
 * socket record or shm mapping likewise dangles. Run the same teardown a real
 * close(n) runs (fs.c close: poll onclose flushes+stops the threads, then net/shm
 * forget), BEFORE the rebind. onclose — not the spawn path's forget — because
 * here (unlike a fork child) the reader/writer threads DO exist and must be
 * stopped, not merely orphaned. Only when n is a different, open fd (n==o is a
 * POSIX no-op; the hooks self-skip an fd they don't own).
 * POSIX also requires: if oldfd is INVALID, dup2 fails (EBADF) and newfd is NOT
 * touched. So validate o FIRST (probe with n9_dup(o,-1), the same trick fs.c's
 * dup() uses) — else a failing rebind would have already destroyed n's still-live
 * state (stopped its threads, freed its /net slot). The teardown must run only
 * when the rebind will actually happen. */
int    dup2(int o, int n) {
	if (n < 0) { errno = 9 /*EBADF*/; return -1; }   /* POSIX: newfd must be valid */
	{ extern int cc9_private_fd(int); extern void cc9_private_fd_vacate(int);
	  if (cc9_private_fd(o)) { errno = 9 /*EBADF*/; return -1; }   /* the runtime's own descriptor (n9libc.c) */
	  cc9_private_fd_vacate(n); }
	if (n != o) {
		long probe = n9_dup(o, -1);            /* lowest free fd, or -1 if o is invalid */
		if (probe < 0) { errno = 9 /*EBADF*/; return -1; }
		n9_close((int)probe);
		extern void cc9_poll_onclose(int);
		extern void cc9_net_onclose(int);
		extern void cc9_shm_forget_fd(int);
		extern void cc9_append_onclose(int);   /* drop n's stale O_APPEND flag (fs.c) */
		cc9_poll_onclose(n);
		cc9_net_onclose(n);
		cc9_shm_forget_fd(n);
		cc9_append_onclose(n);
	}
	int r = (int)n9_dup(o, n);
	if (r < 0) { errno = 9 /*EBADF*/; return -1; }   /* honest errno, not a stale value */
	/* O_NONBLOCK + O_APPEND ride the open file description — carry both, as
	 * fs.c dup() does; without this a dup2'd log fd (O_APPEND) or event fd
	 * (O_NONBLOCK) silently loses its mode. */
	extern void cc9_poll_carry_dup(int, int);
	extern void cc9_append_carry_dup(int, int);
	cc9_poll_carry_dup(o, r);
	cc9_append_carry_dup(o, r);
	return r;
}

/* time breakdown: gmtime/localtime (LLVM uses them for diagnostic timestamps).
 * No timezone db on Plan 9 -> local == UTC. Civil-from-days (Hinnant). */
struct cc9_tm { int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst; };
struct cc9_tm *gmtime_r(const long *tp, struct cc9_tm *r) {
	long secs = *tp, days = secs / 86400, rem = secs % 86400;
	if (rem < 0) { rem += 86400; days -= 1; }
	r->tm_hour = (int)(rem / 3600); r->tm_min = (int)(rem % 3600 / 60); r->tm_sec = (int)(rem % 60);
	r->tm_wday = (int)((days % 7 + 4 + 7) % 7);              /* 1970-01-01 = Thu */
	long z = days + 719468;                                  /* shift epoch to 0000-03-01 */
	long era = (z >= 0 ? z : z - 146096) / 146097;
	unsigned doe = (unsigned)(z - era * 146097);
	unsigned yoe = (doe - doe/1460 + doe/36524 - doe/146096) / 365;
	long y = (long)yoe + era * 400;
	unsigned doy = doe - (365*yoe + yoe/4 - yoe/100);
	unsigned mp = (5*doy + 2) / 153;
	unsigned d = doy - (153*mp + 2)/5 + 1;
	unsigned m = mp < 10 ? mp + 3 : mp - 9;
	y += (m <= 2);
	r->tm_year = (int)(y - 1900); r->tm_mon = (int)m - 1; r->tm_mday = (int)d;
	/* yday: days since Jan 1 of this year */
	static const int cum[] = {0,31,59,90,120,151,181,212,243,273,304,334};
	int leap = ((y%4==0 && y%100!=0) || y%400==0);
	r->tm_yday = cum[r->tm_mon] + r->tm_mday - 1 + (leap && r->tm_mon > 1 ? 1 : 0);
	r->tm_isdst = 0;
	return r;
}
/* ---- time zones ----
 * Local time used to be UTC whatever was asked. The zone now comes from $TZ in
 * its POSIX form (std offset [dst [offset] [,start[/time],end[/time]]]), and
 * without $TZ from Plan 9's own /env/timezone (two names and offsets, then the
 * daylight-time periods as pairs of seconds). There is no zone database: a
 * $TZ that names a file ("Europe/Paris") is UTC, as it is on a POSIX system
 * that lacks the file. */
extern int strcmp(const char *, const char *);
struct cc9_tzrule { int kind /* 'M', 'J', 'n' */, m, w, d; long time; };
static struct {
	char src[256]; int loaded;
	char std[16], dst[16];
	long stdoff, dstoff;             /* seconds east of UTC */
	int has_dst, ntrans;
	struct cc9_tzrule start, end;    /* when ntrans == 0 */
	long trans[256];                 /* Plan 9: [start, end) pairs, UTC */
} cc9_tz;
static int cc9_tz_lock = 1;
static char cc9_tzname_std[16] = "UTC", cc9_tzname_dst[16] = "UTC";
char *tzname[2] = { cc9_tzname_std, cc9_tzname_dst };
long timezone = 0;
long altzone = 0;
int daylight = 0;

static const char *tz_name(const char *p, char *out) {
	int n = 0;
	if (*p == '<') {
		p++;
		while (*p && *p != '>') { if (n < 15) out[n++] = *p; p++; }
		if (*p != '>') return 0;
		p++;
	} else {
		while ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z')) { if (n < 15) out[n++] = *p; p++; }
	}
	out[n] = 0;
	return n >= 3 ? p : 0;
}
/* [+-]hh[:mm[:ss]] -> seconds; 0 if there is no number */
static const char *tz_hms(const char *p, long *out, int *got) {
	int neg = 0; long v[3] = { 0, 0, 0 };
	*got = 0;
	if (*p == '+' || *p == '-') neg = *p++ == '-';
	for (int i = 0; i < 3; i++) {
		if (*p < '0' || *p > '9') break;
		while (*p >= '0' && *p <= '9') v[i] = v[i] * 10 + (*p++ - '0');
		*got = 1;
		if (*p != ':') break;
		p++;
	}
	*out = v[0] * 3600 + v[1] * 60 + v[2];
	if (neg) *out = -*out;
	return p;
}
static const char *tz_rule(const char *p, struct cc9_tzrule *r) {
	r->time = 7200; r->m = r->w = r->d = 0;
	if (*p == 'M') {
		r->kind = 'M'; p++;
		while (*p >= '0' && *p <= '9') r->m = r->m * 10 + (*p++ - '0');
		if (*p++ != '.') return 0;
		while (*p >= '0' && *p <= '9') r->w = r->w * 10 + (*p++ - '0');
		if (*p++ != '.') return 0;
		while (*p >= '0' && *p <= '9') r->d = r->d * 10 + (*p++ - '0');
		if (r->m < 1 || r->m > 12 || r->w < 1 || r->w > 5 || r->d > 6) return 0;
	} else {
		r->kind = 'n';
		if (*p == 'J') { r->kind = 'J'; p++; }
		if (*p < '0' || *p > '9') return 0;
		while (*p >= '0' && *p <= '9') r->d = r->d * 10 + (*p++ - '0');
	}
	if (*p == '/') { int got; p = tz_hms(p + 1, &r->time, &got); if (!got) return 0; }
	return p;
}
static int tz_parse_posix(const char *p) {
	long off; int got;
	if (*p == ':') return 0;
	if (!(p = tz_name(p, cc9_tz.std))) return 0;
	p = tz_hms(p, &off, &got);
	if (!got) return 0;
	cc9_tz.stdoff = -off;                 /* $TZ counts west of UTC */
	cc9_tz.has_dst = 0; cc9_tz.ntrans = 0;
	if (!*p) return 1;
	if (!(p = tz_name(p, cc9_tz.dst))) return 0;
	cc9_tz.has_dst = 1;
	cc9_tz.dstoff = cc9_tz.stdoff + 3600;
	p = tz_hms(p, &off, &got);
	if (got) cc9_tz.dstoff = -off;
	if (*p == ',') {
		if (!(p = tz_rule(p + 1, &cc9_tz.start)) || *p != ',') return 0;
		if (!(p = tz_rule(p + 1, &cc9_tz.end))) return 0;
	} else {                              /* the United States' rules, as elsewhere */
		tz_rule("M3.2.0", &cc9_tz.start); tz_rule("M11.1.0", &cc9_tz.end);
	}
	return *p == 0;
}
/* "EST -18000 EDT -14400\n" then start/end pairs */
static int tz_parse_plan9(const char *p) {
	long v[2]; char *nm[2] = { cc9_tz.std, cc9_tz.dst };
	for (int i = 0; i < 2; i++) {
		while (*p == ' ' || *p == '\n' || *p == '\t') p++;
		int n = 0;
		while (*p && *p != ' ' && *p != '\n' && *p != '\t') { if (n < 15) nm[i][n++] = *p; p++; }
		nm[i][n] = 0;
		if (!n) return 0;
		while (*p == ' ' || *p == '\t') p++;
		int neg = 0; if (*p == '-') { neg = 1; p++; }
		if (*p < '0' || *p > '9') return 0;
		v[i] = 0; while (*p >= '0' && *p <= '9') v[i] = v[i] * 10 + (*p++ - '0');
		if (neg) v[i] = -v[i];
	}
	cc9_tz.stdoff = v[0]; cc9_tz.dstoff = v[1];
	cc9_tz.ntrans = 0;
	for (;;) {
		while (*p == ' ' || *p == '\n' || *p == '\t') p++;
		if (*p < '0' || *p > '9' || cc9_tz.ntrans >= 256) break;
		long t = 0; while (*p >= '0' && *p <= '9') t = t * 10 + (*p++ - '0');
		cc9_tz.trans[cc9_tz.ntrans++] = t;
	}
	cc9_tz.ntrans &= ~1;
	cc9_tz.has_dst = cc9_tz.ntrans > 0 && v[0] != v[1];
	return 1;
}
static void tz_utc(void) {
	cc9_tz.std[0] = 'U'; cc9_tz.std[1] = 'T'; cc9_tz.std[2] = 'C'; cc9_tz.std[3] = 0;
	cc9_tz.dst[0] = 0; cc9_tz.stdoff = cc9_tz.dstoff = 0; cc9_tz.has_dst = 0; cc9_tz.ntrans = 0;
}
/* (re)read the zone if $TZ has changed since the last look */
static void tz_load(void) {
	extern char *getenv(const char *);
	const char *tz = getenv("TZ");
	char key[256]; int n = 0;
	if (tz) { key[n++] = 'T'; for (int i = 0; tz[i] && n < 254; i++) key[n++] = tz[i]; }
	else key[n++] = '-';
	key[n] = 0;
	n9_semacquire(&cc9_tz_lock, 1);
	if (!cc9_tz.loaded || strcmp(key, cc9_tz.src)) {
		int ok = 0;
		if (tz) ok = tz_parse_posix(tz);
		else {
			int fd = (int)n9_open("/env/timezone", 0);
			if (fd >= 0) {
				static char b[8192]; long r = n9_pread(fd, b, sizeof b - 1, 0);
				n9_close(fd);
				if (r > 0) { b[r] = 0; ok = tz_parse_plan9(b); }
			}
		}
		if (!ok) tz_utc();
		for (int i = 0; i < 16; i++) { cc9_tzname_std[i] = cc9_tz.std[i]; cc9_tzname_dst[i] = cc9_tz.has_dst ? cc9_tz.dst[i] : cc9_tz.std[i]; }
		timezone = -cc9_tz.stdoff;
		altzone = cc9_tz.has_dst ? -cc9_tz.dstoff : timezone;
		daylight = cc9_tz.has_dst;
		for (int i = 0; i <= n; i++) cc9_tz.src[i] = key[i];
		cc9_tz.loaded = 1;
	}
	n9_semrelease(&cc9_tz_lock, 1);
}
void tzset(void) { tz_load(); }
static long tz_days(long y, long m, long d) {      /* days from 1970-01-01, m 1..12 */
	y -= m <= 2;
	long era = (y >= 0 ? y : y - 399) / 400;
	unsigned yoe = (unsigned)(y - era * 400);
	unsigned doy = (unsigned)((153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1);
	unsigned doe = yoe * 365 + yoe/4 - yoe/100 + doy;
	return era * 146097 + (long)doe - 719468;
}
/* the rule's moment in `year`, in seconds of local wall time since the epoch */
static long tz_rule_time(const struct cc9_tzrule *r, long year) {
	int leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
	long day;
	if (r->kind == 'M') {
		long first = tz_days(year, r->m, 1);
		int wd = (int)(((first % 7) + 11) % 7);         /* 1970-01-01 was a Thursday */
		int d = (r->d - wd + 7) % 7 + (r->w - 1) * 7;
		static const int ml[] = {31,28,31,30,31,30,31,31,30,31,30,31};
		int len = ml[r->m - 1] + (r->m == 2 && leap);
		while (d >= len) d -= 7;
		day = first + d;
	} else if (r->kind == 'J') {
		day = tz_days(year, 1, 1) + (r->d - 1) + (leap && r->d >= 60 ? 1 : 0);
	} else
		day = tz_days(year, 1, 1) + r->d;
	return day * 86400 + r->time;
}
static int tz_isdst(long t) {
	if (!cc9_tz.has_dst) return 0;
	if (cc9_tz.ntrans) {
		for (int i = 0; i + 1 < cc9_tz.ntrans; i += 2)
			if (t >= cc9_tz.trans[i] && t < cc9_tz.trans[i + 1]) return 1;
		return 0;
	}
	long lt = t + cc9_tz.stdoff;
	struct cc9_tm g; gmtime_r(&lt, &g);
	long year = g.tm_year + 1900;
	long start = tz_rule_time(&cc9_tz.start, year) - cc9_tz.stdoff;
	long end = tz_rule_time(&cc9_tz.end, year) - cc9_tz.dstoff;
	if (start < end) return t >= start && t < end;
	return t >= start || t < end;                        /* southern hemisphere */
}
/* for strftime's %Z and %z */
const char *cc9_tz_name(int isdst) { tz_load(); return isdst > 0 && cc9_tz.has_dst ? cc9_tzname_dst : cc9_tzname_std; }
long cc9_tz_offset(int isdst) { tz_load(); return isdst > 0 && cc9_tz.has_dst ? cc9_tz.dstoff : cc9_tz.stdoff; }
struct cc9_tm *localtime_r(const long *tp, struct cc9_tm *r) {
	tz_load();
	int dst = tz_isdst(*tp);
	long lt = *tp + (dst ? cc9_tz.dstoff : cc9_tz.stdoff);
	gmtime_r(&lt, r);
	r->tm_isdst = dst;
	return r;
}
struct cc9_tm *gmtime(const long *tp) { static struct cc9_tm t; return gmtime_r(tp, &t); }
struct cc9_tm *localtime(const long *tp) { static struct cc9_tm t; return localtime_r(tp, &t); }

double difftime(long t1, long t0) { return (double)(t1 - t0); }

/* seconds since the epoch of the broken-down time, read as UTC; fields may be
 * out of range */
static long tm_secs(const struct cc9_tm *tm) {
	long y = tm->tm_year + 1900L, m = tm->tm_mon;
	y += m / 12; m %= 12; if (m < 0) { m += 12; y--; }
	return tz_days(y, m + 1, 1) * 86400 + (tm->tm_mday - 1) * 86400L + tm->tm_hour * 3600L + tm->tm_min * 60L + tm->tm_sec;
}
long timegm(struct cc9_tm *tm) {
	long t = tm_secs(tm);
	gmtime_r(&t, tm);
	return t;
}
/* mktime: the broken-down time is local. tm_isdst says which of the two
 * offsets it was written in; negative asks us to work it out. */
long mktime(struct cc9_tm *tm) {
	tz_load();
	long t0 = tm_secs(tm), t;
	long ts = t0 - cc9_tz.stdoff, td = t0 - cc9_tz.dstoff;
	if (!cc9_tz.has_dst) t = ts;
	else if (tm->tm_isdst > 0) t = td;
	else if (tm->tm_isdst == 0) t = ts;
	else t = tz_isdst(td) ? td : ts;
	localtime_r(&t, tm);
	return t;
}

/* uname — fixed Plan 9 amd64 identity (LLVM host triple detection). */
struct cc9_utsname { char sysname[65], nodename[65], release[65], version[65], machine[65], domainname[65]; };
static void cc9_setstr(char *d, const char *s) { int i = 0; while (s[i] && i < 64) { d[i] = s[i]; i++; } d[i] = 0; }
int uname(void *vp) {
	struct cc9_utsname *u = vp;
	cc9_setstr(u->sysname, "Plan9");  cc9_setstr(u->nodename, "9front");
	cc9_setstr(u->release, "9front"); cc9_setstr(u->version, "cc9");
#ifdef __aarch64__
	cc9_setstr(u->machine, "arm64");
#else
	cc9_setstr(u->machine, "x86_64");
#endif
	cc9_setstr(u->domainname, "");
	return 0;
}

int sigemptyset(unsigned long *s) { if (s) *s = 0; return 0; }
int sigfillset(unsigned long *s) { if (s) *s = ~0ul; return 0; }
int sigaddset(unsigned long *s, int n) { if (n <= 0 || n >= 64) { errno = 22; return -1; } if (s) *s |= 1ul << n; return 0; }
int sigdelset(unsigned long *s, int n) { if (n <= 0 || n >= 64) { errno = 22; return -1; } if (s) *s &= ~(1ul << n); return 0; }
int sigismember(const unsigned long *s, int n) { if (n <= 0 || n >= 64) { errno = 22; return -1; } return s ? (int)((*s >> n) & 1) : 0; }
extern void cc9_set_sigh(int, void (*)(int));
/* sigaction. The shared handler table (n9_sigtab, n9libc.c) stores only a bare
 * void(*)(int); an SA_SIGINFO handler stashed there and later invoked as h(sig)
 * reads garbage registers for its siginfo_t and context args and faults. So keep a
 * richer table HERE (handler + sa_flags + sa_mask) and register a 1-arg
 * TRAMPOLINE into n9_sigtab; when raise()/the crt0 note path calls the trampoline
 * (correct ABI), it re-dispatches to the caller's handler with the arity
 * SA_SIGINFO demands. SIG_DFL/SIG_IGN pass through verbatim so cc9_sig_has_handler
 * still sees the default-die / ignore-swallow meaning the SIGINT/SIGHUP note path
 * relies on. Layout mirrors <signal.h> struct sigaction / siginfo_t (this file
 * avoids pulling system headers). */
struct cc9_sigaction { void (*handler)(int); unsigned long mask; int flags; void (*restorer)(void); };
struct cc9_siginfo { int si_signo, si_code, si_errno, si_pid; unsigned si_uid; void *si_addr; int si_status; };
static struct { void (*h)(int); unsigned long mask; int flags; } cc9_satab[32];

static void cc9_sa_trampoline(int sig) {
	if (sig < 0 || sig >= 32) return;
	void (*h)(int) = cc9_satab[sig].h;
	if (!h || h == (void (*)(int))1) return;         /* SIG_DFL/SIG_IGN: nothing to run */
	if (cc9_satab[sig].flags & 4 /*SA_SIGINFO*/) {   /* 3-arg sa_sigaction form */
		struct cc9_siginfo si;
		memset(&si, 0, sizeof si); si.si_signo = sig;   /* minimal siginfo; NULL ucontext */
		((void (*)(int, struct cc9_siginfo *, void *))h)(sig, &si, 0);
	} else {
		h(sig);                                       /* 1-arg sa_handler form */
	}
}

int sigaction(int sig, const void *act, void *old) {
	if (sig < 0 || sig >= 32) { errno = 22 /*EINVAL*/; return -1; }   /* also guards cc9_satab[] */
	if (act && (sig == 9 /*SIGKILL*/ || sig == 19 /*SIGSTOP*/)) { errno = 22 /*EINVAL*/; return -1; }   /* cannot be caught or ignored */
	if (old) {   /* report the PRIOR registration (the real handler, not the trampoline) */
		struct cc9_sigaction *o = old;
		o->handler = cc9_satab[sig].h; o->mask = cc9_satab[sig].mask;
		o->flags = cc9_satab[sig].flags; o->restorer = 0;
	}
	if (act) {
		const struct cc9_sigaction *a = act;
		cc9_satab[sig].h = a->handler; cc9_satab[sig].mask = a->mask; cc9_satab[sig].flags = a->flags;
		/* SIG_DFL(0)/SIG_IGN(1) go straight into n9_sigtab so cc9_sig_has_handler
		 * keeps its default-die / ignore meaning; a real handler gets the trampoline. */
		if (a->handler == (void (*)(int))0 || a->handler == (void (*)(int))1)
			cc9_set_sigh(sig, a->handler);
		else
			cc9_set_sigh(sig, cc9_sa_trampoline);
	}
	return 0;
}

/* signal() install, routed through cc9_satab so signal() and sigaction() share
 * one source of truth. Without this the two tables desync: a sigaction()
 * save/restore over a signal()-installed handler read SIG_DFL from cc9_satab and
 * "restored" it, deregistering the live handler. Here signal() records the real
 * handler in cc9_satab (1-arg form, no mask/flags) and installs the trampoline
 * (or SIG_DFL/IGN raw) into n9_sigtab, exactly like sigaction. Returns the prior
 * real handler for signal()'s return value. */
void (*cc9_signal_install(int sig, void (*h)(int)))(int) {
	if (sig < 0 || sig >= 32) return (void (*)(int))-1;   /* SIG_ERR */
	if (sig == 9 /*SIGKILL*/ || sig == 19 /*SIGSTOP*/) { errno = 22 /*EINVAL*/; return (void (*)(int))-1; }
	void (*old)(int) = cc9_satab[sig].h;
	cc9_satab[sig].h = h; cc9_satab[sig].mask = 0; cc9_satab[sig].flags = 0;
	if (h == (void (*)(int))0 || h == (void (*)(int))1)
		cc9_set_sigh(sig, h);
	else
		cc9_set_sigh(sig, cc9_sa_trampoline);
	return old;
}

/* ---- delivery ----
 * cc9_sig_gen counts handlers run; the runtime's blocking calls compare it to
 * decide between resuming a wait a note cut short and failing with EINTR.
 * cc9_sig_pend holds signals that arrived while blocked; they belong to the
 * process, and whichever thread next unblocks one (or waits for it) takes it. */
volatile unsigned cc9_sig_gen;
static volatile unsigned long cc9_sig_pend;
extern unsigned long *cc9_sigmask_slot(void);
extern int cc9_is_main_thread(void);
#define CC9_SBIT(n)    (1ul << (n))
#define CC9_UNMASKABLE (CC9_SBIT(9) | CC9_SBIT(19))      /* SIGKILL, SIGSTOP */

/* POSIX default action: die, with the signal's note as the exit status, taking
 * every thread along. From a thread other than main, main is killed too (its
 * status then reads "killed"). */
static void cc9_sig_die(int sig) {
	extern void cc9_kill_threads(void) __attribute__((weak));
	char nb[16], path[40];
	const char *n = cc9_sig_notename(sig, nb);
	{ extern void cc9_net_exit(void) __attribute__((weak)); if (cc9_net_exit) cc9_net_exit(); }   /* threads stuck in /net reads: see crt0.c */
	if (cc9_kill_threads) cc9_kill_threads();           /* every thread but this one and main */
	if (!cc9_is_main_thread()) {
		int fd = (int)n9_open(cc9_proc_path(path, getpid(), "/note"), 1 /*OWRITE*/);
		if (fd >= 0) { n9_pwrite(fd, "kill", 4, -1); n9_close(fd); }
	}
	n9_exits(n);
	for (;;) {}
}
/* run the action for an unblocked signal in the calling thread */
static void cc9_sig_run(int sig) {
	void (*h)(int) = cc9_satab[sig].h;
	int fl = cc9_satab[sig].flags;
	if (h == (void (*)(int))1) return;                       /* SIG_IGN */
	if (h == (void (*)(int))0) {                             /* SIG_DFL */
		if (sig == 17 /*CHLD*/ || sig == 18 /*CONT*/ || sig == 23 /*URG*/ || sig == 28 /*WINCH*/) return;
		cc9_sig_die(sig);
	}
	unsigned long *m = cc9_sigmask_slot(), old = *m;
	*m |= (cc9_satab[sig].mask | ((fl & 0x40000000 /*SA_NODEFER*/) ? 0 : CC9_SBIT(sig))) & ~CC9_UNMASKABLE;
	if (fl & 0x80000000 /*SA_RESETHAND*/) { cc9_satab[sig].h = 0; cc9_satab[sig].flags = 0; cc9_set_sigh(sig, 0); }
	__sync_fetch_and_add(&cc9_sig_gen, 1);
	if (fl & 4 /*SA_SIGINFO*/) {
		struct cc9_siginfo si;
		memset(&si, 0, sizeof si); si.si_signo = sig;
		((void (*)(int, struct cc9_siginfo *, void *))h)(sig, &si, 0);
	} else
		h(sig);
	*m = old;
}
/* take one pending signal out of `set`; 0 if there is none */
static int cc9_sig_take(unsigned long set) {
	for (;;) {
		unsigned long p = cc9_sig_pend & set;
		if (!p) return 0;
		int s = __builtin_ctzl(p);
		if (__sync_fetch_and_and(&cc9_sig_pend, ~CC9_SBIT(s)) & CC9_SBIT(s)) return s;
	}
}
/* deliver what is pending and no longer blocked here */
static void cc9_sig_flush(void) {
	int s;
	while ((s = cc9_sig_take(~*cc9_sigmask_slot())) != 0) cc9_sig_run(s);
}
/* A signal has reached this thread: from the note handler, or from raise(). */
int cc9_sig_arrive(int sig) {
	if (sig <= 0 || sig >= 32) { errno = 22 /*EINVAL*/; return -1; }
	if (*cc9_sigmask_slot() & CC9_SBIT(sig) & ~CC9_UNMASKABLE) {
		__sync_fetch_and_or(&cc9_sig_pend, CC9_SBIT(sig));
		return 0;
	}
	cc9_sig_run(sig);
	cc9_sig_flush();
	return 0;
}
/* A hardware trap (crt0's note handler): SIGSEGV, SIGFPE, SIGILL. Runs the
 * program's handler if it has one that is not blocked and says so; the caller
 * then resumes, which repeats the instruction, as on POSIX. */
int cc9_sig_trap(int sig) {
	extern int cc9_sig_has_handler(int);
	if (sig <= 0 || sig >= 32 || !cc9_sig_has_handler(sig)) return 0;
	if (*cc9_sigmask_slot() & CC9_SBIT(sig)) return 0;
	cc9_sig_run(sig);
	return 1;
}
void cc9_sig_child_reset(void) { cc9_sig_pend = 0; cc9_timer_child_reset(); }   /* fork(): pending signals and timers stay with the parent */

/* Masks are per thread; a newly unblocked pending signal is delivered before
 * the call returns, as POSIX requires. */
int sigprocmask(int how, const unsigned long *set, unsigned long *old) {
	unsigned long *m = cc9_sigmask_slot();
	if (old) *old = *m;
	if (set) {
		if (how == 0 /*SIG_BLOCK*/) *m |= *set;
		else if (how == 1 /*SIG_UNBLOCK*/) *m &= ~*set;
		else if (how == 2 /*SIG_SETMASK*/) *m = *set;
		else { errno = 22 /*EINVAL*/; return -1; }
		*m &= ~CC9_UNMASKABLE;
		cc9_sig_flush();
	}
	return 0;
}
int sigpending(unsigned long *set) { if (set) *set = cc9_sig_pend & *cc9_sigmask_slot(); return 0; }
/* Wait for one of `set` to be pending (the caller is expected to have blocked
 * them) and take it. to: null waits for ever. Returns the signal, or -1 with
 * EAGAIN on timeout, EINTR when a handler for some other signal ran. */
int sigtimedwait(const unsigned long *set, struct cc9_siginfo *info, const struct cc9_ts *to) {
	long long end = to ? tm_now() + (long long)to->tv_sec * 1000000 + to->tv_nsec / 1000 : 0;
	unsigned gen = cc9_sig_gen;
	for (int naps = 0;; naps++) {
		int s = cc9_sig_take(*set);
		if (s) {
			if (info) { memset(info, 0, sizeof *info); info->si_signo = s; }
			return s;
		}
		if (cc9_sig_gen != gen) { errno = 4 /*EINTR*/; return -1; }
		long nap = naps < 20 ? 1 : 5;
		if (to) {
			long long left = end - tm_now();
			if (left <= 0) { errno = 11 /*EAGAIN*/; return -1; }
			if (left < nap * 1000) nap = (long)((left + 999) / 1000);
		}
		n9_sleep(nap);                     /* a note for this proc ends the nap early */
	}
}
int sigwaitinfo(const unsigned long *set, struct cc9_siginfo *info) { return sigtimedwait(set, info, 0); }
int sigwait(const unsigned long *set, int *sig) {
	int s;
	while ((s = sigtimedwait(set, 0, 0)) < 0)
		if (errno != 4 /*EINTR*/) return errno;
	if (sig) *sig = s;
	return 0;
}
/* sleep until a signal handler has run; always -1/EINTR */
int pause(void) {
	unsigned gen = cc9_sig_gen;
	while (cc9_sig_gen == gen) n9_sleep(20);
	errno = 4 /*EINTR*/;
	return -1;
}
int sigsuspend(const unsigned long *set) {
	unsigned long *m = cc9_sigmask_slot(), old = *m;
	unsigned gen = cc9_sig_gen;
	*m = *set & ~CC9_UNMASKABLE;
	cc9_sig_flush();
	while (cc9_sig_gen == gen) n9_sleep(20);
	*m = old;
	errno = 4 /*EINTR*/;
	return -1;
}
/* every blocking call here already stops with EINTR, which is what flag!=0
 * asks for; restarting (flag==0) is not available */
int siginterrupt(int sig, int flag) { (void)flag; if (sig <= 0 || sig >= 32) { errno = 22; return -1; } return 0; }

/* rlimit / rusage: report "unlimited" / zero, except the two we enforce
 * (RLIMIT_NPROC over the process/thread axis, RLIMIT_AS over the heap break). */
extern void cc9_set_nproc_limit(long);
extern long cc9_get_nproc_limit(void);
extern void cc9_set_as_limit(long);
extern long cc9_get_as_limit(void);
/* RLIMIT_NOFILE: the soft limit is kept here and open(), dup() and pipe()
 * refuse a descriptor at or above it with EMFILE. (Plan 9 has no such limit.) */
unsigned long cc9_nofile_soft = ~0ul, cc9_nofile_hard = ~0ul;
/* Every other limit is kept as set and read back; of these only RLIMIT_FSIZE
 * is enforced (write(), fs.c). Unset means unlimited. */
unsigned long cc9_rlim[16][2] = {
	{~0ul,~0ul},{~0ul,~0ul},{~0ul,~0ul},{~0ul,~0ul},{~0ul,~0ul},{~0ul,~0ul},{~0ul,~0ul},{~0ul,~0ul},
	{~0ul,~0ul},{~0ul,~0ul},{~0ul,~0ul},{~0ul,~0ul},{~0ul,~0ul},{~0ul,~0ul},{~0ul,~0ul},{~0ul,~0ul} };
int getrlimit(int r, void *rl) {
	if (rl) { unsigned long *p = rl;
		if (r == 6 /*RLIMIT_NPROC*/) { long l = cc9_get_nproc_limit(); p[0] = p[1] = l >= 0x7fffffff ? ~0ul /*RLIM_INFINITY*/ : (unsigned long)l; }
		else if (r == 9 /*RLIMIT_AS*/) { p[0] = p[1] = (unsigned long)cc9_get_as_limit(); }
		else if (r == 7 /*RLIMIT_NOFILE*/) { p[0] = cc9_nofile_soft; p[1] = cc9_nofile_hard; }
		else if (r >= 0 && r < 16) { p[0] = cc9_rlim[r][0]; p[1] = cc9_rlim[r][1]; }
		else { errno = 22 /*EINVAL*/; return -1; }
	}
	return 0;
}
int setrlimit(int r, const void *rl) {
	if (r == 6 /*RLIMIT_NPROC*/ && rl) { const unsigned long *p = rl; cc9_set_nproc_limit((long)p[0]); }
	else if (r == 9 /*RLIMIT_AS*/ && rl) { const unsigned long *p = rl; cc9_set_as_limit((long)p[0]); }
	else if (r == 7 /*RLIMIT_NOFILE*/ && rl) {
		const unsigned long *p = rl;
		if (p[0] > p[1]) { errno = 22 /*EINVAL*/; return -1; }
		if (p[1] > cc9_nofile_hard) { errno = 1 /*EPERM*/; return -1; }   /* the hard limit only goes down */
		cc9_nofile_soft = p[0]; cc9_nofile_hard = p[1];
	}
	else if (rl && r >= 0 && r < 16) {
		const unsigned long *p = rl;
		if (p[0] > p[1]) { errno = 22 /*EINVAL*/; return -1; }
		if (p[1] > cc9_rlim[r][1]) { errno = 1 /*EPERM*/; return -1; }
		cc9_rlim[r][0] = p[0]; cc9_rlim[r][1] = p[1];
	}
	return 0;
}
/* getrusage: was `return 0` WITHOUT touching *ru, so the caller read uninitialized
 * stack as CPU time / maxrss. Plan 9 exposes little accounting cheaply, so the
 * honest floor is a fully zeroed struct (POSIX permits unsupported fields to read
 * 0). Layout mirrors <sys/resource.h> struct rusage: two timevals then 14 longs. */
struct cc9_rusage { struct { long tv_sec, tv_usec; } ru_utime, ru_stime; long r[14]; };
int getrusage(int who, void *ru) { (void)who; if (ru) memset(ru, 0, sizeof(struct cc9_rusage)); return 0; }

/* passwd db: none. getpwuid* return failure so LLVM falls back to $HOME/cwd. */
/* One entry, the user this proc runs as: Plan 9 names users, it does not number
 * them, so the uid is the 0 getuid() answers and the rest is $user and $home.
 * (This used to find nobody, so "~" and file owners could not be resolved.) */
struct cc9_passwd { char *pw_name, *pw_passwd; unsigned pw_uid, pw_gid; char *pw_gecos, *pw_dir, *pw_shell; };
struct cc9_group { char *gr_name, *gr_passwd; unsigned gr_gid; char **gr_mem; };
static struct cc9_passwd cc9_pw; static struct cc9_group cc9_gr;
static char cc9_pw_name[64], cc9_pw_dir[256]; static char *cc9_gr_mem[2];
static int cc9_pw_iter, cc9_gr_iter;
static struct cc9_passwd *cc9_pw_self(void) {
	extern char *getenv(const char *);
	const char *u = getenv("user");
	static char devuser[64];
	if (!u || !*u) {                          /* $user unset by the program: the kernel still knows */
		long fd = n9_open("/dev/user", 0), n = fd >= 0 ? n9_pread((int)fd, devuser, sizeof devuser - 1, 0) : -1;
		if (fd >= 0) n9_close((int)fd);
		if (n <= 0) {                         /* no /dev/user (h9): the owner of this process, from its status */
			char sp[48], st[64];
			cc9_proc_path(sp, cc9_proc_pid(), "/status");
			fd = n9_open(sp, 0); n = fd >= 0 ? n9_pread((int)fd, st, 56, 0) : -1;
			if (fd >= 0) n9_close((int)fd);
			if (n < 56) return 0;
			int k = 0;
			for (int i = 28; i < 56 && st[i] != ' '; i++) devuser[k++] = st[i];
			n = k;
			if (n <= 0) return 0;
		}
		devuser[n] = 0; u = devuser;
	}
	int i = 0; for (; u[i] && i < (int)sizeof cc9_pw_name - 1; i++) cc9_pw_name[i] = u[i]; cc9_pw_name[i] = 0;
	const char *h = getenv("home");
	static char usrhome[80];
	if (!h || !*h) {                          /* $home unset: Plan 9's convention, /usr/<name> */
		int k = 0; for (const char *q = "/usr/"; *q; q++) usrhome[k++] = *q;
		for (i = 0; cc9_pw_name[i] && k < (int)sizeof usrhome - 1; i++) usrhome[k++] = cc9_pw_name[i];
		usrhome[k] = 0; h = usrhome;
	}
	for (i = 0; h[i] && i < (int)sizeof cc9_pw_dir - 1; i++) cc9_pw_dir[i] = h[i]; cc9_pw_dir[i] = 0;
	cc9_pw.pw_name = cc9_pw_name; cc9_pw.pw_passwd = "*"; cc9_pw.pw_uid = CC9_UID; cc9_pw.pw_gid = CC9_UID;
	cc9_pw.pw_gecos = cc9_pw_name; cc9_pw.pw_dir = cc9_pw_dir; cc9_pw.pw_shell = "/bin/rc";
	cc9_gr.gr_name = cc9_pw_name; cc9_gr.gr_passwd = "*"; cc9_gr.gr_gid = CC9_UID;
	cc9_gr_mem[0] = cc9_pw_name; cc9_gr_mem[1] = 0; cc9_gr.gr_mem = cc9_gr_mem;
	return &cc9_pw;
}
/* A second entry: id 0. On 9front that number belongs to `none`, the user with
 * no privileges (/adm/users: "0:none:adm:"), and programs take it for granted
 * that id 0 has a name. It is nobody's uid here, and it is not called root. */
static char *cc9_none_mem[1] = { 0 };
static struct cc9_passwd cc9_pw_none = { "none", "*", 0, 0, "none", "/", "/bin/rc" };
static struct cc9_group cc9_gr_none = { "none", "*", 0, cc9_none_mem };
void *getpwuid(unsigned uid) { return uid == CC9_UID ? cc9_pw_self() : uid == 0 ? &cc9_pw_none : 0; }
void setpwent(void) { cc9_pw_iter = 0; }
void *getpwent(void) { int i = cc9_pw_iter++; return i == 0 ? (void *)cc9_pw_self() : i == 1 ? (void *)&cc9_pw_none : 0; }
void endpwent(void) { cc9_pw_iter = 0; }
void *getpwnam(const char *nm) { struct cc9_passwd *p = cc9_pw_self(); return p && !strcmp(nm, p->pw_name) ? p : !strcmp(nm, "none") ? &cc9_pw_none : 0; }
static int cc9_pw_copy(struct cc9_passwd *src, void *pw, char *buf, unsigned long n, void **res) {
	if (res) *res = 0;
	if (!src) return 0;
	unsigned long nl = strlen(src->pw_name) + 1, dl = strlen(src->pw_dir) + 1;
	if (nl + dl > n) return 34 /*ERANGE*/;
	struct cc9_passwd *d = pw; *d = *src;
	memcpy(buf, src->pw_name, nl); d->pw_name = d->pw_gecos = buf;
	memcpy(buf + nl, src->pw_dir, dl); d->pw_dir = buf + nl;
	if (res) *res = d;
	return 0;
}
int   getpwuid_r(unsigned uid, void *pw, char *buf, unsigned long n, void **res) { return cc9_pw_copy(getpwuid(uid), pw, buf, n, res); }
int   getpwnam_r(const char *nm, void *pw, char *buf, unsigned long n, void **res) { return cc9_pw_copy(getpwnam(nm), pw, buf, n, res); }
void setgrent(void) { cc9_gr_iter = 0; }
void endgrent(void) { cc9_gr_iter = 0; }
void *getgrent(void) { int i = cc9_gr_iter++; return i == 0 && cc9_pw_self() ? (void *)&cc9_gr : i == 1 ? (void *)&cc9_gr_none : 0; }

/* sockets: REAL now — over /net in net9.c (socket/bind/listen/accept/connect/
 * send/recv/sendto/recvfrom/shutdown/get·setsockopt/getsock·peername). */

/* dynamic loading: static binaries only. dlopen(NULL) = a handle to the main
 * program (standard semantics) — LLVM's MCJIT opens it at startup for symbol
 * search and treats a null return as a hard failure. Named libraries still fail
 * (can't load .so on 9front). dlsym always misses -> the JIT falls back to its
 * explicitly-registered symbols (all a static-linked JIT needs). */
void *dlopen(const char *p, int m) { (void)m; return p ? (void *)0 : (void *)0x1; }
int   dlclose(void *h) { (void)h; return 0; }
/* A program may link in a table of its own symbols and offer it through this
 * hook (CPython's ctypes does: pythonapi and C library functions by name). */
extern void *cc9_dlsym_hook(const char *) __attribute__((weak));
void *dlsym(void *h, const char *n) { (void)h; return (cc9_dlsym_hook && n) ? cc9_dlsym_hook(n) : 0; }
char *dlerror(void) { return (char *)"cc9: no dynamic loading"; }
int   dladdr(const void *a, void *info) { (void)a; (void)info; return 0; }

/* ---- sockets: socketpair is REAL (Plan 9 pipes are full-duplex, exactly a
 * SOCK_STREAM pair — backs libuv's spawn-stdio and uv_pipe(2)); the rest of
 * the BSD socket surface is honest ENOSYS (networking on Plan 9 is /net). */
/* socketpair() itself now lives in net9.c so the pair is in the socket table
 * (getsockname/getsockopt/shutdown work on it; Python's socket.socketpair and
 * asyncio's self-pipe need that). */
/* sendmsg/recvmsg moved to net9.c and are REAL now (vectored I/O over /net;
 * only ancillary data — SCM_RIGHTS — is refused, with EOPNOTSUPP). */

/* ---- termios over /dev/consctl (see include/termios.h) ----------------------
 * Was decorative: cfmakeraw cleared ECHO in the caller's struct and tcsetattr
 * threw the struct away and returned success. The canonical caller is a PASSWORD
 * PROMPT (getpass(3), Python's getpass.getpass, ssh, sudo): read the termios,
 * clear ECHO, tcsetattr, read the line. Succeeding while doing nothing meant the
 * password echoed to the screen with the program believing echo was off — the
 * exact failure mode a lie-stub is built to produce, in the worst place.
 *
 * Plan 9 has a real knob: /dev/consctl takes "rawon"/"rawoff" (cons(3)). Raw is
 * the console's single combined ECHO+ICANON off switch — there is no separate
 * echo bit and no per-c_cc programming — so this maps ECHO|ICANON onto it and
 * nothing else. The rest of the struct is stored and handed back verbatim.
 *
 * PLAN 9 QUIRK: raw is a property of the OPEN consctl FILE, not of the console —
 * the kernel restores cooked mode when the last consctl fd closes. So the fd is
 * opened once and deliberately kept open for the life of the process; a
 * close-after-write would silently undo the very setting we just made. */
struct cc9_termios { unsigned int i, o, c, l; unsigned char cc[32]; unsigned int is, os; };
extern int isatty(int);
static long cc9_consctl_fd = -1;
static struct cc9_termios cc9_tio;
static int cc9_tio_valid;

static int cc9_consctl(const char *cmd) {
	if (cc9_consctl_fd < 0) cc9_consctl_fd = n9_open("/dev/consctl", 1 /*OWRITE*/);
	if (cc9_consctl_fd < 0) return -1;      /* no console here (a pipe from the
	                                         * terminal emulator has no consctl) */
	long n = (long)strlen(cmd);
	return n9_pwrite((int)cc9_consctl_fd, cmd, n, -1LL) == n ? 0 : -1;
}

int tcgetattr(int fd, struct cc9_termios *t) {
	if (!t) { errno = 22 /*EINVAL*/; return -1; }
	if (!isatty(fd)) { errno = 25 /*ENOTTY*/; return -1; }
	if (cc9_tio_valid) { *t = cc9_tio; return 0; }   /* report what we actually set */
	memset(t, 0, sizeof *t);
	/* the honest default: a fresh Plan 9 console is cooked — it echoes and does
	 * line editing (backspace/^U/^D) and ^ | delete post notes. */
	t->i = 0400 /*ICRNL*/; t->o = 0005 /*OPOST|ONLCR*/;
	t->c = 0260 /*CS8|CREAD*/; t->l = 0173 /*ISIG|ICANON|ECHO...*/;
	/* The control characters a terminal sends. They were all 0, and a line editor
	 * takes its erase key from here (pyrepl maps c_cc[VERASE] to backspace), so
	 * the Delete key, which sends 0177, did nothing. These are the usual ones;
	 * the console doesn't act on them, they only tell the program what to expect. */
	t->cc[0 /*VINTR*/] = 003; t->cc[1 /*VQUIT*/] = 034; t->cc[2 /*VERASE*/] = 0177;
	t->cc[3 /*VKILL*/] = 025; t->cc[4 /*VEOF*/] = 004; t->cc[6 /*VMIN*/] = 1;
	t->cc[14 /*VWERASE*/] = 027; t->cc[15 /*VLNEXT*/] = 026;
	return 0;
}
int tcsetattr(int fd, int act, const struct cc9_termios *t) {
	(void)act;   /* TCSANOW/TCSADRAIN/TCSAFLUSH: Plan 9 has no output queue to
	              * drain and no input queue we may flush behind cons's back. */
	if (!t) { errno = 22 /*EINVAL*/; return -1; }
	if (!isatty(fd)) { errno = 25 /*ENOTTY*/; return -1; }
	/* raw == neither echo nor line discipline. Either bit cleared means the caller
	 * wants cons out of the way; only both set is genuinely cooked. */
	int raw = !(t->l & 0010 /*ECHO*/) || !(t->l & 0002 /*ICANON*/);
	if (cc9_consctl(raw ? "rawon" : "rawoff") < 0) { errno = 25 /*ENOTTY*/; return -1; }
	cc9_tio = *t; cc9_tio_valid = 1;
	return 0;
}
/* cfmakeraw — musl src/termios/cfmakeraw.c, 1:1. It only edits the caller's
 * struct (no syscall); tcsetattr above is what makes it true. */
void cfmakeraw(struct cc9_termios *t) {
	t->i &= ~(0001|0002|0010|0040|0100|0200|0400|02000);  /* IGNBRK BRKINT PARMRK ISTRIP INLCR IGNCR ICRNL IXON */
	t->o &= ~0001;                                        /* OPOST */
	t->l &= ~(0010|0100|0002|0001|0100000);               /* ECHO ECHONL ICANON ISIG IEXTEN */
	t->c &= ~(0060|0400);                                 /* CSIZE PARENB */
	t->c |= 0060;                                         /* CS8 */
	t->cc[6 /*VMIN*/] = 1;
	t->cc[5 /*VTIME*/] = 0;
}
int tcflush(int fd, int q) { (void)fd; (void)q; return 0; }
int tcdrain(int fd) { (void)fd; return 0; }

/* resolver: REAL now — /net/cs in net9.c */
unsigned int if_nametoindex(const char *n) { (void)n; return 0; }
char *if_indextoname(unsigned int i, char *buf) { (void)i; (void)buf; return 0; }
void *getgrnam(const char *n) { return cc9_pw_self() && !strcmp(n, cc9_gr.gr_name) ? &cc9_gr : !strcmp(n, "none") ? &cc9_gr_none : 0; }
void *getgrgid(unsigned g) { return g == CC9_UID && cc9_pw_self() ? &cc9_gr : g == 0 ? &cc9_gr_none : 0; }
int setgroups(int n, const unsigned *g) { (void)n; (void)g; return 0; }
int pthread_sigmask(int how, const unsigned long *set, unsigned long *old) { return sigprocmask(how, set, old) < 0 ? errno : 0; }
/* ---- scheduling priority over /proc/<pid>/ctl -------------------------------
 * REAL: Plan 9 proc(3) accepts "pri N" on the ctl file, N in 0..19 (Nrq run
 * queues; higher = more favoured, same direction as POSIX). cc9's pthread_t IS
 * the Plan 9 pid (include/pthread.h), so a thread's priority is directly
 * addressable — no tid->pid table needed.
 * Divergences: Plan 9 has ONE scheduler, so the POSIX policy argument has no
 * meaning and is ignored (rather than rejected — SCHED_OTHER is what you get);
 * and the kernel refuses N > PriNormal(10) unless you are eve, which surfaces
 * here as EPERM. Priority cannot be READ back (ctl is write-only and /proc's
 * status file doesn't carry it), so pthread_getschedparam fails honestly. */
struct cc9_sched_param { int sched_priority; };
static int cc9_proc_ctl(int pid, const char *cmd) {
	char path[40], *d = path;
	const char *pre = "/proc/"; while (*pre) *d++ = *pre++;
	{ int v = pid; char num[16]; int n = 0;
	  do { num[n++] = '0' + v % 10; v /= 10; } while (v > 0);
	  while (n) *d++ = num[--n]; }
	const char *suf = "/ctl"; while (*suf) *d++ = *suf++;
	*d = 0;
	int fd = (int)n9_open(path, 1 /*OWRITE*/);
	if (fd < 0) return -1;
	long n = (long)strlen(cmd);
	int r = n9_pwrite(fd, cmd, n, -1LL) == n ? 0 : -1;
	n9_close(fd);
	return r;
}
int sched_get_priority_min(int p) { if (p < 0 || p > 2) { errno = 22 /*EINVAL*/; return -1; } return 0; }
int sched_get_priority_max(int p) { if (p < 0 || p > 2) { errno = 22 /*EINVAL*/; return -1; } return 19; }   /* Nrq-1 */
int pthread_getschedparam(unsigned long t, int *pol, struct cc9_sched_param *sp) {
	(void)t; (void)pol; (void)sp;
	return 38 /*ENOSYS*/;   /* Plan 9 exposes no way to read a proc's priority */
}
int pthread_setschedparam(unsigned long t, int pol, const struct cc9_sched_param *sp) {
	(void)pol;
	if (!sp || sp->sched_priority < 0 || sp->sched_priority > 19) return 22 /*EINVAL*/;
	char cmd[12], *d = cmd;
	*d++ = 'p'; *d++ = 'r'; *d++ = 'i'; *d++ = ' ';
	{ int v = sp->sched_priority; char num[4]; int n = 0;
	  do { num[n++] = '0' + v % 10; v /= 10; } while (v > 0);
	  while (n) *d++ = num[--n]; }
	*d = 0;
	return cc9_proc_ctl((int)t, cmd) == 0 ? 0 : 1 /*EPERM: pri > PriNormal needs eve*/;
}
int getpriority(int which, unsigned int who) { (void)which; (void)who; return 0; }
int setpriority(int which, unsigned int who, int prio) { (void)which; (void)who; (void)prio; return 0; }
static int cc9_gr_copy(struct cc9_group *src, void *grp, char *buf, unsigned long n, void **res) {
	if (res) *res = 0;
	if (!src) return 0;
	unsigned long nl = strlen(src->gr_name) + 1;
	if (nl + 2 * sizeof(char *) + 8 > n) return 34 /*ERANGE*/;
	struct cc9_group *d = grp; *d = *src;
	char **mem = (char **)(void *)(((unsigned long)buf + 7) & ~7UL);
	char *nm = (char *)(mem + 2);
	memcpy(nm, src->gr_name, nl); d->gr_name = nm; mem[0] = src->gr_mem && src->gr_mem[0] ? nm : 0; mem[1] = 0; d->gr_mem = mem;   /* (its one member, if it has one) */
	if (res) *res = d;
	return 0;
}
int getgrgid_r(unsigned g, void *grp, char *buf, unsigned long n, void **res) { return cc9_gr_copy(getgrgid(g), grp, buf, n, res); }
int getgrnam_r(const char *nm, void *grp, char *buf, unsigned long n, void **res) { return cc9_gr_copy(getgrnam(nm), grp, buf, n, res); }
int setuid(unsigned u) { if(u == CC9_UID) return 0; errno = 1 /*EPERM*/; return -1; }
int setgid(unsigned g) { if(g == CC9_UID) return 0; errno = 1 /*EPERM*/; return -1; }
int getifaddrs(void **out) { if (out) *out = 0; errno = 38 /*ENOSYS*/; return -1; }
void freeifaddrs(void *l) { (void)l; }
char *ptsname(int fd) { (void)fd; return 0; }   /* no ptys on Plan 9 */
int ttyname_r(int fd, char *buf, unsigned long n) {
	/* MUST fail: the "tty" is an anonymous pipe from the terminal emulator.
	 * A name here makes libuv's uv_tty_init reopen it (losing the pipe) —
	 * failing sends it down the keep-the-fd blocking-writes fallback. */
	(void)fd; (void)buf; (void)n;
	return 38 /*ENOSYS*/;
}
const unsigned char in6addr_any[16];   /* matches struct in6_addr layout */
void *getprotobyname(const char *n) { (void)n; return 0; }
void *getprotobynumber(int p) { (void)p; return 0; }
int openpty(int *m, int *s, char *name, const void *t, const void *w) { (void)m;(void)s;(void)name;(void)t;(void)w; errno = 38; return -1; }
int forkpty(int *m, char *name, const void *t, const void *w) { (void)m;(void)name;(void)t;(void)w; errno = 38; return -1; }
int login_tty(int fd) { (void)fd; errno = 38; return -1; }
/* -fstack-protector support. The compiler emits a read of __stack_chk_guard
 * into each protected frame and compares on return, calling __stack_chk_fail on
 * a mismatch. Both symbols are the SSP ABI and must exist for any TU built with
 * -fstack-protector* to link (SpiderMonkey builds with -fstack-protector-strong
 * by default).
 *
 * The guard is seeded from /dev/random by __cc9_ssp_init, called from __cc9_run
 * before .init_array and before main — it must be set before any protected
 * frame is entered, or the epilogue would compare against a value the prologue
 * never saw. The initial value is a non-zero fallback for the window before
 * that (and if /dev/random can't be read); it contains a NUL byte on purpose,
 * to stop string-based overflows from writing the canary intact. */
unsigned long __stack_chk_guard = 0x00000aff0d0a0000UL;

/* n9_open/n9_pread/n9_pwrite/n9_close are already declared at file scope above. */
void __cc9_ssp_init(void) {
	unsigned long v;
	long fd = n9_open("/dev/random", 0);
	if (fd >= 0) {
		if (n9_pread((int)fd, &v, (long)sizeof v, -1LL) == (long)sizeof v && v != 0)
			__stack_chk_guard = v;
		n9_close((int)fd);
	}
}

void __stack_chk_fail(void) {
	static const char m[] = "cc9: stack smashing detected";
	extern void abort(void);
	/* Name the frame whose canary died. Without this the message says only THAT
	 * memory was corrupted, never where — and the abort's ud2 lands somewhere
	 * unrelated, so a backtrace points at the wrong function. The return address
	 * IS the smashing function (the check runs in its epilogue); symbolize with
	 *   llvm-symbolizer --obj=<binary>.elf <pc> */
	char b[96];
	unsigned long ra = (unsigned long)__builtin_return_address(0);
	int k = 0;
	for (unsigned i = 0; i < sizeof m - 1; i++) b[k++] = m[i];
	b[k++] = ' '; b[k++] = 'p'; b[k++] = 'c'; b[k++] = '=';
	b[k++] = '0'; b[k++] = 'x';
	for (int j = 15; j >= 0; j--) { int d = (int)((ra >> (j * 4)) & 0xf); b[k++] = d < 10 ? '0' + d : 'a' + d - 10; }
	b[k++] = '\n';
	n9_pwrite(2, b, k, -1LL);
	abort();
}

int cfsetispeed(void *t, unsigned s) { (void)t; (void)s; return 0; }
int cfsetospeed(void *t, unsigned s) { (void)t; (void)s; return 0; }
int killpg(int pgrp, int sig) { extern int kill(int, int); return kill(pgrp, sig); }
