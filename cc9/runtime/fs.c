/* cc9 filesystem layer — POSIX file API over Plan 9 syscalls (a small slice of
 * APE). Plan 9 has no POSIX stat: STAT/FSTAT fill a wire-format Dir (stat(5));
 * we parse the fields we need. Directory reads return concatenated Dir entries.
 * POSIX O_RDONLY/WRONLY/RDWR (0/1/2) happen to equal Plan 9 OREAD/OWRITE/ORDWR. */
typedef unsigned long size_t;
#include <sys/stat.h>
#include <sys/file.h>
#include <dirent.h>
#include <fcntl.h>
#include <errno.h>

extern long n9_open(const char *, int);
extern long n9_create(const char *, int, unsigned long);
extern long n9_close(int);
extern long n9_pread(int, void *, long, long long);
extern long n9_pwrite(int, const void *, long, long long);
extern long n9_seek(long long *, int, long long, int);
extern long n9_semacquire(int *, int);
extern long n9_semrelease(int *, int);
extern long n9_stat(const char *, unsigned char *, int);
extern long n9_fstat(int, unsigned char *, int);
extern long n9_remove(const char *);
extern long n9_chdir(const char *);
extern long n9_fd2path(int, char *, int);
extern void *malloc(size_t); extern void free(void *);
extern void *memset(void *, int, size_t);
extern size_t strlen(const char *);

/* Defined below; declared here because open() (above them) must map its errno
 * from the kernel's error string rather than guess. */
int cc9_errno_from_errstr(void);
int cc9_errno_from_errstr_or(int dflt);

#define OTRUNC 16
#define DMDIR  0x80000000UL

static unsigned long long le(const unsigned char *p, int n){
	unsigned long long v=0; for(int i=0;i<n;i++) v |= (unsigned long long)p[i]<<(8*i); return v;
}
/* Fill struct stat from a wire Dir (stat(5)): mode@21 atime@25 mtime@29
 * length@33 qid.path@13. Little-endian. */
static void dir_to_stat(const unsigned char *b, struct stat *st){
	memset(st, 0, sizeof *st);
	unsigned long mode = (unsigned long)le(b+21,4);
	/* Dir.type (the serving device's character, wire offset 2): '|' = pipe.
	 * Reporting pipes as S_IFIFO is load-bearing — libuv's uv_guess_handle
	 * classifies fds by fstat, and a pipe reported as S_IFREG sends stream
	 * users (nvim RPC channels) down the blocking-file path, which wedges. */
	unsigned dtype = (unsigned)le(b+2,2);
	st->st_ino  = le(b+13,8);
	st->st_dev  = (dtype << 16) | (unsigned)(le(b+4,4) & 0xffff);   /* the device's letter and instance */
	st->st_size = (long)le(b+33,8);
	if(dtype == '|')
		st->st_mode = S_IFIFO | (mode & 0777);
	/* a file of the console device or of devcons' relatives (/dev/null,
	 * /dev/zero, /dev/random, /dev/cons): a character device */
	else if((dtype == 'c' || dtype == 'y') && !(mode & DMDIR))
		st->st_mode = S_IFCHR | (mode & 0777);
	else
		st->st_mode = ((mode & DMDIR) ? S_IFDIR : S_IFREG) | (mode & 0777);
	st->st_nlink = 1;
	st->st_uid = st->st_gid = 1000;          /* CC9_UID (posix_llvm.c): the one user owns everything */
	st->st_atim.tv_sec = (long)le(b+25,4);
	st->st_mtim.tv_sec = (long)le(b+29,4);
	st->st_ctim.tv_sec = st->st_mtim.tv_sec;
	st->st_blksize = 8192;
	st->st_blocks = (st->st_size + 511) / 512;
}

static int streq(const char *a, const char *b){ while(*a&&*a==*b){a++;b++;} return *a==*b; }

/* Resolve an *at() (dfd, path) pair to a plain path. Plan 9 has no openat
 * family, so a relative path is rebased onto the parent fd's path (fd2path);
 * absolute paths and AT_FDCWD pass through. This is what makes libc++'s
 * fd-threaded remove_all recurse into the right subdirectories. */
static const char *at_path(int dfd, const char *path, char *buf, int bufsz){
	if(!path || path[0]=='/' || dfd==AT_FDCWD) return path;
	if(n9_fd2path(dfd, buf, bufsz) < 0) return path;   /* fall back; caller will error */
	int i=0; while(buf[i] && i<bufsz-2) i++;
	if(i==0 || buf[i-1]!='/') buf[i++]='/';
	int j=0; while(path[j] && i<bufsz-1) buf[i++]=path[j++];
	buf[i]=0; return buf;
}

/* O_APPEND: Plan 9 has no per-fd append mode, and write() below uses
 * n9_pwrite(fd,...,-1) = the fd's CURRENT offset — which is 0 after a fresh open, so
 * an "append" open silently OVERWRITES from the start (open(...,O_APPEND) from libc /
 * Rust OpenOptions::append; stdio's fopen("a") has its own fix in stdio.c). Track
 * O_APPEND fds and seek to EOF before each write so every write lands at the end.
 * Correct for the single-writer case; for concurrent appenders it re-seeks per write
 * (the closest Plan 9 offers — no atomic append primitive on /).
 * Known limits of the per-fd-number bitset (POSIX puts O_APPEND in the shared file
 * DESCRIPTION): it's carried across dup()/dup2() but NOT set/reported via
 * fcntl(F_SETFL/F_GETFL), and fds >= APPEND_MAX degrade to seek-once-at-open. */
#define APPEND_MAX 8192
static unsigned long append_bits[APPEND_MAX/64];
static void append_set(int fd, int on){
	if(fd < 0 || fd >= APPEND_MAX) return;
	/* Atomic RMW: open()/close()/dup2 on fds sharing a 64-fd word run concurrently
	 * (cc9 threads are rfork(RFMEM) procs), and a torn |=/&= could resurrect a cleared
	 * append bit onto a just-freed fd number that a later non-append open reuses ->
	 * phantom seek-to-EOF -> exactly the silent data loss this whole fix exists to kill.
	 * (Every sibling shared table in this commit — ns_tab, atexit, atom — is locked.) */
	if(on) __atomic_fetch_or (&append_bits[fd>>6],  (1UL<<(fd&63)), __ATOMIC_SEQ_CST);
	else   __atomic_fetch_and(&append_bits[fd>>6], ~(1UL<<(fd&63)), __ATOMIC_SEQ_CST);
}
static int append_get(int fd){
	if(fd < 0 || fd >= APPEND_MAX) return 0;
	return (int)((append_bits[fd>>6] >> (fd&63)) & 1);
}
/* Drop fd's O_APPEND flag — called by close() and by dup2 (posix_llvm.c), which
 * rebinds fd to a different file that must not inherit the old append behavior. */
void cc9_append_onclose(int fd){ append_set(fd, 0); }
/* Carry O_APPEND to a dup'd fd (dup2/F_DUPFD): the append bit lives on the open
 * file description and is shared by every fd that names it. */
void cc9_append_carry_dup(int oldfd, int newfd){ if(append_get(oldfd)) append_set(newfd, 1); }

/* create(2) masks the permissions asked for with the parent directory's (a
 * file made 0666 in a 0755 directory comes out 0644); POSIX masks them with the
 * umask only. Put back what the directory took away. */
extern unsigned cc9_umask_get(void);
extern long n9_fwstat(int, unsigned char *, int);
static int build_wstat(unsigned char *buf, const char *name, unsigned long mode, unsigned long long length, unsigned long mtime);
static void cc9_fix_mode(int fd, unsigned long want, unsigned long dirbit){
	unsigned char st[256];
	if(n9_fstat(fd, st, sizeof st) < 41) return;
	unsigned long have = (unsigned long)le(st+21,4);
	if((have & 0777) == (want & 0777)) return;
	unsigned char b[128]; int n = build_wstat(b, 0, dirbit | (have & ~0777UL & ~DMDIR) | (want & 0777), ~0ULL, 0xFFFFFFFF);
	n9_fwstat(fd, b, n);
}
int open(const char *path, int flags, ...){
	if(streq(path,"/dev/urandom")) path="/dev/random";   /* Plan 9 entropy source */
	int omode = flags & O_ACCMODE;        /* OREAD/OWRITE/ORDWR == 0/1/2 */
	if(flags & O_TRUNC) omode |= OTRUNC;
	unsigned long perm = (flags & O_DIRECTORY) ? (DMDIR|0777) : 0666;
	long fd;
	int made = 0;
	if(flags & O_CREAT){
		/* the mode argument, less the umask (it used to be ignored: 0666 always) */
		__builtin_va_list ap; __builtin_va_start(ap, flags);
		unsigned mode = __builtin_va_arg(ap, unsigned);
		__builtin_va_end(ap);
		if(!(flags & O_DIRECTORY)) perm = mode & 0777 & ~cc9_umask_get();
		made = 1;
		/* Plan 9 create() ALWAYS truncates an existing file, so using it for a
		 * bare O_CREAT would silently destroy data. Only create() when the file
		 * must be made/truncated; otherwise open the existing file in place. */
		if(flags & O_EXCL){
			struct stat st; if(stat(path,&st)==0){ errno=EEXIST; return -1; }   /* must not exist */
			fd = n9_create(path, omode, perm);
		} else if(flags & O_TRUNC){
			struct stat st; made = stat(path,&st) != 0;   /* an existing file keeps its mode */
			fd = n9_create(path, omode, perm);
		} else {
			fd = n9_open(path, omode);                 /* keep existing contents */
			if(fd < 0) fd = n9_create(path, omode, perm);   /* absent -> create */
			else made = 0;
		}
	} else fd = n9_open(path, omode);
	/* Map the real error rather than assert one. This used to be
	 * `errno = (flags & O_CREAT) ? EACCES : ENOENT`, i.e. EVERY plain open that
	 * failed claimed the file did not exist — a permission denial, a non-directory
	 * component, or opening a directory for writing all came back ENOENT, and the
	 * errstr was never stashed so the caller could not even see the real message.
	 * Callers branch on this (std::fs, libc++ filesystem), so it has to be true. */
	if(fd < 0){
		errno = cc9_errno_from_errstr_or((flags & O_CREAT) ? EACCES : ENOENT);
		/* creating a file in a directory that is not there: some file servers
		 * (the RAM file system behind /tmp) call that "permission denied" */
		if((flags & O_CREAT) && (errno == EACCES || errno == EPERM)){
			char par[1024]; int k = 0, slash = -1;
			for(; path[k] && k < (int)sizeof par - 1; k++){ par[k] = path[k]; if(path[k] == '/') slash = k; }
			if(!path[k]){
				unsigned char st[256];
				if(slash > 0) par[slash] = 0; else if(slash == 0) par[1] = 0; else { par[0] = '.'; par[1] = 0; }
				if(n9_stat(par, st, sizeof st) < 0) errno = ENOENT;
				else if(!(st[24] & 0x80)) errno = ENOTDIR;
				else errno = EACCES;
			}
		}
		return -1;
	}
	{ extern unsigned long cc9_nofile_soft; if((unsigned long)fd >= cc9_nofile_soft){ n9_close((int)fd); errno = EMFILE; return -1; } }   /* RLIMIT_NOFILE */
	{ extern void cc9_tty_set(int,int); cc9_tty_set((int)fd, streq(path,"/dev/cons") || streq(path,"#c/cons")); }
	if(made && !(flags & O_DIRECTORY)) cc9_fix_mode((int)fd, perm, 0);
	if(flags & O_APPEND){                   /* O_APPEND: start at EOF, and mark for per-write seek */
		append_set((int)fd, 1);
		long long e = 0; n9_seek(&e, (int)fd, 0, 2 /*SEEK_END*/);
	}
	/* O_CLOEXEC used to be dropped on the floor here, so an fd opened
	 * close-on-exec survived into EVERY spawned child. SQLite opens its
	 * database files this way on purpose, and ladybird's WebContent was
	 * inheriting the UI process's open History.db/Ladybird.db handles — with
	 * the lock-free "unix-none" VFS this port uses, that is several processes
	 * holding writable handles to a database only one of them believes it
	 * owns. The poll table is the single source of CLOEXEC truth (execve
	 * consults it), so record it there. */
	if(flags & O_CLOEXEC){
		extern void cc9_poll_mark_cloexec(int);
		cc9_poll_mark_cloexec((int)fd);
	}
	return (int)fd;
}
int openat(int dfd, const char *path, int flags, ...){ char b[1024]; return open(at_path(dfd,path,b,sizeof b), flags); }
/* poll.c readiness layer (libuv): fds with a reader thread or O_NONBLOCK are
 * served from its ring buffer; everything else takes the direct path. */
