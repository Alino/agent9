/*
 * cc9 C runtime startup (crt0). The kernel jumps to _start; we 16-align the
 * stack, run the global constructors registered in .init_array, call
 * int main(), then run .fini_array and exit with main's status. This is what
 * makes a normal `int main()` program work — global objects get constructed,
 * unlike a bare _start.
 */
typedef void (*cc9_fn)(void);
extern cc9_fn __init_array_start[];
extern cc9_fn __init_array_end[];
extern cc9_fn __fini_array_start[];
extern cc9_fn __fini_array_end[];
extern int main(int, char **);
extern void n9_exits(const char *);
void cc9_exit_common(const char *status);

/* atexit registry (libc++ and user code register destructors here). Each entry
 * is a (fn, arg) pair: __cxa_atexit MUST pass the object pointer back as arg, or
 * a global/static object's destructor runs with a garbage `this` and faults. A
 * plain atexit fn takes no arg, so we store arg=0 and the extra (ignored) SysV
 * register is harmless.
 *
 * The table GROWS — it must not have a fixed cap. A cap silently turns atexit
 * into a failure for every later caller, and callers legitimately treat that as
 * fatal: Mesa's OSMesa does `if (atexit(destroy_st_manager) != 0) return;` and
 * then never allocates its screen -> NULL deref. Linking LLVM (ManagedStatic +
 * cl::opt register hundreds of handlers) blew past the old 256 cap and broke
 * exactly that way. Any LLVM-scale C++ program would hit it again. */
static struct atexit_ent {
 void (*fn)(void *); void *arg; } *atexit_tab;
static int atexit_n = 0, atexit_cap = 0;
extern void *realloc(void *, unsigned long);
extern int n9_semacquire(int *, int);
extern int n9_semrelease(int *, int);
static int atexit_lock = 1;
static int atexit_push(void (*f)(void *), void *arg) {
	/* Lock: the Itanium ABI requires __cxa_atexit to be thread-safe, and cxxrt's
	 * static-init guard runs the constructor WITHOUT its lock (deliberately) — so
	 * two threads first-constructing DIFFERENT function-local statics (Meyers
	 * singletons, ubiquitous) both reach here at once and raced the realloc +
	 * atexit_n++ -> a dtor registration lost, or the table freed-then-used. */
	n9_semacquire(&atexit_lock, 1);
	if (atexit_n == atexit_cap) {
		int ncap = atexit_cap ? atexit_cap * 2 : 64;
		void *p = realloc(atexit_tab, (unsigned long)ncap * sizeof *atexit_tab);
		if (!p) { n9_semrelease(&atexit_lock, 1); return -1; }   /* genuine OOM: honest */
		atexit_tab = p; atexit_cap = ncap;
	}
	atexit_tab[atexit_n].fn = f; atexit_tab[atexit_n].arg = arg; atexit_n++;
	n9_semrelease(&atexit_lock, 1);
	return 0;
}
int atexit(cc9_fn f) { return atexit_push((void (*)(void *))f, 0); }
int __cxa_atexit(void (*f)(void *), void *arg, void *dso) { (void)dso; return atexit_push(f, arg); }
/* __cxa_thread_atexit / _impl now live in pthread.c: they run per-thread on
 * THREAD exit (not process exit), so thread_local dtors and
 * promise::set_value_at_thread_exit fire correctly. */
void *__dso_handle = 0;

/* Mask SSE + x87 FP exceptions. Bare-metal 9front leaves them UNMASKED, so a
 * divide-by-zero / 0.0÷0.0 / overflow raises a fault and the process suicides
 * (QEMU TCG hides this — same hazard class as the node9 FP-divzero trap). Each
 * process needs this: main here, and every rfork(RFMEM) thread (which starts
 * with fresh FP state) calls it from the pthread trampoline. */
void cc9_fpmask(void)
{
#ifdef __aarch64__
	/* arm64: clear the FPCR trap enables (IOE..IDE), round-to-nearest. */
	__asm__ volatile("msr fpcr, xzr");
	return;
#else
	unsigned int mxcsr = 0x1F80;    /* all SSE exception masks set, round-nearest */
	unsigned short cw = 0x037F;     /* x87 control word: all masks, 64-bit precision */
	__asm__ volatile("fninit");     /* reset x87 to a known-clean state first */
	__asm__ volatile("ldmxcsr %0" :: "m"(mxcsr));
	__asm__ volatile("fldcw %0" :: "m"(cw));
#endif
}

extern unsigned long __cc9_ksp;
extern void __cc9_build_environ(void);
const char *__cc9_argv0 = "a.out";   /* set from the real argv in __cc9_run */
extern long n9_pwrite(int, const void *, long, long long);
extern long n9_notify(void *);
extern void cc9_notetramp(void);

/* Note handler: cc9 had none, so a faulting program died silently. Now crt0
 * registers cc9_notetramp (asm), whose C side writes the kernel's note string —
 * "sys: trap: fault read addr=0x.. pc=0x.." — to fd 2, then noted(NDFLT) lets the
 * kernel print its `prog pid: suicide:` line and terminate. The note string sits
 * inline in the kernel-built note frame on amd64 (empirically at framesp+24); a
 * reentry guard means a bad read can't loop. (A stack-overflow fault can't be
 * reported — the kernel can't build the note frame on a blown stack.) */
static volatile int cc9_in_note;
volatile int cc9_sigpipe_seen;   /* set on the closed-pipe note; write() turns it into EPIPE */
/* Reserved stack the note trampoline switches to (see cc9_notetramp in
 * n9syscall.s) so the handler runs even when the interrupted main stack is deep,
 * letting a runaway-recursion note actually be sampled. */
