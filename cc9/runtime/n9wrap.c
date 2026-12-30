/* n9wrap.c: the C side of eight system calls. The thunks (test/n9syscall.s on
 * amd64, arm64/n9syscall_arm64.s) export the bare calls as n9raw_*, and the
 * n9_* names the rest of the runtime uses are the wrappers here. They began in
 * the arm64 port; the amd64 build had the bare calls under the n9_* names, so
 * it had none of this and did not link once the runtime called n9raw_semacquire. */
/* Path-taking system calls go through a length check first. h9 copies a path
 * into a 1024-byte buffer and, when it does not fit, posts the fatal note
 * "sys: bad address in syscall" instead of failing the call (9front accepts
 * names up to 64K and fails the walk). So a name of N9_NAMEMAX bytes or more
 * fails here with the error string "file name too long" (ENAMETOOLONG in
 * fs.c's table), which is what POSIX callers expect from an over-long path. */
#define N9_NAMEMAX 1023
extern long n9_errstr(char *, int);
extern long n9raw_chdir(const char *), n9raw_exec(const char *, char **), n9raw_open(const char *, int),
	n9raw_create(const char *, int, unsigned long), n9raw_remove(const char *),
	n9raw_stat(const char *, unsigned char *, int), n9raw_wstat(const char *, unsigned char *, int);
static int n9_toolong(const char *s) {
	unsigned long n = 0;
	while (s[n]) if (++n > N9_NAMEMAX) {
		char e[64] = "file name too long";
		n9_errstr(e, sizeof e);            /* errstr swaps: this sets the process's error string */
		return 1;
	}
	return 0;
}

/* One current directory per PROCESS. On Plan 9 the working directory belongs to
 * the proc, and a cc9 thread is a proc: chdir() in one thread left every other
 * thread where it was (an http.server thread served the old directory after the
 * main thread's os.chdir), and a fork()ed child, which the forker thread makes,
 * started in the forker's directory. So chdir() records the new directory and a
 * generation number; every other thread re-enters it before its next
 * relative-path call, and always before exec (the new program inherits dot). */
extern long n9_fd2path(int, char *, int), n9_close(int);
extern long n9_semacquire(int *, int); extern int n9_semrelease(int *, int);
static int cwd_lock = 1;
static volatile int cwd_gen;                 /* 0: nobody has called chdir yet */
static char cwd_path[N9_NAMEMAX + 1];
static __thread int cwd_mine;                /* the generation this thread's dot matches */
static void cwd_sync(void) {
	if (cwd_mine == cwd_gen) return;
	char p[N9_NAMEMAX + 1];
	n9_semacquire(&cwd_lock, 1);
	int g = cwd_gen, i = 0;
	for (; cwd_path[i]; i++) p[i] = cwd_path[i];
	p[i] = 0;
	n9_semrelease(&cwd_lock, 1);
	n9raw_chdir(p);
	cwd_mine = g;
}
/* fork() child: this proc's dot is the forker's, whatever cwd_mine says */
void cc9_cwd_child(void) { cwd_lock = 1; if (cwd_gen) cwd_mine = -1; else { /* never changed: adopt the forker's dot as the process's */ } }
#define CWD_REL(p) do { if ((p)[0] != '/' && (p)[0] != '#') cwd_sync(); } while (0)
long n9_chdir(const char *p) {
	if (n9_toolong(p)) return -1;
	CWD_REL(p);
	long r = n9raw_chdir(p);
	if (r < 0) return r;
	long fd = n9raw_open(".", 0);
	n9_semacquire(&cwd_lock, 1);
	if (fd >= 0 && n9_fd2path((int)fd, cwd_path, sizeof cwd_path) >= 0) cwd_mine = ++cwd_gen;
	n9_semrelease(&cwd_lock, 1);
	if (fd >= 0) n9_close((int)fd);
	return r;
}
long n9_exec(const char *p, char **av) { if (n9_toolong(p)) return -1; cwd_sync(); return n9raw_exec(p, av); }
long n9_open(const char *p, int m) { if (n9_toolong(p)) return -1; CWD_REL(p); return n9raw_open(p, m); }
long n9_create(const char *p, int m, unsigned long perm) { if (n9_toolong(p)) return -1; CWD_REL(p); return n9raw_create(p, m, perm); }
long n9_remove(const char *p) { if (n9_toolong(p)) return -1; CWD_REL(p); return n9raw_remove(p); }
long n9_stat(const char *p, unsigned char *b, int n) { if (n9_toolong(p)) return -1; CWD_REL(p); return n9raw_stat(p, b, n); }
long n9_wstat(const char *p, unsigned char *b, int n) { if (n9_toolong(p)) return -1; CWD_REL(p); return n9raw_wstat(p, b, n); }

/* semacquire(2) as the runtime's locks expect it: a note (a signal for this
 * proc) makes the syscall fail with "interrupted", and a caller that then went
 * on as if it held the lock would corrupt whatever the lock guards. So the
 * plain name retries; the few waits that should end with EINTR call the raw
 * syscall (n9raw_semacquire) and look at cc9_sig_gen themselves. */
extern long n9raw_semacquire(int *, int);
long n9_semacquire(int *s, int block) {
	long r;
	while ((r = n9raw_semacquire(s, block)) < 0) ;
	return r;
}
