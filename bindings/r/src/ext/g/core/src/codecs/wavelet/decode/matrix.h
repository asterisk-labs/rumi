// The matrix that a list of rotations makes. tile_header.c calls it for the
// matrices of a tile, and the encoder for the same ones before it uses them, so
// both have the same integers.

#ifndef GEOZL_WAVELET_DECODE_MATRIX_H
#define GEOZL_WAVELET_DECODE_MATRIX_H

#include "tile.h"

#define WV_ANGLE_BITS 11 // the finest angle is 2^-11 quarter turns

// Fills matrix[component][band], in 2^-14, for the first components rows
void wv_build_matrix(int32_t (*matrix)[WV_MAX_BANDS],
                     const wv_rotations *rotations, int bands, int components);

#endif // GEOZL_WAVELET_DECODE_MATRIX_H