extern int cc9_poll_owned(int);
extern long cc9_poll_read(int, void *, long);
extern void cc9_poll_onclose(int);
extern void cc9_net_onclose(int);
extern void cc9_shm_forget_fd(int);
static void lk_onclose(int fd);
int close(int fd){ { extern int cc9_private_fd(int); if(cc9_private_fd(fd)){ errno=EBADF; return -1; } } { extern void cc9_tty_set(int,int); cc9_tty_set(fd, 0); } lk_onclose(fd); append_set(fd, 0); cc9_poll_onclose(fd); cc9_net_onclose(fd); cc9_shm_forget_fd(fd); if(n9_close(fd) < 0){ errno = cc9_errno_from_errstr_or(EBADF); return -1; } { extern void cc9_poll_afterclose(int); cc9_poll_afterclose(fd); } return 0; }
/* EIO is the FALLBACK, not the answer. These carry socket traffic (net9.c reads
 * and writes /net data fds through them), where the difference between a peer
 * hangup (ECONNRESET) and a generic I/O error decides whether the caller retries,
 * reports a clean disconnect, or gives up — and "interrupted" must surface as
 * EINTR so retry loops actually retry. */
long read(int fd, void *buf, size_t n){
	if(cc9_poll_owned(fd)) return cc9_poll_read(fd, buf, (long)n);
	/* A connected /net stream socket is always read through the poll layer: its
	 * reader thread sits in the kernel read and this thread waits on a
	 * semaphore. Under h9 a proc blocked in a host-socket read is not woken by
	 * a note, so a process waiting for a reply could not be signalled at all
	 * (SIGTERM to a multiprocessing worker blocked on its manager did nothing,
	 * and its parent's join() never returned); a semaphore wait is woken. */
	{
		extern int cc9_net_stream_connected(int) __attribute__((weak));
		extern int cc9_poll_adopt(int);
		if(cc9_net_stream_connected && cc9_net_stream_connected(fd) && cc9_poll_adopt(fd))
			return cc9_poll_read(fd, buf, (long)n);
	}
	long r=n9_pread(fd,buf,(long)n,-1);
	if(r<0){ extern int cc9_was_hungup(void); if(cc9_was_hungup()) return 0; errno=cc9_errno_from_errstr_or(EIO); }
	/* A Plan 9 pipe keeps write boundaries: one read returns one write. POSIX
	 * read() returns whatever is queued, and programs count on it (a reader that
	 * drains "everything written so far" in one call; the bytes a signal handler
	 * puts on a wakeup pipe). The pipe's stat length is the bytes still queued,
	 * so after a short read keep taking what is already there; these reads
	 * cannot block unless another reader gets in first.
	 *
	 * The stat costs as much as the read, and a stream of small messages paid
	 * it once a message (a third slower than one read each). So one stat
	 * covers up to eight reads of what it reported; the count is kept small
	 * because every read made on an old stat is a chance for another reader
	 * of the same pipe to have emptied it, and then this one blocks with
	 * bytes in hand. */
	if(r>0 && (size_t)r<n){
		unsigned char st[256];
		while((size_t)r<n){
			if(n9_fstat(fd, st, sizeof st) < 41 || st[2] != '|' || st[3] != 0) break;
			unsigned long q=0; for(int i=7;i>=0;i--) q=(q<<8)|st[33+i];
			if(q==0) break;
			for(int i=0; i<8 && q>0 && (size_t)r<n; i++){
				long k=n9_pread(fd,(char*)buf+r,(long)(n-(size_t)r < q ? n-(size_t)r : q),-1);
				if(k<=0) return r;
				r+=k; q-=(unsigned long)k;
			}
		}
	}
	return r; }
extern void cc9_trace(const char *, int, long);
extern int cc9_poll_wowned(int);
extern long cc9_poll_write(int, const void *, long);
long write(int fd, const void *buf, size_t n){
	/* O_APPEND takes precedence over the nonblocking write ring: the ring's
	 * writer thread pwrites at the fd's current offset (seeked to EOF only once),
	 * which loses per-write append semantics under a second writer. An
	 * append+nonblock fd is rare, so serve it on the synchronous seek-to-EOF path
	 * rather than teach the ring to re-seek. */
	{ extern int cc9_net_isdgram(int) __attribute__((weak));   /* a datagram is one write: the ring would join two */
	  if(cc9_poll_wowned(fd) && !append_get(fd) && !(cc9_net_isdgram && cc9_net_isdgram(fd))) return cc9_poll_write(fd, buf, (long)n); }  /* O_NONBLOCK: ring + honest POLLOUT */
	if(append_get(fd)){ long long e=0; n9_seek(&e, fd, 0, 2 /*SEEK_END*/); }  /* O_APPEND: write at current EOF */
	{	/* RLIMIT_FSIZE: a file may not grow past the soft limit (EFBIG; no SIGXFSZ) */
		extern unsigned long cc9_rlim[16][2];
		if(cc9_rlim[1][0] != ~0ul && n > 0){
			long long pos = 0;
			if(n9_seek(&pos, fd, 0, 1 /*SEEK_CUR*/) >= 0){
				if((unsigned long)pos >= cc9_rlim[1][0]){ errno = EFBIG; return -1; }
				if((unsigned long)pos + n > cc9_rlim[1][0]) n = cc9_rlim[1][0] - (unsigned long)pos;
			}
		}
	}
	{ extern void cc9_poll_wrote(int, long); cc9_poll_wrote(fd, (long)n); }
	long r=n9_pwrite(fd,buf,(long)n,-1);
	{ extern void cc9_poll_wrote(int, long); if(r != (long)n) cc9_poll_wrote(fd, (r < 0 ? 0 : r) - (long)n); }
	int e=r<0 ? cc9_errno_from_errstr_or(EIO) : 0;   /* before cc9_trace: its first call opens a file, which replaces errstr */
	cc9_trace("write", fd, r);
	if(r<0){
		/* A write to a pipe whose reader is gone fails "i/o on hungup channel"
		 * and posts the "sys: write on closed pipe" note (crt0 turns that into
		 * SIGPIPE and sets cc9_sigpipe_seen). POSIX's errno for it is EPIPE; a
		 * /net socket keeps ECONNRESET. The note handler's own syscalls can
		 * clear errstr before we read it, hence the flag as well. */
		extern volatile int cc9_sigpipe_seen; extern int cc9_net_issock(int);
		/* 9front's pipe write posts that same note for ANY failed write, one
		 * cut short by a signal included (devpipe.c:/^pipewrite). That write
		 * fails "interrupted" and is EINTR, not a broken pipe. */
		if(e==EINTR) cc9_sigpipe_seen=0;
		else if(cc9_sigpipe_seen || e==ECONNRESET){
			if(!cc9_net_issock(fd)) e=EPIPE;
			cc9_sigpipe_seen=0;
		}
		errno=e;
	}
	return r; }
long pread(int fd, void *buf, size_t n, long off){ return n9_pread(fd,buf,(long)n,off); }
long pwrite(int fd, const void *buf, size_t n, long off){ return n9_pwrite(fd,buf,(long)n,off); }
long lseek(int fd, long off, int whence){
	long long r=0;
	if(n9_seek(&r,fd,off,whence)<0){
		errno=cc9_errno_from_errstr_or(EIO);
		/* a pipe cannot be positioned: POSIX says ESPIPE, and callers test for it
		 * (opening a pipe for append tries to seek to its end and expects this) */
		unsigned char st[256];
		if(errno==EIO && n9_fstat(fd, st, sizeof st) >= 8 && (st[2] | (st[3] << 8)) == '|') errno = ESPIPE;
		return -1;
	}
	return (long)r;
}

extern long n9_errstr(char *, int);
static int cc9_contains(const char *h, const char *n){
	for(; *h; h++){ const char *a=h,*b=n; while(*b && *a==*b){a++;b++;} if(!*b) return 1; }
	return 0;
}
/* Map the Plan 9 last-error string (errors are text on Plan 9) to a POSIX errno.
 * Substring-matches the common kernel messages; falls back to ENOENT for the
 * unrecognized (the historical cc9 default). std::filesystem error_code checks
 * (e.g. temp_directory_path expecting permission_denied) depend on this.
 * ponytail: substring table, inherently lossy — Plan 9 has no errno, so the
 * mapping can only ever be best-effort. Upgrade path is to add cases as new
 * kernel strings surface (not to restructure); the raw errstr is the source of
 * truth and could instead be threaded into std::system_error::what() verbatim. */
/* Last kernel errstr + the errno it mapped to, for io::Error message fidelity
 * (Rust's error_string shows the real Plan 9 string instead of "os error N").
 *
 * PER-THREAD, exactly like errno, via pthread.c's weak stack-range slot (a
 * thread-free link leaves the symbol unsatisfied and uses the global below).
 * It was process-global, on the theory that "a caller compares the stashed errno
 * to the one it holds so a stale string can't mislabel". That does not hold: two
 * unrelated failures on two threads share an errno all the time (ENOENT), the
 * comparison passes, and the caller prints another thread's error text — Servo
 * reported a missing font dir as "file does not exist: '.../reg.sqlite-wal'". */
extern char *cc9_thread_errstr_slot(int **, int *) __attribute__((weak));
static char cc9_global_errstr[160];
static int cc9_global_errstr_errno = 0;
/* Returns the calling thread's stash and, via cap_out, how big it is — the
 * per-thread buffer is defined in pthread.c, so its size must travel with the
 * pointer rather than be repeated here. */
static char *cc9_errstr_buf(int **eno_out, int *cap_out){
	if(cc9_thread_errstr_slot){
		int *e = 0, cap = 0; char *b = cc9_thread_errstr_slot(&e, &cap);
		if(b && cap > 0){ if(eno_out) *eno_out = e; *cap_out = cap; return b; }
	}
	if(eno_out) *eno_out = &cc9_global_errstr_errno;
	*cap_out = (int)sizeof cc9_global_errstr;
	return cc9_global_errstr;
}
const char *__n9_errstr_last(int *eno){
	int *slot_eno, cap;
	const char *buf = cc9_errstr_buf(&slot_eno, &cap);
	if(eno) *eno = *slot_eno;
	return buf;
}
/* `dflt` is what an unrecognised message maps to. It is a parameter because the
 * right guess depends on the call: a failed open of an unknown-shaped error is
 * most likely ENOENT, but a failed read/write is not — reporting a dead socket as
 * "file not found" sends the caller somewhere useless. */
/* "does not exist", or no permission to look? A walk that stops at a directory
 * without search permission comes back from the kernel as "file does not
 * exist" (9P's walk carries no error for the name it stopped at), but POSIX
 * says EACCES, and programs act on the difference: rmtree skips a file that is
 * gone and repairs permissions on one it may not reach. So find the nearest
 * directory above the name that does exist, and see whether it can be searched.
 * e is the error string, which quotes the name. One stat when the parent is
 * there, which is the usual case. */