char cc9_note_stack[1u<<20];
void *cc9_note_sp = cc9_note_stack + (1u<<20) - 256;
/* Saved-register slots in the note frame, as indexes into (unsigned long*)framesp.
 * amd64: Ureg copied at framesp+160; pc slot 38, sp slot 41 (empirical).
 * arm64: the kernel stores the Ureg pointer at framesp+8 (trap.c:/^notify); in
 * the Ureg, sp is word 31 and pc word 32. */
#ifdef __aarch64__
#define CC9_UREG_PC(fsp) (((unsigned long *)((unsigned long *)(fsp))[1])[32])
#define CC9_UREG_SP(fsp) (((unsigned long *)((unsigned long *)(fsp))[1])[31])
#else
#define CC9_UREG_PC(fsp) (((unsigned long *)(fsp))[38])
#define CC9_UREG_SP(fsp) (((unsigned long *)(fsp))[41])
#endif
int cc9_note_handler(unsigned long framesp)
{
#ifdef CC9_FAULT_FILE
	/* alarm/interrupt/hangup are handled+resumed (NCONT) below and fire constantly
	 * (the profiler's timer especially) — dumping on them would n9_create-truncate
	 * a REAL fault's /tmp/cc9fault out from under a debugging session. Only the
	 * fatal path should own the file. framesp+24 is the kernel-built note frame
	 * (the mainline reads msg[0..4] there too), so this peek can't fault. */
	{
		const char *nmsg = (const char *)(framesp + 24);
		int benign = (nmsg[0]=='a' && nmsg[1]=='l' && nmsg[2]=='a' && nmsg[3]=='r' && nmsg[4]=='m')
		          || (nmsg[0]=='i' && nmsg[1]=='n' && nmsg[2]=='t' && nmsg[3]=='e' && nmsg[4]=='r')
		          || (nmsg[0]=='h' && nmsg[1]=='a' && nmsg[2]=='n' && nmsg[3]=='g');
	if (!cc9_in_note && !benign) {
		extern long n9_create(const char *, int, unsigned int);
		int ffd = n9_create("/tmp/cc9fault", 1 /*OWRITE*/, 0666);
		if (ffd >= 0) {
			unsigned long *f = (unsigned long *)framesp;
			n9_pwrite(ffd, "frame:\n", 7, -1);
			for (int i = 0; i < 46; i++) {
				unsigned long v = f[i];
				char b[36]; int k=0;
				b[k++]='['; if(i>=10)b[k++]='0'+i/10; b[k++]='0'+i%10; b[k++]=']'; b[k++]=' ';
				b[k++]='0'; b[k++]='x';
				for (int j=15;j>=0;j--){ int d=(v>>(j*4))&0xf; b[k++]=d<10?'0'+d:'a'+d-10; }
				b[k++]=' ';
				for (int j=0;j<8;j++){ char c=(char)(v>>(j*8)); b[k++]=(c>=32&&c<127)?c:'.'; }
				b[k++]='\n'; n9_pwrite(ffd, b, k, -1);
			}
		}
	}
	}
#endif
	const char *msg = (const char *)(framesp + 24);
#ifndef CC9_RECURSE_PROBE
	/* "alarm" note (Plan 9 alarm(2)/setitimer): the SIGALRM analogue. Run the
	 * registered handler and resume (NCONT) — don't kill the process. Checked
	 * before the in-note guard so repeated timers keep working. Resuming after a
	 * note that interrupted a SLEEP syscall returns to user code past the syscall
	 * (the syscall reports interrupted); nanosleep re-sleeps the remaining time. */
	if (msg[0]=='a' && msg[1]=='l' && msg[2]=='a' && msg[3]=='r' && msg[4]=='m') {
		/* CC9_PROF sampling profiler. A note handler runs IN the interrupted proc
		 * and is handed that context's Ureg, so the pc here is the REAL userspace
		 * pc — unlike /proc/N/regs, which only ever shows where the proc last
		 * ENTERED THE KERNEL (that read makes every sample look like a syscall and
		 * is useless for attributing user code; learned the hard way).
		 * Ureg sits at framesp+160 = f[20]; within it pc is slot 18 and sp slot 21,
		 * which is why the fault path below reads sp at f[41] — so pc is f[38]. */
		extern int cc9_prof_sample(unsigned long pc);
		unsigned long *uf = (unsigned long *)framesp;
		(void)uf; if (cc9_prof_sample(CC9_UREG_PC(framesp)))
			return 0;   /* NCONT: profiling owns the alarm; re-armed inside */
		extern int cc9_sig_arrive(int);
		cc9_sig_arrive(14 /*SIGALRM*/);
		return 0;   /* NCONT */
	}
	/* Every other signal note — "interrupt" (DEL key / notepg from a terminal)
	 * is SIGINT, "hangup" SIGHUP, "term" SIGTERM, "signal <n>" the rest; the
	 * table is in posix_llvm.c. cc9_sig_arrive applies the thread's mask, runs a
	 * registered handler, ignores, or exits with the note as status (the POSIX
	 * default), and we resume (NCONT). The interrupted syscall returns
	 * "interrupted", which the blocking calls turn into EINTR when a handler ran.
	 *
	 * KNOWN LIMITATION: the handler runs SYNCHRONOUSLY here, before the
	 * `return 0` reaches noted(NCONT). POSIX permits siglongjmp() out of a handler,
	 * but if this handler longjmps (the canonical REPL Ctrl-C idiom) or throws,
	 * noted() is never called and Plan 9 leaves notes DISABLED for the proc — so
	 * no signal fires again. Fixing it properly means deferring the handler to
	 * run on the INTERRUPTED stack after noted(NCONT) (Ureg manipulation in the
	 * note trampoline, APE-style). Handlers that RETURN normally are unaffected. */
	{
		extern int cc9_sig_arrive(int);
		extern int cc9_note_sig(const char *);
		extern int cc9_sig_has_handler(int);
		/* the runtime's own "stop waiting" note (cc9_thread_wake): nothing to run */
		if (msg[0]=='c'&&msg[1]=='c'&&msg[2]=='9'&&msg[3]=='w'&&msg[4]=='a'&&msg[5]=='k'&&msg[6]=='e') return 0;
		int nsig = cc9_note_sig(msg);
		/* "kill" is how the runtime ends its own threads (cc9_kill_threads) and
		 * how SIGKILL reaches a proc: it ends this proc and nothing else, and
		 * no handler or mask applies. */
		if (nsig == 9) {                                /* NDFLT */
			/* ...except that the main proc takes its threads with it: that
			 * is what SIGKILL of a process means (kill(), posix_llvm.c) */
			extern int cc9_is_main_thread(void) __attribute__((weak));
			extern void cc9_kill_threads(void) __attribute__((weak));
			/* A thread sitting in a read of a /net connection cannot be killed
			 * under h9 until the read returns, so get those out first, as exit
			 * does (cc9_net_exit): left behind, it keeps every fd of the dead
			 * process open, and whoever watches one for the death waits for ever. */
			extern void cc9_net_exit(void) __attribute__((weak));
			if (cc9_is_main_thread && cc9_is_main_thread() && cc9_net_exit) cc9_net_exit();
			if (cc9_is_main_thread && cc9_kill_threads && cc9_is_main_thread()) cc9_kill_threads();
			return 1;
		}
		if (nsig) { cc9_sig_arrive(nsig); return 0; }   /* NCONT */
		/* "sys: write on closed pipe" is Plan 9's SIGPIPE. A real handler runs;
		 * SIG_IGN resumes with the write reporting EPIPE; SIG_DFL terminates.
		 * Substring match: the note is prefixed "sys: ". */
		for (int i = 0; i < 48 && msg[i]; i++) {
			if (msg[i]=='c'&&msg[i+1]=='l'&&msg[i+2]=='o'&&msg[i+3]=='s'&&msg[i+4]=='e'
			 && msg[i+5]=='d'&&msg[i+6]==' '&&msg[i+7]=='p'&&msg[i+8]=='i'&&msg[i+9]=='p'
			 && msg[i+10]=='e') { nsig = 13; cc9_sigpipe_seen = 1; break; }   /* SIGPIPE */
		}
		if (nsig) {
			if (!cc9_sig_has_handler(nsig)) return 1;   /* NDFLT: die like POSIX default */
			cc9_sig_arrive(nsig);
			return 0;   /* NCONT */
		}
	}
#endif
	/* Lazy #g fault-attach: a cc9 thread (rfork(RFMEM) proc) reading a shm pool a
	 * sibling mmap'd but that this proc never segattached (Plan 9 doesn't share
	 * segment tables across siblings) faults here. If the fault addr lands in a
	 * known pool, attach it in this proc and NCONT-retry the load — the web-font
	 * crash (Skia/FreeType reading a font AnonymousBuffer built on another thread)
	 * that took down the box on youtube. Runs before the in-note guard so a first
	 * fault gets its retry; cc9_shm_fault_attach attaches at most once per addr, so
	 * a still-faulting retry falls through to the fatal path below. */
	{
		int fi = -1;
		for (int i = 0; i < 60 && msg[i]; i++)
			if (msg[i]=='f'&&msg[i+1]=='a'&&msg[i+2]=='u'&&msg[i+3]=='l'&&msg[i+4]=='t') { fi = i; break; }
		if (fi >= 0) {
			int ai = -1;
			for (int i = fi; i < 110 && msg[i]; i++)
				if (msg[i]=='a'&&msg[i+1]=='d'&&msg[i+2]=='d'&&msg[i+3]=='r'&&msg[i+4]=='=') { ai = i + 5; break; }
			if (ai >= 0) {
				const char *p = msg + ai;
				if (p[0]=='0' && (p[1]=='x'||p[1]=='X')) p += 2;
				unsigned long a = 0;
				for (const char *end = msg + 128; p < end; p++) {   /* bounded like the scans above */
					char c = *p;
					if (c>='0'&&c<='9') a = (a<<4) | (unsigned long)(c-'0');
					else if (c>='a'&&c<='f') a = (a<<4) | (unsigned long)(c-'a'+10);
					else if (c>='A'&&c<='F') a = (a<<4) | (unsigned long)(c-'A'+10);
					else break;
				}
				if (a) {
					extern int cc9_shm_fault_attach(unsigned long);
					if (cc9_shm_fault_attach(a)) return 0;   /* NCONT: retry the now-attached read */
				}
			}
		}
	}
#ifndef CC9_NO_SIGNALS
	/* A trap the program has a handler for (SIGSEGV, SIGFPE, SIGILL): run it,
	 * then resume. Python's faulthandler writes its traceback there, puts the
	 * default action back and returns, so the repeated instruction traps again
	 * and ends the process below. */
	if (msg[0]=='s'&&msg[1]=='y'&&msg[2]=='s'&&msg[3]==':'&&msg[4]==' ') {
		int tsig = 0;
		if (msg[5]=='t'&&msg[6]=='r'&&msg[7]=='a'&&msg[8]=='p'&&msg[9]==':') {
			tsig = 11;                                                   /* SIGSEGV: fault read/write */
			for (int i = 10; i < 60 && msg[i]; i++) {
				if (msg[i]=='i'&&msg[i+1]=='l'&&msg[i+2]=='l'&&msg[i+3]=='e'&&msg[i+4]=='g') { tsig = 4; break; }   /* illegal instruction */
				if (msg[i]=='d'&&msg[i+1]=='i'&&msg[i+2]=='v'&&msg[i+3]=='i'&&msg[i+4]=='d') { tsig = 8; break; }   /* divide error */
			}
		} else if (msg[5]=='f'&&msg[6]=='p'&&msg[7]==':') tsig = 8;      /* SIGFPE */
		if (tsig) {
			extern int cc9_sig_trap(int) __attribute__((weak));
			if (cc9_sig_trap && cc9_sig_trap(tsig)) return 0;            /* NCONT */
		}
	}
#endif
	if (cc9_in_note) return 1;     /* reentrant fault: NDFLT (die) */
	cc9_in_note = 1;
	/* Name the cause when a fatal fault is actually a thread stack overflow: cc9
	 * thread stacks are plain malloc'd heap with no guard page (mprotect(PROT_NONE)
	 * = ENOSYS on Plan 9), so an overflow usually corrupts the heap SILENTLY and
	 * surfaces later as an unrelated fault. pthread.c poisons a canary at each
	 * stack limit + tracks stack bases; f[41] is Ureg.sp (see the fault dump below).
	 * Additive: still proceeds to the generic note dump and dies — just with a
	 * named cause instead of a mystery pc. */
	{ extern int cc9_thread_stack_overflowed(unsigned long);
	  if (cc9_thread_stack_overflowed(CC9_UREG_SP(framesp)))
		n9_pwrite(2, "cc9: thread stack overflow\n", 27, -1); }
	int n = 0; while (n < 200 && msg[n] >= 32 && msg[n] < 127) n++;
#ifdef CC9_FAULT_FILE
	/* Write the note + a 46-slot frame dump to a FILE — survives the listener
	 * connection dying on a bare-metal fault (where fd 2 is the dead socket). */
	{ extern long n9_create(const char *, int, unsigned int);
	  int ffd = n9_create("/tmp/cc9fault", 1 /*OWRITE*/, 0666);
	  if (ffd >= 0) {
		if (n > 4) { n9_pwrite(ffd, "note: ", 6, -1); n9_pwrite(ffd, msg, n, -1); n9_pwrite(ffd, "\n", 1, -1); }
		unsigned long *f = (unsigned long *)framesp;
		n9_pwrite(ffd, "frame:\n", 7, -1);
		for (int i = 0; i < 46; i++) {
			unsigned long v = f[i];
			char b[36]; int k=0;
			b[k++]='['; if(i>=10)b[k++]='0'+i/10; b[k++]='0'+i%10; b[k++]=']'; b[k++]=' ';
			b[k++]='0'; b[k++]='x';
			for (int j=15;j>=0;j--){ int d=(v>>(j*4))&0xf; b[k++]=d<10?'0'+d:'a'+d-10; }
			b[k++]=' ';
			for (int j=0;j<8;j++){ char c=(char)(v>>(j*8)); b[k++]=(c>=32&&c<127)?c:'.'; }
			b[k++]='\n'; n9_pwrite(ffd, b, k, -1);
		}
		/* Dump the user stack at Ureg.sp (slot 41) — the return-address chain
		 * past ak_trap lives here; symbolize the text-range words to get the
		 * VERIFY/panic call site. */
		unsigned long usp = f[41];
		if (usp && (usp >> 44) == 0) {
			unsigned long *s = (unsigned long *)usp;
			n9_pwrite(ffd, "stack:\n", 7, -1);
			for (int i = 0; i < 96; i++) {
				unsigned long v = s[i];
				char b[24]; int k=0;
				b[k++]='0'; b[k++]='x';
				for (int j=15;j>=0;j--){ int d=(v>>(j*4))&0xf; b[k++]=d<10?'0'+d:'a'+d-10; }
				b[k++]='\n'; n9_pwrite(ffd, b, k, -1);
			}
		}
		/* Segment table at fault time: proves whether the faulting addr is inside
		 * an attached segment (a cross-thread #g mapping the reader proc lacks) or
		 * genuinely unmapped. Ground truth for the font-crash diagnosis. */
		{ extern long n9_open(const char *, int); extern int getpid(void);
		  extern long n9_pread(int, void *, long, long long); extern long n9_close(int);
		  char pp[40]; int pk=0; const char *a="/proc/";
		  while (*a) pp[pk++]=*a++;
		  int pid=getpid(); char t[12]; int tk=0;
		  if(!pid)t[tk++]='0'; while(pid){t[tk++]='0'+pid%10;pid/=10;}
		  while(tk)pp[pk++]=t[--tk];
		  const char *b2="/segment"; while(*b2)pp[pk++]=*b2++; pp[pk]=0;
		  int sfd=(int)n9_open(pp,0);
		  if(sfd>=0){ n9_pwrite(ffd,"segments:\n",10,-1);
			char sb[512]; long r; long o=0;
			while((r=n9_pread(sfd,sb,sizeof sb,o))>0){ n9_pwrite(ffd,sb,r,-1); o+=r; }
			n9_close(sfd); }
		}
	  }
	}
#endif
#ifdef CC9_RECURSE_PROBE
	/* On an alarm note (timer fired mid-recursion, stack not yet blown), walk the
	 * INTERRUPTED frame chain from the Ureg's saved RBP — amd64 Ureg sits at
	 * framesp+160 with bp at slot 26 (framesp+208), per the kernel layout. Dumps
	 * return addresses to fd 2 (the recursion cycle), then exits. */
	if (msg[0]=='a' && msg[1]=='l' && msg[2]=='a' && msg[3]=='r') {
		/* raw frame dump (no deref — can't fault): find PC/SP/BP slots for the
		 * async-note Ureg empirically. */
		unsigned long *f = (unsigned long *)framesp;
		n9_pwrite(2, "CC9-ALARM-FRAME:\n", 17, -1);
		for (int i = 0; i < 60; i++) {
			unsigned long v = f[i];
			char b[28]; int k=0;
			b[k++]='['; if(i>=10)b[k++]='0'+i/10; b[k++]='0'+i%10; b[k++]=']'; b[k++]=' ';
			b[k++]='0'; b[k++]='x';
			for (int j=15;j>=0;j--){ int d=(v>>(j*4))&0xf; b[k++]=d<10?'0'+d:'a'+d-10; }
			b[k++]='\n'; n9_pwrite(2, b, k, -1);
		}
		n9_pwrite(2, "---\n", 4, -1);
		/* Walk the INTERRUPTED stack upward from Ureg.sp (slot 41, empirical) for
		 * the return-address chain — a tight recursion shows one text addr repeated.
		 * We run on the reserved handler stack, so this survives a deep main stack.
		 * Overwrite /tmp/cc9stack each fire → the last (deepest) sample wins. */
		{
			extern long n9_create(const char *, int, int);
			extern char __cc9_main_stack[];
			unsigned long base = (unsigned long)__cc9_main_stack;
			unsigned long top  = base + (unsigned long)CC9_STACK_BYTES;
			unsigned long sp = f[41];
			if (sp >= base && sp < top) {
				int ffd = n9_create("/tmp/cc9stack", 1, 0666);
				if (ffd >= 0) {
					unsigned long *s = (unsigned long *)sp;
					unsigned long nn = (top - sp) / 8; if (nn > 6000) nn = 6000;
					int dumped = 0;
					for (unsigned long i = 0; i < nn && dumped < 240; i++) {
						unsigned long v = s[i];
						if (v >= 0x200028UL && v < 0x5000000UL) {  /* text range */
							char b[20]; int k=0; b[k++]='0'; b[k++]='x';
							for (int j=15;j>=0;j--){ int d=(v>>(j*4))&0xf; b[k++]=d<10?'0'+d:'a'+d-10; }
							b[k++]='\n'; n9_pwrite(ffd, b, k, -1); dumped++;
						}
					}
				}
			}
		}
		{ extern long n9_alarm(unsigned long); n9_alarm(1); }  /* re-arm: fast periodic sampling */
		return 0;   /* NCONT: keep running, sample again */
	}
#endif
	if (n > 4) { n9_pwrite(2, "cc9 fault: ", 11, -1); n9_pwrite(2, msg, n, -1); n9_pwrite(2, "\n", 1, -1); }
#ifdef CC9_RECURSE_PROBE
	/* robust fallback: the note-frame layout varies by kernel build, so msg may not
	 * be at framesp+24. Dump 46 frame slots (hex + inline ASCII) so the note string
	 * + Ureg PC are recoverable regardless of offset. */
	else {
		unsigned long *f = (unsigned long *)framesp;
		n9_pwrite(2, "cc9 note frame:\n", 16, -1);
		for (int i = 0; i < 46; i++) {
			unsigned long v = f[i];
			char b[36]; int k=0;
			b[k++]='['; if(i>=10)b[k++]='0'+i/10; b[k++]='0'+i%10; b[k++]=']'; b[k++]=' ';
			b[k++]='0'; b[k++]='x';
			for (int j=15;j>=0;j--){ int d=(v>>(j*4))&0xf; b[k++]=d<10?'0'+d:'a'+d-10; }
			b[k++]=' ';
			for (int j=0;j<8;j++){ char c=(char)(v>>(j*8)); b[k++]=(c>=32&&c<127)?c:'.'; }
			b[k++]='\n'; n9_pwrite(2, b, k, -1);
		}
	}
#endif
	return 1;   /* NDFLT: report done, let the kernel terminate */
}

