/* C stand-ins for what the cc9 C++ runtime (cxxrt.cpp) provides, for the
 * C-only arm64 build. (The system-call wrappers that used to be here are in
 * runtime/n9wrap.c, for both architectures.) */
void *cc9_thread_invoke(void *(*start)(void *), void *arg) { return start(arg); }

/* fma: the hardware fused multiply-add. openlibm's software s_fma.c returns
 * +0 where IEEE 754 requires -0 (CPython's test_math.test_fma_zero_result).
 * This archive is searched before libcc9m.a, so these win. */
/* Written with the instruction itself: with math-errno on, clang lowers
 * __builtin_fma to a call to fma, i.e. to this function. */
double fma(double a, double b, double c) { double r; __asm__("fmadd %d0, %d1, %d2, %d3" : "=w"(r) : "w"(a), "w"(b), "w"(c)); return r; }
float fmaf(float a, float b, float c) { float r; __asm__("fmadd %s0, %s1, %s2, %s3" : "=w"(r) : "w"(a), "w"(b), "w"(c)); return r; }
long double fmal(long double a, long double b, long double c) { return fma(a, b, c); }