static int noent_is_denied(const char *e){
	const char *a = 0, *z = 0;
	for(const char *q = e; *q; q++) if(*q == '\''){ if(!a) a = q + 1; else z = q; }
	if(!a || !z || z <= a) return 0;
	char p[1024]; unsigned long n = (unsigned long)(z - a), k = 0;
	if(*a != '/'){                           /* a relative name: from the working directory */
		extern char *getcwd(char *, size_t);
		if(!getcwd(p, sizeof p - 1)) return 0;
		while(p[k]) k++;
		if(k == 0 || p[k-1] != '/') p[k++] = '/';
	}
	if(k + n >= sizeof p) return 0;
	for(unsigned long i = 0; i < n; i++) p[k + i] = a[i];
	p[k + n] = 0;
	unsigned char st[512];
	for(int depth = 0; depth < 40; depth++){
		char *t = p; while(*t) t++;
		while(t > p && *t != '/') t--;
		if(t == p) return 0;                 /* the parent is the root */
		*t = 0;
		if(n9_stat(p, st, sizeof st) >= 41){
			unsigned long mode = (unsigned long)le(st + 21, 4);
			return (mode & DMDIR) && !(mode & 0100);
		}
	}
	return 0;
}
int cc9_errno_from_errstr_or(int dflt){
	/* errstr fills the buffer (kernel NUL-terminates) but its return value is not
	 * the length — read the buffer directly. */
	char e[160]; e[0]=0; e[sizeof e-1]=0;
	n9_errstr(e, sizeof e - 1);
	int *stash_eno, cap;
	char *stash = cc9_errstr_buf(&stash_eno, &cap);
	int i = 0;
	for(; i < cap - 1 && e[i]; i++) stash[i] = e[i];
	stash[i] = 0;
	int r = dflt;
	if(e[0] == 0) ;
	else if(cc9_contains(e, "does not exist")) r = ENOENT;   /* (the default is not always ENOENT: a create's is EACCES) */
	else if(cc9_contains(e, "permission")) r = EACCES;
	else if(cc9_contains(e, "fd out of range") || cc9_contains(e, "not open")) r = EBADF;
	else if(cc9_contains(e, "exists"))     r = EEXIST;
	else if(cc9_contains(e, "name too long")) r = ENAMETOOLONG;
	else if(cc9_contains(e, "not empty"))  r = ENOTEMPTY;
	else if(cc9_contains(e, "not a directory") || cc9_contains(e, "not a dir")) r = ENOTDIR;
	else if(cc9_contains(e, "is a directory")) r = EISDIR;
	else if(cc9_contains(e, "i/o error"))  r = EIO;
	else if(cc9_contains(e, "refused"))    r = ECONNREFUSED;
	else if(cc9_contains(e, "connection reset") || cc9_contains(e, "hungup")) r = ECONNRESET;
	/* h9 serves /net from host sockets and reports the host's strerror text */
	else if(cc9_contains(e, "reset by peer")) r = ECONNRESET;
	else if(cc9_contains(e, "Broken pipe")) r = EPIPE;
	else if(cc9_contains(e, "already in use")) r = EADDRINUSE;
	else if(cc9_contains(e, "No route to host")) r = EHOSTUNREACH;
	else if(cc9_contains(e, "timed out"))  r = ETIMEDOUT;
	else if(cc9_contains(e, "unreachable")) r = EHOSTUNREACH;
	else if(cc9_contains(e, "address in use") || cc9_contains(e, "announce"))  r = EADDRINUSE;
	else if(cc9_contains(e, "interrupted")) r = EINTR;
	else if(cc9_contains(e, "too large")) r = EFBIG;      /* a write past the largest file */
	else if(cc9_contains(e, "file system full")) r = ENOSPC;
	/* segattach(2). Without these the default below turns "segments overlap"
	 * into ENOENT, i.e. "No such file or directory" for a segment that very
	 * much exists and is already mapped — which sent two separate
	 * investigations hunting a missing file. EEXIST is what it means: something
	 * already occupies that address. */
	else if(cc9_contains(e, "segments overlap")) r = EEXIST;
	else if(cc9_contains(e, "no free segments") || cc9_contains(e, "too many segments")) r = ENOMEM;
	else if(cc9_contains(e, "memory allocation failed") || cc9_contains(e, "no free memory")) r = ENOMEM;   /* rfork, segattach */
	if(r == ENOENT && cc9_contains(e, "does not exist") && noent_is_denied(e)) r = EACCES;
	*stash_eno = r;
	return r;
}
int cc9_errno_from_errstr(void){ return cc9_errno_from_errstr_or(ENOENT); }
int stat(const char *path, struct stat *st){
	unsigned char b[512]; long n=n9_stat(path,b,sizeof b);
	if(n<0){ errno=cc9_errno_from_errstr(); return -1; } dir_to_stat(b,st); return 0;
}
int fstat(int fd, struct stat *st){
	{ extern int cc9_private_fd(int); if(cc9_private_fd(fd)){ errno=EBADF; return -1; } }   /* the runtime's own (n9libc.c) */
	unsigned char b[512]; long n=n9_fstat(fd,b,sizeof b);
	if(n<0){ errno=EBADF; return -1; } dir_to_stat(b,st); return 0;
}
int lstat(const char *path, struct stat *st){ return stat(path, st); }   /* no symlink follow distinction */
int fstatat(int dfd, const char *path, struct stat *st, int flag){ (void)flag; char b[1024]; return stat(at_path(dfd,path,b,sizeof b), st); }

/* The existence check has to come first. Plan 9's create(2) truncates an existing
 * name rather than failing, and there is no exclusive-create mode: called with
 * DMDIR on an existing regular file it wipes the file's contents and still
 * reports success, so probing with create first would destroy the very file we
 * are about to refuse to overwrite. POSIX wants EEXIST for an existing name
 * anyway, so one stat serves both.
 * ponytail: TOCTOU window between stat and create — Plan 9 gives no O_EXCL to
 * close it, so this is the same race every Plan 9 mkdir carries.
 *
 * Failures otherwise map through errstr like the rest of this file. They used to
 * be reported as EACCES unless the name existed, which quietly breaks every
 * mkdir -p: create_dir_all (Rust) and mkdir -p only build a missing parent when
 * mkdir says ENOENT — told "permission denied", they abandon the whole chain. */
int mkdir(const char *path, mode_t m){
	struct stat st;
	if(stat(path, &st) == 0){ errno = EEXIST; return -1; }
	unsigned long perm = m & 0777 & ~cc9_umask_get();
	long fd = n9_create(path, 0/*OREAD*/, DMDIR|perm);
	if(fd < 0){ errno = cc9_errno_from_errstr(); return -1; }
	cc9_fix_mode((int)fd, perm, DMDIR);
	n9_close((int)fd);
	return 0;
}
int mkdirat(int dfd, const char *path, unsigned int m){ char b[1024]; return mkdir(at_path(dfd,path,b,sizeof b),m); }

extern long n9_wstat(const char *, unsigned char *, int);
extern long n9_fwstat(int, unsigned char *, int);
static void putle(unsigned char *p, unsigned long long v, int n){ for(int i=0;i<n;i++) p[i]=(unsigned char)(v>>(8*i)); }
/* Build a wstat Dir with all fields "don't change" (~0 / empty) except those
 * given: name (rename), mode (chmod), length (truncate), mtime. 0xFFFF.. = leave. */
static int build_wstat(unsigned char *buf, const char *name, unsigned long mode, unsigned long long length, unsigned long mtime){
	unsigned char *p = buf + 2;                 /* size filled last */
	putle(p,0xFFFF,2); p+=2;                     /* type */
	putle(p,0xFFFFFFFF,4); p+=4;                 /* dev */
	*p++ = 0xFF;                                 /* qid.type */
	putle(p,0xFFFFFFFF,4); p+=4;                 /* qid.vers */
	putle(p,~0ULL,8); p+=8;                      /* qid.path */
	putle(p,mode,4); p+=4;                       /* mode */
	putle(p,0xFFFFFFFF,4); p+=4;                 /* atime (not settable via wstat) */
	putle(p,mtime,4); p+=4;                      /* mtime */
	putle(p,length,8); p+=8;                     /* length */
	int nl = name ? (int)strlen(name) : 0;
	putle(p,nl,2); p+=2; for(int i=0;i<nl;i++) *p++=(unsigned char)name[i];   /* name */
	putle(p,0,2); p+=2; putle(p,0,2); p+=2; putle(p,0,2); p+=2;               /* uid,gid,muid */
	int total = (int)(p - buf);
	putle(buf, (unsigned)(total-2), 2);
	return total;
}
int chmod(const char *path, mode_t m){
	struct stat st; unsigned long keep=0; if(stat(path,&st)==0) keep = (st.st_mode&S_IFDIR)?DMDIR:0;
	unsigned char b[128]; int n=build_wstat(b,0,keep|(m&0777),~0ULL,0xFFFFFFFF);
	return n9_wstat(path,b,n)<0?(errno=EACCES,-1):0;
}
int fchmod(int fd, mode_t m){
	unsigned char st[256];
	if(n9_fstat(fd, st, sizeof st) < 41){ errno = EBADF; return -1; }
	unsigned long have = (unsigned long)le(st+21,4);     /* a directory keeps DMDIR (it used to be dropped: the wstat failed) */
	unsigned char b[128]; int n=build_wstat(b,0,(have & ~0777UL)|(m&0777),~0ULL,0xFFFFFFFF);
	if(n9_fwstat(fd,b,n)<0){ errno = cc9_errno_from_errstr_or(EPERM); return -1; }
	return 0;
}
/* Set mtime via wstat (atime is not settable on Plan 9 — callers ignore it). */
int cc9_set_mtime(const char *path, unsigned long secs){
	unsigned char b[128]; int n=build_wstat(b,0,0xFFFFFFFF,~0ULL,secs);
	return n9_wstat(path,b,n)<0?(errno=cc9_errno_from_errstr(),-1):0;
}
int cc9_fset_mtime(int fd, unsigned long secs){
	unsigned char b[128]; int n=build_wstat(b,0,0xFFFFFFFF,~0ULL,secs);
	return n9_fwstat(fd,b,n)<0?(errno=cc9_errno_from_errstr(),-1):0;
}
int fchmodat(int d, const char *p, mode_t m, int f){ (void)f; char b[1024]; return chmod(at_path(d,p,b,sizeof b),m); }
long pathconf(const char *p, int name){ (void)p; return name==4 ? 4096 : 255; }
long fpathconf(int fd, int name){ unsigned char st[256]; if(n9_fstat(fd, st, sizeof st) < 0){ errno = EBADF; return -1; } return name==4 ? 4096 : 255; }
/* Not always ENOENT: Plan 9's remove reports "directory not empty" and
 * "permission denied" too, and callers act on the difference — rmdir(2) is this
 * same call, and remove_dir_all/std::filesystem key their recursion off
 * ENOTEMPTY vs ENOENT. */
/* unlink() is for files: a directory is refused with EISDIR (Linux's answer;
 * rmdir() removes directories). Plan 9's remove takes either, so this used to
 * delete an empty directory and report ENOTEMPTY for a full one, and callers
 * that tell the two cases apart by the error (tempfile's cleanup) went wrong. */
int unlink(const char *path){
	unsigned char st[256];
	if(n9_stat(path, st, sizeof st) >= 41 && (st[24] & 0x80)){ errno = EISDIR; return -1; }
	if(n9_remove(path)<0){ errno=cc9_errno_from_errstr(); return -1; }
	return 0;
}
/* Does this directory hold anything? A directory read yields concatenated Dir
 * entries, so "no bytes" means "no entries". NB: this itself sets errstr, so
 * callers must map their error BEFORE asking. */
static int dir_has_entries(const char *path){
	long fd = n9_open(path, 0 /*OREAD*/);
	if(fd < 0) return 0;
	unsigned char b[256];
	long n = n9_pread((int)fd, b, sizeof b, -1);
	n9_close((int)fd);
	return n > 0;
}

/* rmdir(2), not just unlink: POSIX says a non-empty directory is ENOTEMPTY, and
 * remove_dir_all / std::filesystem::remove_all branch on exactly that to decide
 * whether to recurse or to treat the job as done.
 *
 * The file server's wording cannot be trusted for this — 9front's ramfs answers a
 * non-empty remove with a flat "invalid operation", which the errstr table maps to
 * its ENOENT default, i.e. "already gone". So work it out here instead: if the
 * target is still a directory and still has entries, the removal failed because it
 * is not empty, whatever the server chose to call it. */
int rmdir(const char *path){
	{	/* Plan 9's remove takes a file as readily as a directory: rmdir must not */
		unsigned char sb[256];
		if(n9_stat(path, sb, sizeof sb) >= 41 && !(sb[24] & 0x80)){ errno = ENOTDIR; return -1; }
	}
	if(n9_remove(path) == 0) return 0;
	int e = cc9_errno_from_errstr();   /* map first: the probe below clobbers errstr */
	if(e != EACCES && e != EPERM){
		struct stat st;
		if(stat(path, &st) == 0 && S_ISDIR(st.st_mode) && dir_has_entries(path))
			e = ENOTEMPTY;
	}
	errno = e;
	return -1;
}
int unlinkat(int dfd, const char *path, int flag){
	char b[1024];
	const char *p = at_path(dfd,path,b,sizeof b);
	return (flag & AT_REMOVEDIR) ? rmdir(p) : unlink(p);
}
/* C's remove(): a file or an empty directory */
int remove(const char *path){
	unsigned char st[256];
	if(n9_stat(path, st, sizeof st) >= 41 && (st[24] & 0x80)) return rmdir(path);
	return unlink(path);
}
int chdir(const char *path){ if(n9_chdir(path)<0){ errno=cc9_errno_from_errstr_or(ENOENT); return -1; } return 0; }
int access(const char *path, int mode){
	struct stat st;
	if(stat(path,&st) != 0) return -1;   /* stat set errno (ENOENT/…) */
	/* F_OK (0) = existence only. Plan 9 is effectively single-user, so we can't do a
	 * per-uid check — require the requested permission BIT to be present at all,
	 * which is far better than the old (void)mode that called a data file executable
	 * and an unwritable file writable. (X_OK=1 W_OK=2 R_OK=4) */
	if((mode & 1) && !(st.st_mode & 0111)){ errno = EACCES; return -1; }
	if((mode & 2) && !(st.st_mode & 0222)){ errno = EACCES; return -1; }
	if((mode & 4) && !(st.st_mode & 0444)){ errno = EACCES; return -1; }
	return 0;
}
/* Plan 9 has no ttys; a terminal emulator (alacritty9/vts/9term) talks to us
 * over PIPES, so there $TERM is the only marker we get — that's exactly the
 * environment such an emulator provides, and it's what lets nvim's TUI start.
 * (Redirections inside such a session still look like ttys — the ceiling.)
 *
 * But a bare console session has no $TERM and doesn't need the heuristic: its
 * fd 0 really IS /dev/cons, which we can just ask the kernel about. Without
 * that arm, `drawterm -G` (and the physical console) called the real console
 * not-a-terminal, so nvim's TUI refused to start and the editor hung forever
 * with zero output. Same exact-path test stdio.c:139 already uses. */