#ifdef CC9_STAGE_MARK
/* markers to fd 2 (unbuffered syscall, reaches the connection immediately) — robust
 * against the flaky on-box fs. Format: <STG:x> so they're greppable amid clang stderr. */
static void cc9_stage(char c){ char b[7]={'<','S','T','G',':',c,'>'}; n9_pwrite(2,b,7,-1); }
#define STAGE(c) cc9_stage(c)
#else
#define STAGE(c)
#endif
void __cc9_run(void)
{
	STAGE('a');
	cc9_fpmask();
	/* Seed the -fstack-protector canary before ANY protected frame runs (this
	 * is ahead of .init_array and main; the cc9 runtime itself is built without
	 * -fstack-protector, so this frame is not itself protected). */
	{ extern void __cc9_ssp_init(void); __cc9_ssp_init(); }
	STAGE('b');
#ifndef CC9_NO_NOTE
	n9_notify((void *)cc9_notetramp);   /* report faults instead of dying silently */
	{ extern void cc9_set_main_pid(void) __attribute__((weak)); if (cc9_set_main_pid) cc9_set_main_pid(); }   /* getpid() is this proc's pid, in every thread */
#endif
	STAGE('c');
#ifdef CC9_RECURSE_PROBE
	{ extern long n9_alarm(unsigned long); n9_alarm(1); }  /* periodic sampler for a runaway recursion */
#endif
	/* Real argc/argv from the kernel entry stack: at SP sits argc, then the
	 * NULL-terminated argv pointer array (Plan 9 amd64 entry ABI). */
	static char *fallback[] = { (char *)"a.out", 0 };
	int argc; char **argv;
	if (__cc9_ksp) {
		long *ks = (long *)__cc9_ksp;
		argc = (int)ks[0];
		argv = (char **)(ks + 1);
	} else { argc = 1; argv = fallback; }
	{ extern const char *__cc9_argv0; __cc9_argv0 = argv[0]; }   /* uv_exepath et al */
	STAGE('d');
	__cc9_build_environ();
	STAGE('e');
	/* Resource caps from the environment (RLIMIT_AS / RLIMIT_NPROC emulation).
	 * A launcher (e.g. ladybird9's rc) sets these to bound a runaway page; unset
	 * = unlimited, so every other cc9 program is unaffected. Seeded here in crt0
	 * so they survive exec — each exec'd helper re-reads them from its own /env. */
	{ extern char *getenv(const char *);
	  extern unsigned long strtoul(const char *, char **, int);
	  extern void cc9_set_as_limit(long);
	  extern void cc9_set_nproc_limit(long);
	  char *e;
	  if ((e = getenv("CC9_AS_LIMIT_MB")) && *e) {
	  	unsigned long mb = strtoul(e, 0, 10);
	  	if (mb) cc9_set_as_limit((long)(mb * 1024UL * 1024UL));
	  }
	  if ((e = getenv("CC9_NPROC_LIMIT")) && *e) {
	  	unsigned long n = strtoul(e, 0, 10);
	  	if (n) cc9_set_nproc_limit((long)n);
	  } }
#ifdef CC9_PAUSE_ATTACH
	/* sleep at startup so a debugger can attach by pid (acid <pid>) — the process
	 * is kernel-exec'd so its bss stack is valid (unlike acid's own new()), and it
	 * sits in the SLEEP syscall (a note-point) so acid can cleanly stop it. */
	{ extern char *getenv(const char *); extern long n9_sleep(long);
	  if (getenv("CC9_PAUSE")) { for (int s = 0; s < 25; s++) n9_sleep(1000); } }
#endif
	STAGE('f');
	for (cc9_fn *p = __init_array_start; p < __init_array_end; ++p)
		(*p)();
	STAGE('g');
	{ extern void cc9_prof_arm(void); cc9_prof_arm(); }   /* CC9_PROF: start sampling this (main) proc */
	int rc = main(argc, argv);
	STAGE('h');
	/* Return from main is exit(rc): carry the code in the same "cc9exit=N"
	 * status exit() uses, so a parent's waitpid sees WEXITSTATUS == rc. (It was
	 * a fixed "cc9: nonzero exit", which every parent decoded as SIGABRT.) */
	{ extern const char *cc9_exitstr(int); cc9_exit_common(cc9_exitstr(rc)); }
}

