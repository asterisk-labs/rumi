// Compiles VEC_FILE for every instruction set of the build. The file ends with
// the table of its kernels, X(path), and VEC_PICK in vec.h chooses one of them.
// A new instruction set gets its place here, in vec.h and in a file such as
// vec_x86.h, once common/simd.h knows it. test_wavelet.c and test_simd.py have
// lists of the paths too.

#include "vec.h"

#if VEC_X86
#define ISA sse2
#include VEC_FILE
#undef ISA
#define ISA avx2
#include VEC_FILE
#undef ISA
#endif
#if VEC_NEON
#define ISA neon
#include VEC_FILE
#undef ISA
#endif
#undef VEC_FILE