extern char *getenv(const char *);
extern int strcmp(const char *, const char *);
static int fd_is_cons(int fd){
	char p[128];
	return n9_fd2path(fd, p, sizeof p) >= 0 && strcmp(p, "/dev/cons") == 0;
}
/* Which descriptors can be a terminal at all. With $TERM set, every pipe on
 * fd 0-2 used to count as one, so a program whose parent had given it a pipe
 * (subprocess with stdin=PIPE) believed it was interactive. Now only what the
 * program was started with on fd 0-2, an open of /dev/cons, and dups of those
 * can be: a descriptor made here by pipe(), socket() or open() of anything
 * else is not, and execve() tells the next program which of its fd 0-2 are
 * such descriptors (/env/cc9notty: "<mask> <pid>"; exec keeps the pid, so a
 * note left by some other process is not taken for ours). */
extern int cc9_proc_pid(void);
static unsigned char cc9_maytty[128];   /* one bit per fd below 1024 */
static int cc9_tty_ready;
static void tty_init(void){
	if(cc9_tty_ready) return;
	cc9_tty_ready = 1;
	cc9_maytty[0] = 7;
	long fd = n9_open("/env/cc9notty", 0);
	if(fd < 0) return;
	char b[32]; long n = n9_pread((int)fd, b, sizeof b - 1, 0);
	n9_close((int)fd);
	if(n < 3) return;
	b[n] = 0;
	int mask = b[0] - '0', pid = 0;
	for(int i = 2; b[i] >= '0' && b[i] <= '9'; i++) pid = pid * 10 + (b[i] - '0');
	if(mask >= 0 && mask <= 7 && pid == cc9_proc_pid()) cc9_maytty[0] = (unsigned char)(7 & ~mask);
}
void cc9_tty_set(int fd, int v){
	tty_init();
	if(fd < 0 || fd >= 1024) return;
	if(v) cc9_maytty[fd >> 3] |= (unsigned char)(1 << (fd & 7)); else cc9_maytty[fd >> 3] &= (unsigned char)~(1 << (fd & 7));
}
static int tty_get(int fd){ tty_init(); return fd >= 0 && fd < 1024 && (cc9_maytty[fd >> 3] >> (fd & 7) & 1); }
void cc9_tty_carry_dup(int o, int n){ cc9_tty_set(n, tty_get(o)); }
void cc9_tty_export(void){
	tty_init();
	char b[24]; int k = 0;
	b[k++] = (char)('0' + (7 & ~cc9_maytty[0])); b[k++] = ' ';
	char num[16]; int n = 0; unsigned x = (unsigned)cc9_proc_pid();
	do { num[n++] = (char)('0' + x % 10); x /= 10; } while(x);
	while(n) b[k++] = num[--n];
	long fd = n9_create("/env/cc9notty", 1, 0666);
	if(fd >= 0){ n9_pwrite((int)fd, b, k, -1); n9_close((int)fd); }
}
/* A dup of the console is a terminal too, whatever its number: pyrepl works on
 * os.dup(0) and os.dup(1), and tcgetattr on those said ENOTTY while fd 0-2 were
 * the only candidates. $TERM alone still vouches only for fd 0-2. */
int isatty(int fd){ return fd >= 0 && tty_get(fd) && (fd_is_cons(fd) || (fd <= 2 && getenv("TERM") != 0)); }

/* ioctl: the winsize pair is real (backed by the /env/LINES + /env/COLS files
 * alacritty9 publishes and updates live); everything else is ENOTTY. */
/* Read "COLS LINES" out of the file named by $A9_SIZE_FILE, the live terminal
 * size (see the TIOCGWINSZ comment for why /env cannot serve that role).
 * Leaves *rows/*cols alone unless both parse. */
static void size_file_size(int *rows, int *cols){
	char path[256], buf[32];
	long fd = n9_open("/env/A9_SIZE_FILE", 0);
	if(fd < 0) return;
	long n = n9_pread((int)fd, path, sizeof path - 1, 0);
	n9_close((int)fd);
	if(n <= 0) return;
	while(n > 0 && (path[n-1] == '\n' || path[n-1] == 0)) n--;   /* rc list terminator */
	if(n == 0) return;
	path[n] = 0;
	if((fd = n9_open(path, 0)) < 0) return;
	n = n9_pread((int)fd, buf, sizeof buf - 1, 0);
	n9_close((int)fd);
	if(n <= 0) return;
	buf[n] = 0;
	char *s = buf;
	int c = 0; while(*s >= '0' && *s <= '9') c = c*10 + (*s++ - '0');
	while(*s == ' ' || *s == '\t') s++;
	int r = 0; while(*s >= '0' && *s <= '9') r = r*10 + (*s++ - '0');
	if(r > 0 && c > 0){ *rows = r; *cols = c; }
}

static int env_num(const char *name){
	char path[64], buf[16];
	char *d = path; const char *p = "/env/";
	while(*p) *d++ = *p++;
	while(*name) *d++ = *name++;
	*d = 0;
	long fd = n9_open(path, 0);
	if(fd < 0) return 0;
	long n = n9_pread((int)fd, buf, sizeof buf - 1, 0);
	n9_close((int)fd);
	if(n <= 0) return 0;
	buf[n] = 0;
	int v = 0; for(char *s = buf; *s >= '0' && *s <= '9'; s++) v = v*10 + (*s - '0');
	return v;
}
/* GPU driver hook. iris (and any DRM client) issues ioctls with type byte 'd'
 * (0x64). If a gpu9 handler is linked in, route those to it — that IS the
 * "kernel driver", in-process. Weak, so ordinary cc9 programs are unaffected. */
extern int gpu9_ioctl(int fd, unsigned long req, void *arg) __attribute__((weak));

/* BSD flock(2), <sys/file.h>: Plan 9 has no advisory file locks.
 *
 * This used to return 0 unconditionally, so every caller was told it holds the
 * lock: two processes "hold" the same LOCK_EX at once and both walk into the
 * critical section. Same bug class as the fsync lie below — no symptom until it
 * has already interleaved two writers over one file.
 *
 * DMEXCL is not the way out (the same reasoning that keeps fcntl's record locks
 * off it): it is a PERSISTENT mode bit wstat'd onto the user's own file, so a
 * crash leaves the file permanently exclusive-use, and the kernel enforces it
 * per open(2) — a second open inside our own process gets refused, which would
 * break working single-process code. Wrong lifetime, wrong granularity.
 *
 * ENOLCK: a documented flock(2) error, and literally true here — we cannot
 * record a lock. It is also what fcntl's F_SETLK answers, so the two agree.
 * Not EWOULDBLOCK — that asserts a conflicting holder exists (a fresh lie) and
 * is only legal under LOCK_NB. Not EOPNOTSUPP — not a flock(2) errno at all.
 *
 * Callers checked, not assumed: both vendored SQLite copies compile with
 * SQLITE_ENABLE_LOCKING_STYLE 0, so SQLite never calls flock (it locks via
 * fcntl); were it ever enabled, sqliteErrorFromPosixError maps ENOLCK ->
 * SQLITE_BUSY ("database is locked") — loud and retryable, never corrupting.
 * nvim's only use is flock(dirfd(tempdir), LOCK_SH) with the result ignored.
 * Python's fcntl.flock raises OSError, which is exactly the point. libuv does
 * not use flock. */
/* ---- advisory file locks: flock() and fcntl() record locks ----
 * (These used to fail with ENOLCK, as the comments above say: there was no
 * honest way to take a lock.) Plan 9 has one locking primitive that every
 * process on the machine sees and that the kernel undoes when its holder dies:
 * the exclusive-use file (DMEXCL), which only one process can have open. The
 * locks are records in such a file, /tmp/.cc9locks. To look at or change them
 * a process opens the file, which it alone can then do, reads the records,
 * writes them back and closes it. So every program built on this runtime sees
 * the same locks, whether or not the programs are related.
 *
 * A record names the file (qid path, device), the owner and the kind:
 *  - an fcntl lock belongs to a process (its pid) and covers a byte range; it
 *    goes when that process unlocks, closes ANY descriptor of the file, or dies;
 *  - a flock lock belongs to an open file (a token kept per descriptor and
 *    copied by fork and dup) and covers the whole file.
 * The two kinds do not see each other, as on Linux. A record whose owner no
 * longer exists (/proc/<pid> is gone) is dropped by whoever next finds it in
 * the way. Waiting (F_SETLKW, flock without LOCK_NB) is a retry every 10 ms,
 * given up with EINTR when a signal handler has run; deadlock is not detected.
 * Limits: LK_MAX records machine-wide; locks are advisory, as in POSIX. */