/* Shared process-exit epilogue — the ONLY correct way off the process.
 * exit() (n9libc.c) must come through here too: it used to n9_exits()
 * directly, which skipped cc9_kill_threads — any program with live worker
 * threads (e.g. nvim's poll-layer stdin readers) leaked them as orphans
 * still blocked in pread on fd 0, where they STEAL the parent shell's
 * input after exit (Plan 9 doesn't reparent orphans). */
void
cc9_exit_common(const char *status)
{
	{ extern void cc9_fmap_flush_all(void) __attribute__((weak)); if(cc9_fmap_flush_all) cc9_fmap_flush_all(); }   /* writable file mappings go back to their files */
	/* Concurrent/recursive exit guard: two threads calling exit() at once both used
	 * to drain the LIFO + fini_array (handlers run twice, dtors double-execute), and
	 * exit() from INSIDE a fini handler re-entered and restarted the loop. Let only
	 * the FIRST entrant drain; a later or recursive one just terminates its proc. */
	static int exit_lock = 1;
	static int exited = 0;
	static unsigned long exit_pid = 0;
	extern unsigned cc9_tos_pid(void) __attribute__((weak));
	n9_semacquire(&exit_lock, 1);
	if (exited) {
		unsigned long me = cc9_tos_pid ? cc9_tos_pid() : 0;
		int recursive = !cc9_tos_pid || me == exit_pid;   /* no threads -> only recursion possible */
		n9_semrelease(&exit_lock, 1);
		/* RECURSIVE exit() (SAME thread, from inside a handler) abandons the outer
		 * drain, so reap workers here. A CONCURRENT exit() (a DIFFERENT thread) must
		 * NOT reap — cc9_kill_threads would kill the first entrant mid-drain (its
		 * finalizers skipped, any pthread_join on it hung forever). Just terminate this
		 * proc and let the drainer finish + reap. */
		if (recursive) { extern void cc9_kill_threads(void) __attribute__((weak)); if (cc9_kill_threads) cc9_kill_threads(); }
		n9_exits(status);
	}
	exited = 1;
	exit_pid = cc9_tos_pid ? cc9_tos_pid() : 0;
	n9_semrelease(&exit_lock, 1);
	{ extern void cc9_prof_dump(void); cc9_prof_dump(); }   /* CC9_PROF: flush samples before we go */
	/* Run atexit/__cxa_atexit handlers LIFO, RE-READING atexit_n each step so a
	 * handler that registers a new one (e.g. a thread_local/static object whose
	 * destructor constructs another) has it run NEXT — [basic.start.term]: an
	 * object whose construction completes later is destroyed first. Decrement
	 * before calling so the new registration appends past the current entry. */
	/* CC9_EXIT_TRACE: print each handler's address before it runs (map with
	 * nm) — the last line printed names the one that wedged. */
	int extrace = 0;
	{ extern char *getenv(const char *); extrace = getenv("CC9_EXIT_TRACE") != 0; }
	for (;;) {
		/* Pop + COPY the entry out under atexit_lock: a still-running non-exiting
		 * thread calling atexit() during the drain would realloc (free) atexit_tab
		 * under us -> use-after-free. Re-reading atexit_n each pass keeps the LIFO
		 * "handler that registers a new one runs it next" semantics. */
		n9_semacquire(&atexit_lock, 1);
		if (atexit_n <= 0) { n9_semrelease(&atexit_lock, 1); break; }
		struct atexit_ent e = atexit_tab[--atexit_n];
		n9_semrelease(&atexit_lock, 1);
		if (extrace) {
			char b[32]; int k = 0;
			b[k++]='a'; b[k++]='t'; b[k++]='x'; b[k++]=' ';
			unsigned long v = (unsigned long)e.fn;
			for (int s = 60; s >= 0; s -= 4) b[k++] = "0123456789abcdef"[(v>>s)&0xf];
			b[k++]='\n';
			extern long n9_pwrite(int, const void *, long, long long);
			n9_pwrite(2, b, k, -1);
		}
		e.fn(e.arg);   /* OUTSIDE the lock — the handler may register a new atexit */
	}
	if (extrace) { extern long n9_pwrite(int, const void *, long, long long); n9_pwrite(2, "atx done\n", 9, -1); }
	for (cc9_fn *p = __fini_array_end; p > __fini_array_start; )
		(*--p)();
	if (extrace) { extern long n9_pwrite(int, const void *, long, long long); n9_pwrite(2, "fini done\n", 10, -1); }
	/* Kill any surviving rfork(RFMEM) worker threads before exiting. Plan 9 does
	 * not reparent orphans, so a thread that outlives main (or is mid-teardown)
	 * would leak as a stuck proc and can post a note that kills the parent shell.
	 * Weak: a thread-free program links a no-op. */
	/* Flush first: the drain threads about to be killed are the only thing that
	 * moves ring-buffered writes to the fd, and exit() never closes fds. Killing
	 * them first silently drops output the caller was told had been written. */
	{ extern void cc9_poll_flush_all(void) __attribute__((weak)); if (cc9_poll_flush_all) cc9_poll_flush_all(); }
	if (extrace) { extern long n9_pwrite(int, const void *, long, long long); n9_pwrite(2, "flush done\n", 11, -1); }
	{ extern void cc9_net_exit(void) __attribute__((weak)); if (cc9_net_exit) cc9_net_exit(); }   /* threads stuck in /net */
	{ extern void cc9_kill_threads(void) __attribute__((weak)); if (cc9_kill_threads) cc9_kill_threads(); }
	if (extrace) { extern long n9_pwrite(int, const void *, long, long long); n9_pwrite(2, "kill done\n", 10, -1); }
	n9_exits(status);
}

