// Small dense algebra, and matrices times planes of samples.
//
// A matrix of rows x cols is an array with one row after the other. Planes are
// arrays of floats that stand stride floats apart.

#ifndef GEOZL_WAVELET_ENCODE_ALGEBRA_H
#define GEOZL_WAVELET_ENCODE_ALGEBRA_H

#include <stddef.h>

// The eigenvectors of a symmetric n x n matrix, n up to 128. Row r of vector is
// the one of value[r], and the values go from the largest one down. a is lost.
void wve_eigen(double *vector, double *value, double *a, int n);

// Solves a x = b for m right sides, where a is n x n, symmetric and positive
// definite. b is m x n, a right side in every row, and gets the solutions. a is
// lost. Returns 0 when a is not definite, and then b stays as it was.
int wve_solve(double *a, double *b, int n, int m);

// The matrix that makes components of the bands when the decoder makes bands of
// the components with the transpose of s, both components x bands. It is the
// inverse in the sense of least squares, (S S')^-1 S. The rows of s are those
// of a rotation but for their rounding, so there always is one.
void wve_analysis(double *analysis, const double *s, int components, int bands);

// Mixes planes of n samples, out[c] = the sum over b of a[c][b] in[b], for a of
// components x bands
void wve_apply(float *out, size_t outStride, const double *a, int components,
               int bands, const float *in, size_t inStride, size_t n);

// The sums of the products of every two of some planes of n samples, a matrix
// of planes x planes
void wve_gram(double *sum, const float *x, size_t stride, int planes, size_t n);

#endif // GEOZL_WAVELET_ENCODE_ALGEBRA_H