#define LK_MAX 1024
#define LK_FILE "/tmp/.cc9locks"
struct lkrec { unsigned long long qid, token; long long start, end; unsigned dev; int pid; int kind; int pad; };
enum { LK_FREE = 0, LK_FSH, LK_FEX, LK_PRD, LK_PWR };
static struct lkrec lk_tab[LK_MAX];
static int lk_n, lk_fd = -1, lk_mutex = 1;
static int lk_mine;                              /* this process may hold locks: close() must look */
#define LK_FDS 1024
static unsigned long long lk_token[LK_FDS];      /* flock owner of each fd, 0 = none */
extern long n9_sleep(long);
extern int getpid(void);
extern volatile unsigned cc9_sig_gen;
/* take the table: 0, or -1 with errno */
static int lk_open(void){
	n9_semacquire(&lk_mutex, 1);                  /* one thread of this process at a time */
	for(int tries = 0; tries < 5000; tries++){
		long fd = n9_open(LK_FILE, 2 /*ORDWR*/);
		if(fd < 0){
			char e[128]; e[0] = 0; n9_errstr(e, sizeof e - 1);
			if(cc9_contains(e, "does not exist")){
				fd = n9_create(LK_FILE, 2, 0x20000000UL /*DMEXCL*/ | 0666);
				if(fd >= 0) cc9_fix_mode((int)fd, 0666, 0x20000000UL);   /* everyone must be able to open it */
			}
		}
		if(fd >= 0){
			lk_fd = (int)fd;
			long n = n9_pread(lk_fd, lk_tab, sizeof lk_tab, 0);
			lk_n = n > 0 ? (int)(n / (long)sizeof(struct lkrec)) : 0;
			return 0;
		}
		n9_sleep(tries < 50 ? 1 : 5);            /* in use by another process */
	}
	n9_semrelease(&lk_mutex, 1);
	errno = ENOLCK;
	return -1;
}
static void lk_close(int dirty){
	if(dirty){
		while(lk_n > 0 && lk_tab[lk_n-1].kind == LK_FREE) lk_n--;
		n9_pwrite(lk_fd, lk_tab, (long)lk_n * (long)sizeof(struct lkrec), 0);
		unsigned char b[128]; int n = build_wstat(b, 0, 0xFFFFFFFF, (unsigned long long)lk_n * sizeof(struct lkrec), 0xFFFFFFFF);
		n9_fwstat(lk_fd, b, n);
	}
	n9_close(lk_fd); lk_fd = -1;
	n9_semrelease(&lk_mutex, 1);
}
static int lk_alive(int pid){
	char p[40]; int k = 0; char num[16]; int n = 0; unsigned v = (unsigned)pid;
	for(const char *q = "/proc/"; *q; q++) p[k++] = *q;
	do { num[n++] = (char)('0' + v % 10); v /= 10; } while(v);
	while(n) p[k++] = num[--n];
	for(const char *q = "/status"; *q; q++) p[k++] = *q;
	p[k] = 0;
	unsigned char st[256];
	return n9_stat(p, st, sizeof st) >= 0;
}
static int lk_ident(int fd, unsigned long long *qid, unsigned *dev){
	unsigned char st[256];
	if(n9_fstat(fd, st, sizeof st) < 41){ errno = EBADF; return -1; }
	*qid = le(st+13, 8); *dev = (unsigned)(le(st+2, 2) << 16) ^ (unsigned)le(st+4, 4);
	return 0;
}
static struct lkrec *lk_new(void){
	for(int i = 0; i < lk_n; i++) if(lk_tab[i].kind == LK_FREE) return &lk_tab[i];
	if(lk_n < LK_MAX){ memset(&lk_tab[lk_n], 0, sizeof lk_tab[0]); return &lk_tab[lk_n++]; }
	return 0;
}
/* the record that stops this request, or 0; dead owners' records are freed on the way */
static struct lkrec *lk_conflict(unsigned long long qid, unsigned dev, int want, long long s, long long e, unsigned long long token, int *dirty){
	int me = getpid();
	for(int i = 0; i < lk_n; i++){
		struct lkrec *r = &lk_tab[i];
		if(r->kind == LK_FREE || r->qid != qid || r->dev != dev) continue;
		int hit;
		if(want == LK_FSH || want == LK_FEX)
			hit = (r->kind == LK_FSH || r->kind == LK_FEX) && r->token != token && (want == LK_FEX || r->kind == LK_FEX);
		else
			hit = (r->kind == LK_PRD || r->kind == LK_PWR) && r->pid != me && r->start < e && s < r->end && (want == LK_PWR || r->kind == LK_PWR);
		if(!hit) continue;
		if(r->pid != me && !lk_alive(r->pid)){ r->kind = LK_FREE; *dirty = 1; continue; }
		return r;
	}
	return 0;
}
static unsigned long long lk_newtoken(void){
	unsigned long long t = 0;
	long fd = n9_open("/dev/random", 0);
	if(fd >= 0){ n9_pread((int)fd, &t, sizeof t, -1); n9_close((int)fd); }
	return t ? t : ((unsigned long long)getpid() << 32) | 1;
}
void cc9_lock_carry_dup(int o, int n){ if(o >= 0 && o < LK_FDS && n >= 0 && n < LK_FDS) lk_token[n] = lk_token[o]; }
int flock(int fd, int op){
	unsigned long long qid; unsigned dev;
	if(lk_ident(fd, &qid, &dev) < 0) return -1;
	if(fd >= LK_FDS){ errno = ENOLCK; return -1; }
	int want = (op & LOCK_EX) ? LK_FEX : (op & LOCK_SH) ? LK_FSH : 0;
	if(!want && !(op & LOCK_UN)){ errno = EINVAL; return -1; }
	unsigned gen = cc9_sig_gen;
	for(;;){
		if(lk_open() < 0) return -1;
		int dirty = 0, me = getpid();
		unsigned long long tok = lk_token[fd];
		if(op & LOCK_UN){
			for(int i = 0; i < lk_n; i++){
				struct lkrec *r = &lk_tab[i];
				if((r->kind == LK_FSH || r->kind == LK_FEX) && r->qid == qid && r->dev == dev && (tok ? r->token == tok : r->pid == me)){ r->kind = LK_FREE; dirty = 1; }
			}
			lk_close(dirty);
			return 0;
		}
		if(!tok) tok = lk_token[fd] = lk_newtoken();
		if(!lk_conflict(qid, dev, want, 0, 0, tok, &dirty)){
			struct lkrec *r = 0;
			for(int i = 0; i < lk_n; i++)             /* already ours: change its kind */
				if((lk_tab[i].kind == LK_FSH || lk_tab[i].kind == LK_FEX) && lk_tab[i].qid == qid && lk_tab[i].dev == dev && lk_tab[i].token == tok){ r = &lk_tab[i]; break; }
			if(!r) r = lk_new();
			if(!r){ lk_close(dirty); errno = ENOLCK; return -1; }
			r->qid = qid; r->dev = dev; r->token = tok; r->pid = me; r->kind = want; r->start = 0; r->end = 0;
			lk_mine = 1;
			lk_close(1);
			return 0;
		}
		lk_close(dirty);
		if(op & LOCK_NB){ errno = EWOULDBLOCK; return -1; }
		n9_sleep(10);
		if(cc9_sig_gen != gen){ errno = EINTR; return -1; }
	}
}
/* fcntl(F_GETLK/F_SETLK/F_SETLKW); called from poll.c's fcntl */
int cc9_posix_lock(int fd, int cmd, struct flock *fl){
	unsigned long long qid; unsigned dev;
	if(!fl){ errno = EFAULT; return -1; }
	if(lk_ident(fd, &qid, &dev) < 0) return -1;
	long long s = fl->l_start, e;
	if(fl->l_whence == 1){ long long cur = 0; n9_seek(&cur, fd, 0, 1); s += cur; }
	else if(fl->l_whence == 2){ unsigned char st[256]; if(n9_fstat(fd, st, sizeof st) >= 41) s += (long long)le(st+33, 8); }
	else if(fl->l_whence != 0){ errno = EINVAL; return -1; }
	if(fl->l_len > 0) e = s + fl->l_len;
	else if(fl->l_len < 0){ e = s; s += fl->l_len; }
	else e = 0x7fffffffffffffffLL;                /* to the end of the file, however it grows */
	if(s < 0){ errno = EINVAL; return -1; }
	int want = fl->l_type == F_WRLCK ? LK_PWR : fl->l_type == F_RDLCK ? LK_PRD : 0;
	if(!want && fl->l_type != F_UNLCK){ errno = EINVAL; return -1; }
	unsigned gen = cc9_sig_gen;
	for(;;){
		if(lk_open() < 0) return -1;
		int dirty = 0, me = getpid();
		if(cmd == F_GETLK){
			struct lkrec *c = want ? lk_conflict(qid, dev, want, s, e, 0, &dirty) : 0;
			if(c){
				fl->l_type = c->kind == LK_PWR ? F_WRLCK : F_RDLCK; fl->l_whence = 0;
				fl->l_start = (long)c->start; fl->l_len = c->end == 0x7fffffffffffffffLL ? 0 : (long)(c->end - c->start); fl->l_pid = c->pid;
			} else fl->l_type = F_UNLCK;
			lk_close(dirty);
			return 0;
		}
		if(!want || !lk_conflict(qid, dev, want, s, e, 0, &dirty)){
			/* take our own records out of [s, e): drop, trim or split them */
			int full = 0;
			for(int i = 0; i < lk_n && !full; i++){
				struct lkrec *r = &lk_tab[i];
				if((r->kind != LK_PRD && r->kind != LK_PWR) || r->qid != qid || r->dev != dev || r->pid != me) continue;
				if(r->end <= s || e <= r->start) continue;
				dirty = 1;
				if(r->start < s && r->end > e){           /* the middle goes: two pieces */
					struct lkrec *t = lk_new();
					if(!t){ full = 1; break; }
					r = &lk_tab[i];
					*t = *r; t->start = e; r->end = s;
				} else if(r->start < s) r->end = s;
				else if(r->end > e) r->start = e;
				else r->kind = LK_FREE;
			}
			struct lkrec *r = want && !full ? lk_new() : 0;
			if(full || (want && !r)){ lk_close(dirty); errno = ENOLCK; return -1; }
			if(want){
				r->qid = qid; r->dev = dev; r->token = 0; r->pid = me; r->kind = want; r->start = s; r->end = e;
				lk_mine = 1; dirty = 1;
			}
			lk_close(dirty);
			return 0;
		}
		lk_close(dirty);
		if(cmd == F_SETLK){ errno = EAGAIN; return -1; }
		n9_sleep(10);
		if(cc9_sig_gen != gen){ errno = EINTR; return -1; }
	}
}
/* close(fd) is about to happen: this process's fcntl locks on the file go, and
 * the flock lock of this open file if this process took it */
static void lk_onclose(int fd){
	unsigned long long tok = (fd >= 0 && fd < LK_FDS) ? lk_token[fd] : 0;
	if(fd >= 0 && fd < LK_FDS) lk_token[fd] = 0;
	if(!lk_mine) return;
	unsigned long long qid; unsigned dev;
	int en = errno;
	if(lk_ident(fd, &qid, &dev) < 0 || lk_open() < 0){ errno = en; return; }
	int dirty = 0, left = 0, me = getpid();
	for(int i = 0; i < lk_n; i++){
		struct lkrec *r = &lk_tab[i];
		if(r->kind == LK_FREE || r->pid != me) continue;
		if(r->qid == qid && r->dev == dev && (r->kind == LK_PRD || r->kind == LK_PWR || (tok && r->token == tok))){ r->kind = LK_FREE; dirty = 1; }
		else left++;
	}
	if(!left) lk_mine = 0;
	lk_close(dirty);
	errno = en;
}

int ioctl(int fd, unsigned long req, ...){
	__builtin_va_list ap; __builtin_va_start(ap, req);
	void *arg = __builtin_va_arg(ap, void *);
	__builtin_va_end(ap);
	if(gpu9_ioctl != 0 && ((req >> 8) & 0xff) == 0x64 /* DRM_IOCTL_BASE 'd' */)
		return gpu9_ioctl(fd, req, arg);
	(void)fd;
	if(req == 0x5421 /*FIONBIO*/){
		extern int fcntl(int, int, ...);
		int on = arg ? *(int *)arg : 0;
		return fcntl(fd, 4 /*F_SETFL*/, on ? 0x1000 /*O_NONBLOCK*/ : 0);
	}
	if(req == 0x541B /*FIONREAD*/){
		/* honest only for poll-owned fds (reader ring holds the buffered
		 * bytes); anything else falls through to ENOTTY rather than lie. */
		extern long cc9_poll_pending(int);
		long n = cc9_poll_pending(fd);
		if(n >= 0 && arg){ *(int *)arg = (int)n; return 0; }
	}
	if(req == 0x5413 /*TIOCGWINSZ*/){
		/* only a terminal has a size (this answered 80x24 for any fd, a file or
		 * a pipe included, so "is it a terminal, and how wide" could not fail) */
		if(!isatty(fd)){ errno = ENOTTY; return -1; }
		struct { unsigned short r, c, xp, yp; } *ws = arg;
		int rows = 0, cols = 0;
		/* $A9_SIZE_FILE first: /env is NOT live for a child here. fork is
		 * rfork(RFPROC|RFFDG|RFENVG), so the child holds a COPY of the
		 * environment group from exec and never sees the terminal's later
		 * writes — /env/COLS stays frozen at the size the window had when
		 * the program started. A terminal that publishes the size file
		 * rewrites it on every resize, and the path in the environment
		 * never changes, so the copy is enough to find it. Measured under
		 * alacritty9: after 1024x768 -> 620x660, /env/COLS still read 113
		 * while the file read "68 38", and a TUI laying out 113 columns
		 * wide in a 68-column window has its lines clipped and its
		 * cursor-up redraw land on the wrong rows. */
		size_file_size(&rows, &cols);
		if(rows <= 0 || cols <= 0){ rows = env_num("LINES"); cols = env_num("COLS"); }
		ws->r = rows ? (unsigned short)rows : 24;
		ws->c = cols ? (unsigned short)cols : 80;
		ws->xp = ws->yp = 0;
		return 0;
	}
	if(req == 0x5414 /*TIOCSWINSZ*/) return 0;
	errno = ENOTTY;
	return -1;
}
/* fsync — the 9P *null wstat*, which is this protocol's fsync.
 *
 * Plan 9 has no fsync(2): it is not in the syscall table (libc/9syscall/sys.h).
 * The commit primitive lives in the protocol instead. stat(5): "if ALL the
 * elements of the directory entry in a Twstat message are ``don't touch''
 * values, the server may interpret it as a request to guarantee that the
 * contents of the associated file are committed to stable storage before the
 * Rwstat message is returned." That is fsync's contract, so send it. A
 * build_wstat() with every field defaulted is bit-for-bit libc's nulldir()
 * (memset ~0, strings "") — the same shape cc9_set_mtime already builds.
 *
 * Checked against the servers rather than assumed:
 *  - gefs (what this box runs) — fswstat() carries a `nulldir` flag through
 *    every field it inspects; if it survives it queues AOsync -> sync(), which
 *    drives arena headers, superblocks and footers through wrbarrier() and only
 *    then answers Rwstat. A sync failure answers Rerror(Eio). Genuinely
 *    durable, and genuinely reports failure. No permission is required (the
 *    nulldir path returns before the permission checks).
 *  - cwfs — 9p2.c computes the identical flag (spelled `tsync`), then does
 *    nothing with it and replies ok. So on cwfs this is a no-op reported as
 *    success. That is the SERVER's answer, not a lie we invented: 9P gives a
 *    client no way to distinguish "synced" from "ignored", and nothing else
 *    gets closer. This is the honest ceiling of the platform.
 *  - ramfs / lib9p servers — every guard is per-field, so a nulldir falls
 *    through to a plain ok. Correct: RAM has no stable storage to commit to.
 *
 * The failure is reported, never swallowed. fsync on something that is not a
 * file-server file (a pipe, a #-device) fails here — which is also what POSIX
 * wants; fsync on a pipe is EINVAL on Linux too.
 *
 * Why not "return -1 so SQLite knowingly picks a non-durable journal mode":
 * it does not do that — os_unix.c unixSync() turns any full_fsync() failure
 * into SQLITE_IOERR_FSYNC and pager.c fails the transaction. Journal mode and
 * PRAGMA synchronous are chosen by the application, never inferred from a
 * failing fsync (with synchronous=OFF, sqlite3OsSync() is simply never called).
 * Failing unconditionally would therefore break every commit on every
 * filesystem — including gefs, where the sync is real. */