/* main() runs on this BSS stack, NOT the kernel-provided per-process stack.
 * rfork(RFMEM) threads share data/bss/heap but each process keeps its OWN stack
 * (same vaddr, different memory), so a captured-by-reference local would not be
 * visible across threads unless it lives in a shared segment. BSS is shared, so
 * putting main's stack here makes the ubiquitous `std::thread([&]{...})` pattern
 * work. Thread stacks are heap-allocated (also shared). */
/* clang -cc1 recurses deeply (AST/type canonicalization, codegen); an 8 MiB
 * stack overflows on non-trivial C++. In a dedicated NOLOAD section so lld keeps
 * it NOBITS — otherwise lld file-backs this huge array (p_filesz == p_memsz) and
 * the a.out balloons by the full stack size. NOLOAD ⇒ zero file bytes; the kernel
 * zero-fills it as bss, demand-paged, so the size is virtual until touched. */
#ifndef CC9_STACK_BYTES
#define CC9_STACK_BYTES 268435456
#endif
#define CC9_STR2(x) #x
#define CC9_STR(x) CC9_STR2(x)
/* NOBITS .cc9stack so crt0.o carries NO file bytes for the (up to 1 GB) stack —
 * a C `char[N]` in a named section is emitted PROGBITS (N zero bytes on disk),
 * ballooning the object + the archive. Declare it as an @nobits section with
 * `.zero` (reserves space, emits nothing). */
