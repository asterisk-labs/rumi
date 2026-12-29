#ifndef GEOZL_QUANT_LINEAR_PARAMS_H
#define GEOZL_QUANT_LINEAR_PARAMS_H

// Clamp reconstruction at zero when the input has no negative samples.
#define QUANT_LINEAR_FLAG_NONNEGATIVE 1u

#define QUANT_LINEAR_FLAGS_KNOWN QUANT_LINEAR_FLAG_NONNEGATIVE

typedef struct {
  unsigned char flags;
  double step;
} quant_linear_params;

// The bound that the caller asks for, |x - y| <= max_error.
typedef struct {
  double max_error;
} quant_linear_spec;

// What a grid needs to know of the samples.
typedef struct {
  double maxAbs; // largest finite magnitude, or 0
  int anyNegative;
} quant_linear_stats;

#endif // GEOZL_QUANT_LINEAR_PARAMS_H