int fsync(int fd){
	unsigned char b[128];
	int n = build_wstat(b, 0, 0xFFFFFFFF, ~0ULL, 0xFFFFFFFF);   /* nulldir == "commit to stable storage" */
	if(n9_fwstat(fd, b, n) < 0){ errno = cc9_errno_from_errstr_or(EIO); return -1; }
	return 0;
}
/* Plan 9 has no data/metadata split to exploit: the null wstat commits the
 * file, whole. Same call, same guarantee. */
int fdatasync(int fd){ return fsync(fd); }
int ftruncate(int fd, long len){
	unsigned char st[256];
	if(n9_fstat(fd, st, sizeof st) < 41){ errno = EBADF; return -1; }
	if(len < 0){ errno = EINVAL; return -1; }
	unsigned char b[128]; int n=build_wstat(b,0,0xFFFFFFFF,(unsigned long long)len,0xFFFFFFFF);
	if(n9_fwstat(fd,b,n)<0){ errno = cc9_errno_from_errstr_or(EINVAL); return -1; }
	return 0;
}
int truncate(const char *p, long len){ unsigned char b[128]; int n=build_wstat(b,0,0xFFFFFFFF,(unsigned long long)len,0xFFFFFFFF); return n9_wstat(p,b,n)<0?-1:0; }
extern long n9_dup(int, int);
int dup(int fd){ extern void cc9_poll_carry_dup(int,int); int r=(int)n9_dup(fd,-1); if(r<0){ errno=cc9_errno_from_errstr_or(EBADF); if(errno==ENOENT) errno=EBADF; return -1; } { extern unsigned long cc9_nofile_soft; if((unsigned long)r >= cc9_nofile_soft){ n9_close(r); errno=EMFILE; return -1; } } if(append_get(fd)) append_set(r,1); cc9_poll_carry_dup(fd,r); { extern void cc9_net_carry_dup(int,int) __attribute__((weak)); if(cc9_net_carry_dup) cc9_net_carry_dup(fd,r); } { extern void cc9_lock_carry_dup(int,int); cc9_lock_carry_dup(fd,r); } return r; }  /* O_APPEND + O_NONBLOCK are shared by the file description -> carry to the dup */

/* rename: Plan 9 wstat changes only the final name component, so this works for
 * same-directory renames; cross-directory -> EXDEV (libc++ falls back to copy). */
static int same_dir(const char *a, const char *b){
	const char *la=a, *lb=b;
	for(const char *p=a;*p;p++) if(*p=='/') la=p;
	for(const char *p=b;*p;p++) if(*p=='/') lb=p;
	long na=la-a, nb=lb-b; if(na!=nb) return 0;
	for(long i=0;i<na;i++) if(a[i]!=b[i]) return 0; return 1;
}
extern void *memcpy(void *, const void *, size_t);
extern int memcmp(const void *, const void *, size_t);
extern char *strcpy(char *, const char *);
extern long n9_semacquire(int *, int);
extern long n9_semrelease(int *, int);
/* A move between directories: wstat cannot do it, so the file is copied and the
 * original removed (a directory is made anew and its entries moved one by one).
 * Not atomic, and a file open elsewhere keeps the old copy. */
static int move_across(const char *old, const char *neu, int depth){
	struct stat st;
	if(stat(old, &st) < 0) return -1;
	if(st.st_mode & S_IFDIR){
		if(depth > 64){ errno = ELOOP; return -1; }
		unsigned ol = (unsigned)strlen(old), nl = (unsigned)strlen(neu);
		if(nl > ol && neu[ol] == '/' && !memcmp(old, neu, ol)){ errno = EINVAL; return -1; }   /* into itself */
		struct stat ns;
		if(stat(neu, &ns) == 0){
			if(!(ns.st_mode & S_IFDIR)){ errno = ENOTDIR; return -1; }
			if(n9_remove(neu) < 0){ errno = cc9_errno_from_errstr_or(ENOTEMPTY); return -1; }
		}
		long fd = n9_create(neu, 0, DMDIR | (st.st_mode & 0777));
		if(fd < 0){ errno = cc9_errno_from_errstr(); return -1; }
		n9_close((int)fd);
		DIR *d = opendir(old); if(!d) return -1;
		struct dirent *e; int rc = 0;
		char a[1024], b[1024];
		while(rc == 0 && (e = readdir(d))){
			const char *nm = e->d_name;
			if(nm[0]=='.' && (nm[1]==0 || (nm[1]=='.' && nm[2]==0))) continue;
			if(ol + strlen(nm) + 2 > sizeof a || nl + strlen(nm) + 2 > sizeof b){ errno = ENAMETOOLONG; rc = -1; break; }
			memcpy(a, old, ol); a[ol] = '/'; strcpy(a + ol + 1, nm);
			memcpy(b, neu, nl); b[nl] = '/'; strcpy(b + nl + 1, nm);
			rc = move_across(a, b, depth + 1);
		}
		closedir(d);
		if(rc < 0) return -1;
		if(n9_remove(old) < 0){ errno = cc9_errno_from_errstr(); return -1; }
		return 0;
	}
	struct stat ns;
	if(stat(neu, &ns) == 0 && (ns.st_mode & S_IFDIR)){ errno = EISDIR; return -1; }
	long in = n9_open(old, 0);
	if(in < 0){ errno = cc9_errno_from_errstr(); return -1; }
	long out = n9_create(neu, 1 /*OWRITE*/, st.st_mode & 0777);
	if(out < 0){ errno = cc9_errno_from_errstr_or(EACCES); n9_close((int)in); return -1; }
	static char buf[65536]; static int buf_lock = 1;
	n9_semacquire(&buf_lock, 1);
	long r; int rc = 0;
	while((r = n9_pread((int)in, buf, sizeof buf, -1)) > 0)
		if(n9_pwrite((int)out, buf, r, -1) != r){ rc = -1; break; }
	if(r < 0) rc = -1;
	if(rc < 0) errno = cc9_errno_from_errstr_or(EIO);
	n9_semrelease(&buf_lock, 1);
	n9_close((int)in);
	if(rc == 0){
		cc9_fix_mode((int)out, st.st_mode & 0777, 0);
		unsigned char w[128]; int n = build_wstat(w, 0, 0xFFFFFFFF, ~0ULL, (unsigned long)st.st_mtim.tv_sec);
		n9_fwstat((int)out, w, n);
	}
	n9_close((int)out);
	if(rc < 0){ n9_remove(neu); return -1; }
	if(n9_remove(old) < 0){ errno = cc9_errno_from_errstr(); return -1; }
	return 0;
}
int rename(const char *old, const char *neu){
	struct stat os, st;
	if(stat(old, &os) < 0){ errno = ENOENT; return -1; }
	if(!same_dir(old,neu)) return move_across(old, neu, 0);
	const char *nb=neu; for(const char *p=neu;*p;p++) if(*p=='/') nb=p+1;
	const char *ob=old; for(const char *p=old;*p;p++) if(*p=='/') ob=p+1;
	if(streq(ob, nb)) return 0;                       /* onto itself */
	unsigned char b[256]; int n=build_wstat(b,nb,0xFFFFFFFF,~0ULL,0xFFFFFFFF);
	if(n9_wstat(old,b,n)>=0) return 0;
	/* POSIX rename replaces an existing target; Plan 9 wstat-rename refuses if it
	 * exists, so remove it and retry (not atomic, but matches POSIX visibility). */
	if(stat(neu,&st)==0){
		int od = (os.st_mode & S_IFDIR) != 0, nd = (st.st_mode & S_IFDIR) != 0;
		if(od && !nd){ errno = ENOTDIR; return -1; }
		if(!od && nd){ errno = EISDIR; return -1; }
		if(n9_remove(neu) < 0){ errno = cc9_errno_from_errstr_or(nd ? ENOTEMPTY : EACCES); return -1; }
		if(n9_wstat(old,b,n)>=0) return 0;
	}
	errno=cc9_errno_from_errstr_or(EACCES); return -1;
}
int renameat(int d1,const char*a,int d2,const char*b){ char x[1024], y[1024]; return rename(at_path(d1,a,x,sizeof x), at_path(d2,b,y,sizeof y)); }
int link(const char *a, const char *b){ (void)a;(void)b; errno=ENOSYS; return -1; }
int linkat(int d1,const char*a,int d2,const char*b,int f){ (void)d1;(void)a;(void)d2;(void)b;(void)f; errno=ENOSYS; return -1; }
int symlink(const char *a, const char *b){ (void)a;(void)b; errno=ENOSYS; return -1; }
int mkfifo(const char *a, mode_t m){ (void)a;(void)m; errno=ENOSYS; return -1; }  /* 9front has no POSIX named pipes */
int symlinkat(const char*a,int d,const char*b){ (void)a;(void)d;(void)b; errno=ENOSYS; return -1; }
/* There are no symbolic links, so nothing is one: EINVAL for a file that is
 * there, ENOENT for one that is not (it used to be EINVAL for both, and a
 * caller resolving a path that does not exist yet took that for an error). */
long readlink(const char *p, char *b, size_t n){
	(void)b;(void)n;
	unsigned char st[256];
	errno = n9_stat(p, st, sizeof st) < 0 ? ENOENT : EINVAL;
	return -1;
}
long readlinkat(int d,const char*p,char*b,size_t n){ char pb[1024]; return readlink(at_path(d,p,pb,sizeof pb), b, n); }
/* Identity canonicalization (Plan 9 paths are already clean; no symlinks to
 * resolve). POSIX: out==NULL means "malloc the result" — LibFileSystem's
 * real_path() uses exactly that form, so it must be honored, not return 0. */
char *getcwd(char *buf, size_t n);   /* defined below; realpath relativizes with it */
char *realpath(const char *p, char *out){
	/* Absolute + lexically cleaned (. .. //) so a canonicalize-then-check-prefix
	 * sandbox can't be fooled by "root/../etc"; Plan 9 has no symlinks, so lexical ==
	 * canonical. POSIX also requires the result to EXIST -> ENOENT otherwise (the old
	 * identity copy returned nonexistent paths, and left ../. unresolved). */
	if(!p || !p[0]){ errno = ENOENT; return 0; }      /* POSIX: "" is not a valid path */
	char abs[1024]; size_t n = 0;
	if(p[0] != '/'){                                  /* relativize against cwd */
		if(!getcwd(abs, sizeof abs)) return 0;
		n = strlen(abs);
		if(n > 0 && abs[n-1] != '/'){ if(n >= sizeof abs - 1){ errno = 36 /*ENAMETOOLONG*/; return 0; } abs[n++] = '/'; }
	}
	for(size_t i=0; p[i]; i++){                        /* don't silently truncate: a
		truncated path canonicalizes to a DIFFERENT existing path (sandbox bypass) */
		if(n >= sizeof abs - 1){ errno = 36 /*ENAMETOOLONG*/; return 0; }
		abs[n++] = p[i];
	}
	abs[n] = 0;
	char clean[1024]; size_t o = 0;                   /* build cleaned components */
	for(size_t i=0; abs[i]; ){
		while(abs[i]=='/') i++;                        /* collapse slashes */
		if(!abs[i]) break;
		size_t s=i; while(abs[i] && abs[i]!='/') i++;  /* component [s,i) */
		size_t clen = i - s;
		if(clen==1 && abs[s]=='.') continue;           /* "." -> drop */
		if(clen==2 && abs[s]=='.' && abs[s+1]=='.'){   /* ".." -> pop last */
			while(o>0 && clean[o-1] != '/') o--;
			if(o>0) o--;
			continue;
		}
		if(o + 1 + clen >= sizeof clean){ errno = 36 /*ENAMETOOLONG*/; return 0; }
		clean[o++]='/';
		for(size_t k=0;k<clen;k++) clean[o++]=abs[s+k];
	}
	if(o==0) clean[o++]='/';                           /* root */
	clean[o]=0;
	struct stat st;
	if(stat(clean,&st) != 0) return 0;                 /* keep stat's errno (ENOENT/ENOTDIR/EACCES), don't force ENOENT */
	if(!out){ out = malloc(o+1); if(!out) return 0; }
	for(size_t k=0;k<=o;k++) out[k]=clean[k];
	return out;
}
char *getcwd(char *buf, size_t n){
	/* POSIX.1-2008 / GNU: buf==NULL means "malloc the result for the caller"
	 * (n==0 => pick a size). Ladybird's Core::System::getcwd uses getcwd(0,0). */
	char *out = buf; size_t cap = n;
	if(!out){ if(cap==0) cap = 8192; out = malloc(cap); if(!out){ errno = ENOMEM; return 0; } }
	long fd=n9_open(".",0); if(fd<0){ if(!buf) free(out); return 0; }
	long r=n9_fd2path((int)fd,out,(int)cap);
	n9_close((int)fd);
	if(r<0){ if(!buf) free(out); return 0; }
	return out;
}