__asm__(".section .cc9stack,\"aw\",@nobits\n"
        ".globl __cc9_main_stack\n"
        ".p2align 4\n"
        "__cc9_main_stack:\n"
        ".zero " CC9_STR(CC9_STACK_BYTES) "\n"
        ".size __cc9_main_stack, " CC9_STR(CC9_STACK_BYTES) "\n"
        ".text\n");
extern char __cc9_main_stack[];

/* The kernel-provided entry stack (argc + the NULL-terminated argv pointer array
 * live here). _start saves SP before switching to __cc9_main_stack; __cc9_run
 * parses argv from it. */
unsigned long __cc9_ksp = 0;

/* Plan 9 per-process Top-Of-Stack page. The kernel passes its address in AX at
 * _start (saved there); libc's name for it is `_tos`. It carries the pid and the
 * process cycle counters — the native source for getpid()/clock(), with no
 * syscall. _tos sits 72 bytes below USTKTOP (0x7ffffffff000) and is exactly 72
 * bytes; an rfork(RFMEM) thread reading it gets ITS OWN Tos (own pid/cycles).
 *
 * Offsets are NOT computed from a portable mirror of <tos.h> — Plan 9 amd64 is
 * non-LP64 and the kernel's prof-header padding doesn't match what clang would lay
 * out, so the leading prof block is treated as opaque bytes. The tail offsets here
 * were verified by dumping _tos on the target (cirno): cyclefreq@40, pcycles@56,
 * pid@64 — cyclefreq read back as the 1.5 GHz CPU clock and pid as the live pid. */
