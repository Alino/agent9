/* fma.c: fma() for the amd64 libm (built into libcc9m.a by host/build-libm.sh).
 *
 * openlibm's s_fma.c (FreeBSD's) is compiled with its function renamed
 * cc9_ol_fma, and this is the fma programs get. It corrects one result: when
 * x*y and z cancel in their leading parts and what is left is too small for a
 * double, s_fma.c returns (+0) + (the remainder, rounded to -0), which is +0.
 * IEEE 754 wants the sign of the exact result, so a negative remainder gives
 * -0 (CPython's test_math.test_fma_zero_result). x86-64 has no fused
 * multiply-add in its base instruction set; the arm64 build uses the hardware
 * instruction (arm64/cstubs.c) and has no use for this file.
 */
double cc9_ol_fma(double, double, double);
double frexp(double, int *);
double ldexp(double, int);

double fma(double x, double y, double z)
{
	double r = cc9_ol_fma(x, y, z);
	if (r != 0 || __builtin_signbit(r) || x == 0 || y == 0 || z == 0
	    || !__builtin_isfinite(x) || !__builtin_isfinite(y) || !__builtin_isfinite(z))
		return r;
	/* A +0 from operands that are all nonzero: either x*y is exactly -z, and
	 * +0 is right, or the result underflowed. The same sum with the exponents
	 * taken out cannot underflow (what is left of a cancellation is at least
	 * 2^-106 of the operands), so its sign is the sign of the exact result. */
	int ex, ey, ez;
	double xm = frexp(x, &ex), ym = frexp(y, &ey), zm = frexp(z, &ez);
	long e = (long)ez - ex - ey;
	if (e < -2 || e > 2)
		return r;	/* no cancellation: s_fma.c took another path */
	double d = cc9_ol_fma(xm, ym, ldexp(zm, (int)e));
	return d < 0 ? -0.0 : r;
}