/* ---- directories ---- */
struct __cc9_dir { int fd; unsigned char buf[8192]; int len; int pos; struct dirent de; };
/* readdir parses raw bytes from a pread, so it MUST be a real directory; a
 * regular file's contents would be misparsed as Dir entries (and walk OOB). */
static int is_dir_fd(int fd){
	unsigned char sb[512];
	if(n9_fstat(fd, sb, sizeof sb) < 0) return 0;
	return ((unsigned long)le(sb+21,4) & DMDIR) != 0;
}
DIR *opendir(const char *path){
	long fd=n9_open(path, 0); if(fd<0){ errno=cc9_errno_from_errstr_or(ENOENT); return 0; }   /* (a directory without read permission is EACCES, not "no such file") */
	if(!is_dir_fd((int)fd)){ n9_close((int)fd); errno=ENOTDIR; return 0; }
	struct __cc9_dir *d = malloc(sizeof *d); if(!d){ n9_close((int)fd); return 0; }
	d->fd=(int)fd; d->len=0; d->pos=0; return d;
}
DIR *fdopendir(int fd){
	if(!is_dir_fd(fd)){ errno=ENOTDIR; return 0; }
	struct __cc9_dir *d=malloc(sizeof *d); if(!d)return 0; d->fd=fd; d->len=0; d->pos=0; return d;
}
struct dirent *readdir(DIR *d){
	if(d->pos >= d->len){
		long n=n9_pread(d->fd, d->buf, (long)sizeof d->buf, -1);
		if(n<=0) return 0;
		d->len=(int)n; d->pos=0;
	}
	/* bounds-check every field against the read length so a short/garbage read
	 * can't drive an out-of-bounds parse (size[2]@0, mode[4]@21, namelen[2]@41,
	 * name@43). A Dir entry must fit entirely within d->len. */
	if(d->pos + 43 > d->len){ d->pos = d->len; return 0; }
	unsigned char *p = d->buf + d->pos;
	int sz = (int)le(p,2) + 2;                 /* size[2] + body */
	if(sz < 43 || d->pos + sz > d->len){ d->pos = d->len; return 0; }
	int namelen = (int)le(p+41,2);
	if(43 + namelen > sz){ d->pos = d->len; return 0; }   /* name overruns the entry */
	unsigned long mode = (unsigned long)le(p+21,4);
	int i; for(i=0;i<namelen && i<255;i++) d->de.d_name[i]=(char)p[43+i];
	d->de.d_name[i]=0;
	d->de.d_ino = le(p+13,8);
	d->de.d_type = (mode & DMDIR) ? DT_DIR : DT_REG;
	d->pos += sz;
	return &d->de;
}
int closedir(DIR *d){ int fd=d->fd; free(d); return n9_close(fd)<0?-1:0; }
int dirfd(DIR *d){ return d->fd; }
void rewinddir(DIR *d){ long long r; n9_seek(&r,d->fd,0,0); d->len=0; d->pos=0; }

/* file-time setting via wstat. Plan 9 can only set mtime (atime is kernel-owned),
 * so t[0] (atime) is accepted and ignored; t==0 (POSIX "set to now") is a no-op —
 * every real caller passes explicit times. */
#include <time.h>
#include <sys/time.h>
struct statvfs;
#define CC9_UTIME_OMIT ((long)((1L<<30)-2))   /* glibc UTIME_OMIT */
/* A null times argument means "now" — and the call must still fail for a file
 * that is not there. It used to return 0 without looking, so pathlib's touch()
 * (utime first, create on ENOENT) never created anything. */
static unsigned long cc9_now(void){ extern long time(long *); return (unsigned long)time(0); }
int utimes(const char *p, const struct timeval *t){
	if(!t) return cc9_set_mtime(p, cc9_now());
	return cc9_set_mtime(p, (unsigned long)t[1].tv_sec);
}
/* legacy POSIX spelling (see include/utime.h); Plan 9 wstat only sets mtime */
struct utimbuf { long actime; long modtime; };
int utime(const char *p, const struct utimbuf *t){
	if(!t) return cc9_set_mtime(p, cc9_now());
	return cc9_set_mtime(p, (unsigned long)t->modtime);
}
int utimensat(int d, const char *p, const struct timespec *t, int f){
	(void)f; char b[1024];
	if(t && t[1].tv_nsec == CC9_UTIME_OMIT) return 0;
	if(!t) return cc9_set_mtime(at_path(d,p,b,sizeof b), cc9_now());
	return cc9_set_mtime(at_path(d,p,b,sizeof b), (unsigned long)t[1].tv_sec);
}
int futimens(int fd, const struct timespec *t){
	if(t && t[1].tv_nsec == CC9_UTIME_OMIT) return 0;
	if(!t) return cc9_fset_mtime(fd, cc9_now());
	return cc9_fset_mtime(fd, (unsigned long)t[1].tv_sec);
}
/* statvfs: Plan 9 cannot answer this, so it must not pretend to.
 *
 * This used to report a hardcoded 8 GiB total / 4 GiB free for EVERY path,
 * always, and never fail — so shutil.disk_usage(), every "is there room for
 * this download?" preflight and Servo's cache-eviction heuristic each got a
 * confident fabricated number that tracked nothing. A full disk looked
 * half-empty right up until the write failed.
 *
 * There is no honest source for the numbers:
 *  - No syscall. The whole 9front table (libc/9syscall/sys.h) has no statfs
 *    analogue: stat/fstat return a per-file Dir and nothing else.
 *  - No 9P message. stat(5)'s Rstat carries only per-file fields; free space is
 *    not in the protocol, which is why 9front ships no df(1) at all.
 *  - The file server knows, but will not tell a client. gefs computes it by
 *    summing its in-process arenas (cons.c showdf) and prints it as prose on
 *    the admin console at /srv/gefs.cmd — whole-fs rather than per-path, only
 *    for the fs owner, and reading that pipe would steal console output from
 *    whoever else has it open. Not something a libc call may do.
 *  - fd2path gives a namespace path, not the serving device, so there is not
 *    even a way to work out WHICH server a path lands on to go asking.
 *
 * So: ENOSYS. Callers branch on the failure and use a fallback; they have no
 * fallback for a plausible lie. (The old struct here was also missing f_flags
 * and f_type, so its memset left them uninitialized for anyone using the real
 * <sys/statvfs.h> — moot now that nothing is filled in.) */
int statvfs(const char *p, void *vp){ (void)p; (void)vp; errno = ENOSYS; return -1; }
int fstatvfs(int fd, void *vp){ (void)fd; (void)vp; errno = ENOSYS; return -1; }

/* getenv/setenv via Plan 9 /env/<name> (the per-process environment namespace). */
static void env_path(const char *name, char *path, int n){
	const char *pfx="/env/"; int i=0; while(pfx[i]){ path[i]=pfx[i]; i++; }
	int j=0; while(name[j] && i<n-1){ path[i++]=name[j++]; } path[i]=0;
}
/* POSIX-compat defaults for vars Plan 9 spells differently ($path is a NUL-
 * separated rc list; there is no $SHELL). POSIX code (nvim jobstart/'shell',
 * execvp users) expects these; /bin is the 9front union bin so a single-entry
 * PATH covers everything. A real /env/PATH or /env/SHELL overrides. */
char *getenv(const char *name);
static const char *env_default(const char *name){
	/* HOME and USER are $home and $user on Plan 9; POSIX code looks for the
	 * upper-case names (a home directory for caches and config files). */
	static char homebuf[256], userbuf[64];
	int isHOME = name[0]=='H'&&name[1]=='O'&&name[2]=='M'&&name[3]=='E'&&!name[4];
	int isUSER = name[0]=='U'&&name[1]=='S'&&name[2]=='E'&&name[3]=='R'&&!name[4];
	if(isHOME || isUSER){
		char *b = isHOME ? homebuf : userbuf; int cap = isHOME ? (int)sizeof homebuf : (int)sizeof userbuf;
		const char *v = getenv(isHOME ? "home" : "user");
		if(!v || !v[0]) return 0;
		int i = 0; for(; v[i] && i < cap-1; i++) b[i] = v[i]; b[i] = 0;
		return b;
	}
	if(name[0]=='P'&&name[1]=='A'&&name[2]=='T'&&name[3]=='H'&&!name[4]) return "/bin";
	if(name[0]=='S'&&name[1]=='H'&&name[2]=='E'&&name[3]=='L'&&name[4]=='L'&&!name[5]) return "/bin/rc";
	return 0;
}
char *getenv(const char *name){
	/* Per-thread buffer (__thread → emutls): getenv returns a pointer into this,
	 * and std::env::var copies out of it AFTER the call returns, so a shared static
	 * let a concurrent getenv on another thread overwrite the value mid-copy (torn
	 * read). Per-thread storage removes that race. Buffer is 8K (was 1K) so typical
	 * PATH/RUSTFLAGS/LS_COLORS values no longer silently truncate; larger values
	 * still cap here (getenv's contract is a pointer to fixed internal storage).
	 * TRADEOFF: cc9's emutls never frees per-thread objects at thread exit, so the
	 * first getenv on each thread leaks 8K for that thread's lifetime+ (the same
	 * leak every __thread var has here). Bounded for the common FIXED-pool model
	 * (rayon/tokio: 8K × workers, one-time); a thread-per-request server that calls
	 * getenv is the pathological case. The torn-read + truncation it fixes are real;
	 * this is the accepted cost until emutls learns to free. */
	static __thread char val[8192]; char path[300];
	env_path(name, path, sizeof path);
	long fd=n9_open(path, 0); if(fd<0) return (char*)env_default(name);
	long n=n9_pread((int)fd, val, sizeof val - 1, -1); n9_close((int)fd);
	if(n<=0) return (char*)env_default(name);
	while(n>0 && (val[n-1]=='\n'||val[n-1]==0)) n--;   /* /env values may be NUL/NL-terminated */
	val[n]=0; return val;
}
/* setenv/unsetenv write the /env file so getenv() round-trips (the libc++
 * temp_directory_path test sets TMPDIR then expects it back). create() truncates
 * an existing /env file, giving overwrite semantics. */
/* `environ` follows setenv/putenv/unsetenv (os.reload_environ and anything
 * else that walks the array after a change). Only the runtime's own table is
 * edited: a program that pointed environ at its own array keeps it. */
extern char **environ;
static char *cc9_envtab[512];
static void env_sync(const char *n, const char *v){
	if(environ != cc9_envtab) return;
	int nl = 0; while(n[nl]) nl++;
	int i = 0;
	for(; i < 511 && cc9_envtab[i]; i++){
		const char *kv = cc9_envtab[i]; int j = 0;
		while(j < nl && kv[j] == n[j]) j++;
		if(j == nl && kv[j] == '=') break;
	}
	if(!v){   /* unset: close the gap */
		if(i < 511 && cc9_envtab[i]){ for(; cc9_envtab[i]; i++) cc9_envtab[i] = cc9_envtab[i+1]; }
		return;
	}
	if(i >= 511) return;
	int vl = 0; while(v[vl]) vl++;
	char *kv = (char*)malloc(nl + 1 + vl + 1); if(!kv) return;
	memcpy(kv, n, nl); kv[nl] = '='; memcpy(kv + nl + 1, v, vl); kv[nl + 1 + vl] = 0;
	int fresh = cc9_envtab[i] == 0;
	cc9_envtab[i] = kv;   /* the old string is left alone: a caller may still hold it */
	if(fresh) cc9_envtab[i+1] = 0;
}
static int env_badname(const char *n){ if(!n || !*n) return 1; for(; *n; n++) if(*n == '=') return 1; return 0; }
int setenv(const char *n, const char *v, int overwrite){
	if(env_badname(n)){ errno=EINVAL; return -1; }
	char path[300]; env_path(n, path, sizeof path);
	if(!overwrite){ long e=n9_open(path,0); if(e>=0){ n9_close((int)e); return 0; } }
	long fd=n9_create(path, 1/*OWRITE*/, 0666); if(fd<0){ errno=EACCES; return -1; }
	long len = v ? (long)strlen(v) : 0;
	if(len>0 && n9_pwrite((int)fd, v, len, 0) < len){ n9_close((int)fd); errno=EIO; return -1; }
	n9_close((int)fd); env_sync(n, v ? v : ""); return 0;
}
int unsetenv(const char *n){
	if(env_badname(n)){ errno=EINVAL; return -1; }
	char path[300]; env_path(n, path, sizeof path);
	n9_remove(path);   /* removing an absent var is not an error */
	env_sync(n, 0);
	return 0;
}
/* putenv("K=V"). NB: POSIX says the caller's string BECOMES the environment
 * (so later edits to it show through, and it must not be freed). That is
 * unimplementable here — the environment is /env files, not an in-process
 * environ[] that could alias the string — so we split and setenv (i.e. copy).
 * Every program that isn't deliberately mutating the string afterward can't
 * tell the difference. A missing '=' is EINVAL (POSIX allows treating
 * "NAME" as an unset; the split form is the common reading). */