typedef struct {
	unsigned long long _prof[5];    /* opaque prof header: 40 bytes, unused */
	unsigned long long cyclefreq;   /* @40: cycle-clock Hz, 0 if the machine has none */
	long long kcycles;              /* @48: cycles spent in kernel */
	long long pcycles;              /* @56: cycles spent in process (kernel+user) */
	unsigned pid;                   /* @64 */
	unsigned clock;                 /* @68 */
} Cc9Tos;
void *__cc9_tos = 0;   /* = AX at _start: the Plan 9 _tos pointer */
unsigned          cc9_tos_pid(void)       { Cc9Tos *t = __cc9_tos; return t ? t->pid : 0; }
long long         cc9_tos_pcycles(void)   { Cc9Tos *t = __cc9_tos; return t ? t->pcycles : 0; }
unsigned long long cc9_tos_cyclefreq(void){ Cc9Tos *t = __cc9_tos; return t ? t->cyclefreq : 0; }

#ifdef CC9_STAGE_MARK
char cc9_Ymsg[] = "<STG:Y>";   /* written by _start before any stack switch (raw syscall) */
#endif
#ifdef __aarch64__
/* arm64 entry: R0 = _tos, SP -> argc, argv[] (trap.c:/^execregs). */
__attribute__((naked, used)) void _start(void)
{
	__asm__ volatile(
		"adrp x9, __cc9_tos\n\t"
		"str x0, [x9, :lo12:__cc9_tos]\n\t"
		"mov x10, sp\n\t"
		"adrp x9, __cc9_ksp\n\t"
		"str x10, [x9, :lo12:__cc9_ksp]\n\t"
		"adrp x9, __cc9_main_stack\n\t"
		"add x9, x9, :lo12:__cc9_main_stack\n\t"
		"mov x10, #" CC9_STR(CC9_STACK_BYTES) "\n\t"
		"add x9, x9, x10\n\t"
		"and x9, x9, #-16\n\t"
		"mov sp, x9\n\t"
		"mov x29, #0\n\t"
		"mov x30, #0\n\t"
		"bl __cc9_run\n\t"
		"1: b 1b");
}
#else
__attribute__((naked, used)) void _start(void)
{
	__asm__ volatile(
		/* AX holds the Plan 9 _tos pointer at entry — save it before anything
		 * (the STAGE block below clobbers rax). */
		"movq %rax, __cc9_tos(%rip)\n\t"
#ifdef CC9_STAGE_MARK
		/* raw pwrite("<STG:Y>", fd 2) on the kernel entry stack (valid here), to prove
		 * _start actually runs. rsp is restored (net +/-48) before saving __cc9_ksp. */
		"subq $48, %rsp\n\t"
		"movl $2, 8(%rsp)\n\t"
		"leaq cc9_Ymsg(%rip), %rax\n\t"
		"movq %rax, 16(%rsp)\n\t"
		"movl $7, 24(%rsp)\n\t"
		"movq $-1, 32(%rsp)\n\t"
		"movq $51, %rbp\n\t"
		"syscall\n\t"
		"addq $48, %rsp\n\t"
#endif
		"movq %rsp, __cc9_ksp(%rip)\n\t"
		"leaq __cc9_main_stack(%rip), %rsp\n\t"
		"addq $" CC9_STR(CC9_STACK_BYTES) ", %rsp\n\t"   /* top of the stack */
		"andq $-16, %rsp\n\t"
		"call __cc9_run\n\t"
		/* __cc9_run never returns (n9_exits); spin rather than execute the
		 * privileged HLT if it somehow does. */
		"1: jmp 1b");
}

