// What the reader and the writer of the holes share. A hole is a pixel without
// data. A tile has a bit for every pixel and band, 1 for a hole, and they are
// coded without loss before the levels. mask.c reads them and encode/mask.c
// writes them.
//
// The pixels go line after line. A line is a row, or a column when the writer
// finds that shorter. A binary arithmetic coder takes a bit with a share that
// comes from how often its context had a one before. The context is made of the
// pixels around, of the band before, and of the distance to an edge that the
// lines above predict, because the border of an image is often a straight line.

#ifndef GEOZL_WAVELET_DECODE_MASK_H
#define GEOZL_WAVELET_DECODE_MASK_H

#include "tile.h"

#include <string.h>

#define WV_MASK_HISTORY 48 // lines that the prediction of an edge looks back
#define WV_MASK_EDGES 8    // a line with more edges predicts none
// 7 pixels around, distance to a predicted edge, the band before
#define WV_MASK_CONTEXTS (128 * 8 * 3)

// The key of a pixel is what its context has before its own line is read. Bits
// 0 to 4 are pixels above, and these are the first bits of the rest.
#define WV_KEY_EDGE 5   // distance to a predicted edge, 1 to 4, or 0 far away
#define WV_KEY_BAND 8   // the band before, 2 for a hole and 1 beside one
#define WV_KEY_KNOWN 10 // a hole in every band, which takes no bit

// How often a context had a zero and a one
typedef struct {
  uint32_t n[2];
} wv_mask_counts;

// How a tile is cut in lines. They are columns when across is set.
typedef struct {
  int lines, length, across;
} wv_mask_layout;

// The edges of the last lines. Line y is at y modulo WV_MASK_HISTORY.
typedef struct {
  int count[WV_MASK_HISTORY];
  int16_t edge[WV_MASK_HISTORY][WV_MASK_EDGES]; // pixels
  int alike; // how many of the last lines have as many edges as the last one
} wv_mask_history;

// A line, with zeros behind it because the contexts look past its end
typedef uint8_t wv_mask_line[WV_MAX_TILE_SIDE + 8];

// The share of a one, in 2^-16. Both values begin as if they had come 3/8 of a
// time, and no share is 0.
static inline uint32_t wv_mask_share(const wv_mask_counts *counts) {
  const uint32_t all = 16 * (counts->n[0] + counts->n[1]) + 12;
  const uint32_t share =
      (uint32_t)(((uint64_t)(16 * counts->n[1] + 6) << 16) / all);
  return share < 1 ? 1 : share;
}

// Counts n pixels equal to bit. The halves let a context forget.
static inline void wv_mask_count(wv_mask_counts *counts, int bit, uint32_t n) {
  counts->n[bit] += n;
  if (counts->n[0] + counts->n[1] > 65535) {
    counts->n[0] = (counts->n[0] + 1) / 2;
    counts->n[1] = (counts->n[1] + 1) / 2;
  }
}

// How many pixels equal to bit can come in a row, all with the same share. It
// is at least one, and never more than it takes to halve the counts, so
// wv_mask_count may take them all at once.
//
// In such a row only the count of bit grows, and with it the divisor all of
// wv_mask_share. The other value keeps its part, and its share is part / all.
// Among zeros the share of a one is that, rounded down, so it stays until all
// is over part / share. Among ones it is the share of a zero that is rounded
// up, so it stays while part / all is over that share less one.
static inline uint32_t wv_mask_stretch(const wv_mask_counts *counts, int bit,
                                       uint32_t share) {
  const uint32_t total = counts->n[0] + counts->n[1], most = 65536 - total;
  const uint32_t other = bit ? 65536 - share : share;
  const uint64_t part = (uint64_t)(16 * counts->n[!bit] + 6) << 16;
  uint64_t all;
  if (other == 1) // as small as it gets
    return most;
  all = bit ? (part - 1) / (other - 1) : part / other;
  all = (all - 12) / 16 - total + 1;
  return all < most ? (uint32_t)all : most;
}

// Returns the first pixel after x that has another key.
static inline int wv_mask_same_until(const uint16_t *key, int x, int length) {
  const uint64_t all = key[x] * UINT64_C(0x0001000100010001);
  uint64_t four = all;
  int i = x + 1;
  for (; i + 4 <= length; i += 4) {
    memcpy(&four, key + i, 8);
    if (four != all)
      break;
  }
  while (i < length && key[i] == key[x])
    ++i;
  return i;
}

// The counts for a pixel. left and left2 are the two before it in its line.
static inline wv_mask_counts *wv_mask_context(wv_mask_counts *all, unsigned key,
                                              int left, int left2) {
  const unsigned around =
      (unsigned)left | (key & 31) << 1 | (unsigned)left2 << 6;
  const unsigned edge = key >> WV_KEY_EDGE & 7, band = key >> WV_KEY_BAND & 3;
  return all + (around * 8 + edge) * 3 + band;
}

// Adds an edge at pixel x to line y, which had n of them.
static inline void wv_mask_note_edge(wv_mask_history *history, int y, int *n,
                                     int x) {
  if (*n < WV_MASK_EDGES)
    history->edge[y % WV_MASK_HISTORY][*n] = (int16_t)x;
  ++*n;
}

// The keys of a line. wv_mask_mark_above sets them and has to go first, the
// other two add their bits.

// up and up2 are the two lines before.
void wv_mask_mark_above(uint16_t *restrict key, const uint8_t *restrict up,
                        const uint8_t *restrict up2, int length);

// Marks the pixels from two before to one after every edge that is predicted
// for line y. Where two of these ranges meet, the pixels are of the first one.
void wv_mask_mark_edges(uint16_t *key, const wv_mask_history *history, int y,
                        int length);

// known has the holes of all the bands on this line. side points at the lines
// above, at and below it in the last band that had a plane of its own, or it is
// NULL.
void wv_mask_mark_bands(uint16_t *key, const uint8_t *known,
                        const uint8_t *const *side, int length);

// Closes line y, which has that many edges.
void wv_mask_end_line(wv_mask_history *history, int y, int edges);

// Copies line y of a plane, or zeros when there is no such line.
void wv_mask_get_line(uint8_t *out, const uint8_t *plane,
                      const wv_mask_layout *layout, int y);

// Line y of common, the plane with the holes of all the bands, goes to known.
// The one of before, the last band with a plane of its own or NULL, goes to
// side without them.
void wv_mask_next_lines(uint8_t *known, uint8_t *side, const uint8_t *common,
                        const uint8_t *before, const wv_mask_layout *layout,
                        int y);

#endif // GEOZL_WAVELET_DECODE_MASK_H
