#include "algebra.h"
#include "codecs/wavelet/decode/tile.h"

#include <math.h>
#include <string.h>

#define MOST 128    // rows of a matrix
#define CACHED 1024 // samples of a plane that stay in the first cache

// Turns rows p and q of a matrix by an angle
static void turn_rows(double *m, int n, int p, int q, double cosine,
                      double sine) {
  for (int k = 0; k < n; ++k) {
    const double x = m[p * n + k], y = m[q * n + k];
    m[p * n + k] = cosine * x - sine * y;
    m[q * n + k] = sine * x + cosine * y;
  }
}

static void turn_columns(double *m, int n, int p, int q, double cosine,
                         double sine) {
  for (int k = 0; k < n; ++k) {
    const double x = m[k * n + p], y = m[k * n + q];
    m[k * n + p] = cosine * x - sine * y;
    m[k * n + q] = sine * x + cosine * y;
  }
}

// Sorts the values from the largest one down, and the rows with them
static void sort_rows(double *vector, double *value, int n) {
  double row[MOST];
  const size_t bytes = (size_t)n * sizeof(*row);
  for (int i = 0; i < n; ++i) {
    int best = i;
    for (int j = i + 1; j < n; ++j)
      best = value[j] > value[best] ? j : best;
    if (best == i)
      continue;
    const double x = value[i];
    value[i] = value[best];
    value[best] = x;
    memcpy(row, vector + i * n, bytes);
    memcpy(vector + i * n, vector + best * n, bytes);
    memcpy(vector + best * n, row, bytes);
  }
}

// By the method of Jacobi. Every turn of two rows and their columns makes one
// entry out of the diagonal 0, and after a few sweeps over all of them only the
// diagonal is left, with the values.
void wve_eigen(double *vector, double *value, double *a, int n) {
  for (int i = 0; i < n * n; ++i)
    vector[i] = i % (n + 1) == 0;
  for (int sweep = 0; sweep < 40; ++sweep) {
    double outside = 0, diagonal = 0;
    for (int i = 0; i < n; ++i) {
      diagonal += a[i * n + i] * a[i * n + i];
      for (int j = i + 1; j < n; ++j)
        outside += a[i * n + j] * a[i * n + j];
    }
    if (outside <= 1e-28 * diagonal)
      break;
    for (int p = 0; p < n; ++p)
      for (int q = p + 1; q < n; ++q) {
        const double entry = a[p * n + q];
        if (entry == 0)
          continue;
        const double h = (a[q * n + q] - a[p * n + p]) / (2 * entry);
        const double tangent = (h < 0 ? -1 : 1) / (fabs(h) + sqrt(h * h + 1));
        const double cosine = 1 / sqrt(tangent * tangent + 1);
        const double sine = tangent * cosine;
        turn_columns(a, n, p, q, cosine, sine);
        turn_rows(a, n, p, q, cosine, sine);
        turn_rows(vector, n, p, q, cosine, sine);
      }
  }
  for (int i = 0; i < n; ++i)
    value[i] = a[i * n + i];
  sort_rows(vector, value, n);
}

// By Cholesky, a = L L'. L takes the place of a, with the inverse of its
// diagonal.
int wve_solve(double *a, double *b, int n, int m) {
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j <= i; ++j) {
      double s = a[i * n + j];
      for (int k = 0; k < j; ++k)
        s -= a[i * n + k] * a[j * n + k];
      if (j < i)
        a[i * n + j] = s * a[j * n + j];
      else if (!(s > 0))
        return 0;
      else
        a[i * n + i] = 1 / sqrt(s);
    }
  }
  for (int r = 0; r < m; ++r) {
    double *x = b + (size_t)r * (size_t)n;
    for (int i = 0; i < n; ++i) { // L y = b
      double s = x[i];
      for (int k = 0; k < i; ++k)
        s -= a[i * n + k] * x[k];
      x[i] = s * a[i * n + i];
    }
    for (int i = n - 1; i >= 0; --i) { // L' x = y
      const double s = x[i] * a[i * n + i];
      x[i] = s;
      for (int k = 0; k < i; ++k)
        x[k] -= a[i * n + k] * s;
    }
  }
  return 1;
}

void wve_analysis(double *analysis, const double *s, int components,
                  int bands) {
  double products[WV_MAX_BANDS * WV_MAX_BANDS]; // S S'
  double columns[WV_MAX_BANDS * WV_MAX_BANDS];  // of S, one in every row
  for (int i = 0; i < components; ++i) {
    for (int j = 0; j < components; ++j) {
      double sum = 0;
      for (int b = 0; b < bands; ++b)
        sum += s[i * bands + b] * s[j * bands + b];
      products[i * components + j] = sum;
    }
    for (int b = 0; b < bands; ++b)
      columns[b * components + i] = s[i * bands + b];
  }
  wve_solve(products, columns, components, bands);
  for (int i = 0; i < components; ++i)
    for (int b = 0; b < bands; ++b)
      analysis[i * bands + b] = columns[b * components + i];
}

// Two bands at a time, which takes fewer loads and stores
void wve_apply(float *restrict out, size_t outStride, const double *a,
               int components, int bands, const float *restrict in,
               size_t inStride, size_t n) {
  for (size_t at = 0; at < n; at += CACHED) {
    const size_t len = wv_min_size(n - at, CACHED);
    for (int c = 0; c < components; ++c) {
      float *restrict row = out + (size_t)c * outStride + at;
      int b = 0;
      for (size_t i = 0; i < len; ++i)
        row[i] = 0;
      for (; b + 1 < bands; b += 2) {
        const float w = (float)a[c * bands + b];
        const float v = (float)a[c * bands + b + 1];
        const float *restrict x = in + (size_t)b * inStride + at;
        const float *restrict y = x + inStride;
        for (size_t i = 0; i < len; ++i)
          row[i] += w * x[i] + v * y[i];
      }
      if (b < bands) {
        const float w = (float)a[c * bands + b];
        const float *restrict x = in + (size_t)b * inStride + at;
        for (size_t i = 0; i < len; ++i)
          row[i] += w * x[i];
      }
    }
  }
}

// Floats are enough for a block of CACHED samples in 16 lanes, and the blocks
// add up in a double
void wve_gram(double *sum, const float *x, size_t stride, int planes,
              size_t n) {
  memset(sum, 0, (size_t)(planes * planes) * sizeof(*sum));
  for (size_t at = 0; at < n; at += CACHED) {
    const size_t len = wv_min_size(n - at, CACHED);
    for (int i = 0; i < planes; ++i)
      for (int j = i; j < planes; ++j) {
        const float *p = x + (size_t)i * stride + at;
        const float *q = x + (size_t)j * stride + at;
        float lane[16] = {0};
        size_t k = 0;
        double block = 0;
        for (; k + 16 <= len; k += 16)
          for (int l = 0; l < 16; ++l)
            lane[l] += p[k + (size_t)l] * q[k + (size_t)l];
        for (; k < len; ++k)
          block += (double)p[k] * q[k];
        for (int l = 0; l < 16; ++l)
          block += lane[l];
        sum[i * planes + j] += block;
      }
  }
  for (int i = 0; i < planes; ++i)
    for (int j = 0; j < i; ++j)
      sum[i * planes + j] = sum[j * planes + i];
}