#endif

/* ---- CC9_PROF=<path>: sampling profiler ------------------------------------
 * Set CC9_PROF and every thread arms a periodic alarm (CC9_PROF_MS, default 5ms);
 * each note records the interrupted USERSPACE pc. Dump with cc9_prof_dump() (run
 * from exit) and symbolize on the host with `nm -n` + bisect.
 * ponytail: flat pc buffer, no stacks — tells you WHERE, not WHO called. Walk
 * Ureg.bp (f[26]) if callers are ever needed. */
extern char *getenv(const char *);
extern long n9_alarm(unsigned long);
extern long n9_create(const char *, int, unsigned int);
extern long n9_close(int);

#define PROF_MAX 400000
static unsigned long prof_buf[PROF_MAX];
static int prof_n;
static int prof_on = -1;          /* -1 unchecked, 0 off, 1 on */
static unsigned long prof_ms = 5;

static int prof_check(void){
	if(prof_on < 0){
		char *e = getenv("CC9_PROF");
		if(e){
			char *m = getenv("CC9_PROF_MS");
			if(m){ unsigned long v = 0; for(int i=0; m[i] >= '0' && m[i] <= '9'; i++) v = v*10 + (m[i]-'0'); if(v) prof_ms = v; }
			prof_on = 1;
		} else prof_on = 0;
	}
	return prof_on;
}

/* Called from the note handler. Returns 1 if we consumed the alarm. */
int cc9_prof_sample(unsigned long pc){
	if(!prof_check()) return 0;
	int i = __sync_fetch_and_add(&prof_n, 1);
	if(i < PROF_MAX) prof_buf[i] = pc;
	n9_alarm(prof_ms);              /* re-arm: keep sampling */
	return 1;
}

/* Each thread must arm its own alarm — Plan 9 alarms are per-proc and cc9 threads
 * ARE procs (rfork). Called from main and from the pthread trampoline. */
void cc9_prof_arm(void){
	if(prof_check()) n9_alarm(prof_ms);
}

void cc9_prof_dump(void){
	if(!prof_check()) return;
	char *path = getenv("CC9_PROF");
	if(!path) return;
	int fd = (int)n9_create(path, 1 /*OWRITE*/, 0666);
	if(fd < 0) return;
	int n = prof_n; if(n > PROF_MAX) n = PROF_MAX;
	for(int i = 0; i < n; i++){
		unsigned long v = prof_buf[i];
		char b[20]; int k = 0;
		for(int j = 15; j >= 0; j--){ int d = (v>>(j*4)) & 0xf; if(k || d || j == 0) b[k++] = d < 10 ? '0'+d : 'a'+d-10; }
		b[k++] = '\n';
		n9_pwrite(fd, b, k, -1);
	}
	n9_close(fd);
}
