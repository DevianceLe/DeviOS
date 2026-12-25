/* DeviOS: musl's arch/x86_64/bits/float.h for the OS's C compiler, which
 * builds musl and its programs with -mlong-double-64: long double is IEEE double
 * (size 8, SSE), not the 80-bit x87 format.  The LDBL_* values are therefore double's,
 * the same as musl's arch/arm/bits/float.h; musl's generic code has the
 * LDBL_MANT_DIG == DBL_MANT_DIG paths for this.  Copied over the extracted tree by
 * ports/musl/musl.dv. */
#ifdef __FLT_EVAL_METHOD__
#define FLT_EVAL_METHOD __FLT_EVAL_METHOD__
#else
#define FLT_EVAL_METHOD 0
#endif

#define LDBL_TRUE_MIN 4.94065645841246544177e-324L
#define LDBL_MIN 2.22507385850720138309e-308L
#define LDBL_MAX 1.79769313486231570815e+308L
#define LDBL_EPSILON 2.22044604925031308085e-16L

#define LDBL_MANT_DIG 53
#define LDBL_MIN_EXP (-1021)
#define LDBL_MAX_EXP 1024

#define LDBL_DIG 15
#define LDBL_MIN_10_EXP (-307)
#define LDBL_MAX_10_EXP 308

#define DECIMAL_DIG 17