int putenv(char *s){
	if(!s){ errno=EINVAL; return -1; }
	const char *eq=s; while(*eq && *eq!='=') eq++;
	if(*eq!='='){ errno=EINVAL; return -1; }
	char name[256]; long n=eq-s;
	if(n<=0 || n>=(long)sizeof name){ errno=EINVAL; return -1; }
	for(long i=0;i<n;i++) name[i]=s[i];
	name[n]=0;
	return setenv(name, eq+1, 1);
}

/* POSIX `environ`. Plan 9 keeps the environment as files under /env (no env
 * array on the entry stack), so crt0 calls this once at startup to materialize
 * a NULL-terminated "name=value" array from /env. getenv() still reads /env
 * directly (authoritative); this is only for code that walks `environ`. */
char **environ = 0;
char *secure_getenv(const char *n){ extern char *getenv(const char *); return getenv(n); }  /* no setuid on Plan 9 */
/* C-linkage fd2path for C++ consumers (LibCore current_executable_path) */
long cc9_fd2path_for_exe(int fd, char *buf, unsigned long n){ return n9_fd2path(fd, buf, (int)n); }

/* Demand-paged VA reservation over anonymous segments — LibCore's
 * reserve/decommit/release_address_space arms. segattach length is a 32-bit
 * ulong on Plan 9: callers must stay under 4 GiB per reservation. */
extern void *n9_segattach(unsigned long, const char *, void *, unsigned long);
extern long n9_segdetach(void *);
extern long n9_segfree(void *, unsigned long);
void *cc9_reserve_va_segment(unsigned long len){
	void *p = n9_segattach(0, "memory", 0, len);
	return ((long)p <= 0) ? 0 : p;
}
long cc9_segfree_pages(void *va, unsigned long len){ return n9_segfree(va, len); }
long cc9_segdetach_va(void *va){ return n9_segdetach(va); }
int clearenv(void){ if(environ) environ[0] = 0; return 0; }
void __cc9_build_environ(void){
	/* ponytail: 512-entry cap; /env rarely holds more. Grow if it ever does. */
	char **tab = cc9_envtab;
	DIR *d = opendir("/env"); if(!d){ tab[0]=0; environ=tab; return; }
	int n=0; struct dirent *e;
	int posix_env = 0;   /* started by an execve that gave an environment: it is complete as given */
	while(n < 511 && (e=readdir(d))){
		char name[256]; int i=0; for(; e->d_name[i] && i<255; i++) name[i]=e->d_name[i]; name[i]=0;
		if(name[0]=='.' && (name[1]==0 || (name[1]=='.'&&name[2]==0))) continue;
		/* the runtime's own notes to the next program (execve, umask) */
		if(streq(name, "cc9env")){ posix_env = 1; continue; }
		if(streq(name, "cc9umask") || streq(name, "cc9ppid") || streq(name, "cc9notty")) continue;
		char *v = getenv(name);          /* shared static — consume before next readdir/getenv */
		int vl = 0; while(v && v[vl]) vl++;
		char *kv = (char*)malloc(i + 1 + vl + 1); if(!kv) break;
		int k=0; for(int j=0;j<i;j++) kv[k++]=name[j]; kv[k++]='=';
		for(int j=0;j<vl;j++) kv[k++]=v[j]; kv[k]=0;
		tab[n++]=kv;
	}
	/* surface the POSIX-compat defaults in the array too */
	if(!posix_env){
		static const char *dflt[] = { "PATH", "SHELL", "HOME", "USER", 0 };
		for(int di = 0; dflt[di] && n < 511; di++){
			int seen = 0;
			int dl = 0; while(dflt[di][dl]) dl++;
			for(int t = 0; t < n; t++){
				const char *kv = tab[t]; int j = 0;
				while(j < dl && kv[j] == dflt[di][j]) j++;
				if(j == dl && kv[j] == '='){ seen = 1; break; }
			}
			if(seen) continue;
			const char *v = env_default(dflt[di]);
			if(!v) continue;
			int vl = 0; while(v[vl]) vl++;
			char *kv = (char*)malloc(dl + 1 + vl + 1); if(!kv) break;
			int k = 0;
			for(int j = 0; j < dl; j++) kv[k++] = dflt[di][j];
			kv[k++] = '=';
			for(int j = 0; j < vl; j++) kv[k++] = v[j];
			kv[k] = 0;
			tab[n++] = kv;
		}
	}
	tab[n]=0; closedir(d); environ=tab;
}

/* mkstemp: replace the trailing "XXXXXX" with a unique suffix and create the
 * file O_EXCL (reusing open()). Seed uniqueness from /dev/random (kernel
 * entropy); a static counter keeps successive calls in one process
 * distinct. The libc++ test framework (platform_support.h) needs this. */
int mkstemp(char *tmpl){
	int len = tmpl ? (int)strlen(tmpl) : 0;
	if(len < 6){ errno = EINVAL; return -1; }
	char *x = tmpl + len - 6;
	for(int i=0;i<6;i++) if(x[i] != 'X'){ errno = EINVAL; return -1; }
	static const char cs[] = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
	static unsigned long seq = 0;
	unsigned long seed = 0;
	int rf = n9_open("/dev/random", 0);
	if(rf >= 0){ n9_pread(rf, &seed, sizeof seed, -1); n9_close(rf); }
	for(int attempt=0; attempt<4096; attempt++){
		unsigned long v = seed + (seq++ * 0x9E3779B97F4A7C15UL) + (unsigned)attempt;
		for(int i=0;i<6;i++){ x[i] = cs[v % 62]; v /= 62; }
		int fd = open(tmpl, O_RDWR|O_CREAT|O_EXCL, 0600);
		if(fd >= 0) return fd;
	}
	errno = EEXIST;
	return -1;
}

/* writev/readv (sys/uio.h). Plan 9 has no scatter/gather syscall, so both stage
 * through one buffer and do exactly ONE read/write.
 *
 * That single call is the point, not an optimisation. These started out serving
 * libuv's stream writes, where "writev loops each iov" and "readv fills only
 * iov[0], callers loop" are both defensible — a short read on a stream just means
 * read again. net9.c's sendmsg/recvmsg now route socket I/O through them, and on
 * a SOCK_DGRAM neither holds: one write per iovec turns a single datagram into N
 * packets, and reading into only the first iovec truncates the datagram and drops
 * the remainder, because the unread rest of a packet is discarded rather than
 * queued. One syscall per call keeps a datagram a datagram.
 *
 * Returning short is still legal for a stream, and callers must still loop. */
struct iovec { void *iov_base; size_t iov_len; };
extern void *memcpy(void *, const void *, size_t);

/* Total across the iovec array; reports how many are non-empty and the first such
 * (the single-buffer fast path skips staging entirely). -1 on length overflow. */
static long iov_span(const struct iovec *iov, int n, int *nonempty, int *first){
	unsigned long t = 0;
	*nonempty = 0; *first = -1;
	for(int i = 0; i < n; i++){
		unsigned long l = iov[i].iov_len;
		if(!l) continue;
		if(*first < 0) *first = i;
		(*nonempty)++;
		if(t + l < t) return -1;
		t += l;
	}
	return (long)t;
}

long writev(int fd, const struct iovec *iov, int n){
	if(n < 0 || (n > 0 && !iov)){ errno = EINVAL; return -1; }
	int ne, first;
	long total = iov_span(iov, n, &ne, &first);
	if(total < 0){ errno = EINVAL; return -1; }
	if(ne == 0) return 0;
	if(ne == 1) return write(fd, iov[first].iov_base, iov[first].iov_len);

	char *tmp = malloc((size_t)total);
	if(!tmp){ errno = ENOMEM; return -1; }
	long off = 0;
	for(int i = 0; i < n; i++){
		if(!iov[i].iov_len) continue;
		memcpy(tmp + off, iov[i].iov_base, iov[i].iov_len);
		off += (long)iov[i].iov_len;
	}
	long w = write(fd, tmp, (size_t)total);
	free(tmp);
	return w;
}

long readv(int fd, const struct iovec *iov, int n){
	if(n < 0 || (n > 0 && !iov)){ errno = EINVAL; return -1; }
	int ne, first;
	long total = iov_span(iov, n, &ne, &first);
	if(total < 0){ errno = EINVAL; return -1; }
	if(ne == 0) return 0;
	if(ne == 1) return read(fd, iov[first].iov_base, iov[first].iov_len);

	char *tmp = malloc((size_t)total);
	if(!tmp){ errno = ENOMEM; return -1; }
	long r = read(fd, tmp, (size_t)total);
	if(r > 0){
		long off = 0, left = r;
		for(int i = 0; i < n && left > 0; i++){
			unsigned long take = iov[i].iov_len < (unsigned long)left
			                   ? iov[i].iov_len : (unsigned long)left;
			if(!take) continue;
			memcpy(iov[i].iov_base, tmp + off, take);
			off += (long)take;
			left -= (long)take;
		}
	}
	free(tmp);
	return r;
}

/* mkdtemp — trailing XXXXXX replaced from /dev/random, then mkdir. */
extern int mkdir(const char *, unsigned int);
extern int rand(void);
char *mkdtemp(char *tpl){
	size_t len = strlen(tpl);
	if(len < 6){ errno = EINVAL; return 0; }
	char *x = tpl + len - 6;
	/* Seed from /dev/random like mkstemp — NOT fixed-seed rand(), which made two
	 * freshly-started processes generate identical, predictable name sequences
	 * (collisions + a security leak for parallel build workers). */
	static const char cs[] = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
	static unsigned long seq = 0;
	unsigned long seed = 0;
	int rf = n9_open("/dev/random", 0);
	if(rf >= 0){ n9_pread(rf, &seed, sizeof seed, -1); n9_close(rf); }
	for(int attempt = 0; attempt < 4096; attempt++){
		unsigned long v = seed + (seq++ * 0x9E3779B97F4A7C15UL) + (unsigned)attempt;
		for(int i = 0; i < 6; i++){ x[i] = cs[v % 62]; v /= 62; }
		if(mkdir(tpl, 0700) == 0) return tpl;
		/* Only a name collision (EEXIST) is worth retrying. A real error —
		 * missing parent (ENOENT), no permission (EACCES) — will fail every
		 * attempt, so stop now and surface it instead of spinning 4096 times
		 * and masking it as EEXIST. */
		if(errno != EEXIST) return 0;
	}
	errno = EEXIST;
	return 0;
}

/* scandir/alphasort — over opendir/readdir, for libuv's uv_fs_scandir. */
extern void *realloc(void *, size_t);
extern int strcmp(const char *, const char *);
extern void qsort(void *, size_t, size_t, int (*)(const void *, const void *));
int alphasort(const struct dirent **a, const struct dirent **b){
	return strcmp((*a)->d_name, (*b)->d_name);
}
int scandir(const char *path, struct dirent ***out,
            int (*filter)(const struct dirent *),
            int (*cmp)(const struct dirent **, const struct dirent **)){
	DIR *d = opendir(path);
	if(!d) return -1;
	struct dirent **v = 0; int n = 0, cap = 0;
	struct dirent *e;
	while((e = readdir(d))){
		if(filter && !filter(e)) continue;
		if(n == cap){
			cap = cap ? cap*2 : 16;
			struct dirent **nv = realloc(v, cap * sizeof *nv);
			if(!nv) goto fail;
			v = nv;
		}
		size_t sz = sizeof(struct dirent);
		struct dirent *c = malloc(sz);
		if(!c) goto fail;
		memcpy(c, e, sz);
		v[n++] = c;
	}
	closedir(d);
	if(cmp && n > 1) qsort(v, n, sizeof *v, (int (*)(const void *, const void *))cmp);
	*out = v;
	return n;
fail:
	while(n) free(v[--n]);
	free(v); closedir(d);
	errno = ENOMEM;
	return -1;
}
