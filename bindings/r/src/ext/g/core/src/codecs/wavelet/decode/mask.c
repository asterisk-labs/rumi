// Reads the holes of a tile. mask.h says what they are and how they are coded.
// wv_mask_read, at the end, goes in this order.
//
//   1. The common plane, with the pixels that are a hole in every band
//   2. For every band a bit that says if it has more holes, and then a plane
//      with those
//
// Nearly all the pixels are in long runs with one context, where the share of a
// one seldom changes. So the work goes by runs and not by pixels.

#include "mask.h"

#include <string.h>

// The arithmetic coder. A one takes the low part of the range. After the end of
// the bytes come zeros.
typedef struct {
  const uint8_t *next, *end;
  uint32_t range, code;
} coder;

static uint32_t read_byte(coder *in) {
  return in->next < in->end ? *in->next++ : 0u;
}

static void refill(coder *in) {
  while (in->range < 1u << 24) {
    in->range <<= 8;
    in->code = in->code << 8 | read_byte(in);
  }
}

static coder start_coder(const uint8_t *src, size_t size) {
  coder in = {src, src + size, 0xffffffffu, 0};
  for (int i = 0; i < 4; ++i)
    in.code = in.code << 8 | read_byte(&in);
  return in;
}

static int read_bit(coder *in, wv_mask_counts *counts) {
  const uint32_t low = (in->range >> 16) * wv_mask_share(counts);
  const int bit = in->code < low;
  in->code -= bit ? 0 : low;
  in->range = bit ? low : in->range - low;
  refill(in);
  wv_mask_count(counts, bit, 1);
  return bit;
}

// Reads pixels of one context for as long as they are equal to bit, at most
// most. Returns how many there were. When they are fewer than most, the pixel
// after them has the other value and it was read as well.
static int read_run(coder *in, wv_mask_counts *counts, int bit, int most) {
  int done = 0;
  while (done < most) {
    const uint32_t share = wv_mask_share(counts);
    uint32_t n = wv_mask_stretch(counts, bit, share), i = 0;
    uint32_t range = in->range, code = in->code, low = 0;
    n = wv_min_u32(n, (uint32_t)(most - done));
    for (; i < n; ++i) {
      low = (range >> 16) * share;
      if ((code < low) != bit)
        break;
      code -= bit ? 0 : low;
      range = bit ? low : range - low;
      if (range < 1u << 24) {
        in->range = range;
        in->code = code;
        refill(in);
        range = in->range;
        code = in->code;
      }
    }
    done += (int)i;
    if (i < n) {
      in->code = bit ? code - low : code;
      in->range = bit ? range - low : low;
      refill(in);
      counts->n[bit] += i;
      wv_mask_count(counts, !bit, 1);
      return done;
    }
    in->range = range;
    in->code = code;
    wv_mask_count(counts, bit, i);
  }
  return done;
}

// Where the least squares line through an edge of the last n lines meets line y
static int extrapolate(const wv_mask_history *history, int y, int n, int edge,
                       int length) {
  int64_t sumI = 0, sumII = 0, sumX = 0, sumIX = 0;
  for (int i = 1; i <= n; ++i) {
    const int64_t x = history->edge[(y - i) % WV_MASK_HISTORY][edge];
    sumI += i;
    sumII += (int64_t)i * i;
    sumX += x;
    sumIX += i * x;
  }
  const int64_t divisor = n * sumII - sumI * sumI;
  if (divisor == 0) // a single line
    return history->edge[(y - 1) % WV_MASK_HISTORY][edge];
  const int64_t twice = 2 * (sumX * sumII - sumI * sumIX) + divisor;
  const int64_t x = twice >= 0 ? twice / (2 * divisor) : 0;
  return x < length ? (int)x : length;
}

void wv_mask_mark_edges(uint16_t *key, const wv_mask_history *history, int y,
                        int length) {
  const int count = y > 0 ? history->count[(y - 1) % WV_MASK_HISTORY] : 0;
  int from = 0; // the first pixel that no edge has marked
  if (count > WV_MASK_EDGES)
    return;
  for (int e = 0; e < count; ++e) {
    const int at = extrapolate(history, y, history->alike, e, length);
    for (int x = wv_max(at - 2, from); x <= at + 1 && x < length; ++x)
      key[x] |= (uint16_t)((at - x + 2) << WV_KEY_EDGE);
    from = wv_max(at + 2, from);
  }
}

// The bits of a key are the pixels above it, right of that, left of that, two
// above and two right of the one above. Pixel 0 has none at its left and takes
// the one above it.
void wv_mask_mark_above(uint16_t *restrict key, const uint8_t *restrict up,
                        const uint8_t *restrict up2, int length) {
  key[0] =
      (uint16_t)(up[0] | up[1] << 1 | up[0] << 2 | up2[0] << 3 | up[2] << 4);
  for (int x = 1; x < length; ++x)
    key[x] = (uint16_t)(up[x] | up[x + 1] << 1 | up[x - 1] << 2 | up2[x] << 3 |
                        up[x + 2] << 4);
}

void wv_mask_mark_bands(uint16_t *key, const uint8_t *known,
                        const uint8_t *const *side, int length) {
  for (int x = 0; x < length; ++x) {
    int band = 0;
    if (side != NULL) {
      band = side[0][x] | side[2][x] | side[1][x + 1];
      band |= x > 0 ? side[1][x - 1] : 0;
      band = side[1][x] ? 2 : band;
    }
    key[x] |= (uint16_t)(band << WV_KEY_BAND | known[x] << WV_KEY_KNOWN);
  }
}

// Reads line y from its keys, and its edges go to the history. first stands for
// the pixel before pixel 0. Returns how many edges the line has.
static int read_line(coder *in, wv_mask_counts *all, uint8_t *line,
                     const uint16_t *key, int first, wv_mask_history *history,
                     int y, int length) {
  int x = 0, edges = 0;
  while (x < length) {
    const int end = wv_mask_same_until(key, x, length);
    if (key[x] >> WV_KEY_KNOWN) {
      memset(line + x, 0, (size_t)(end - x));
      x = end;
    }
    while (x < end) {
      const int left = x > 0 ? line[x - 1] : first;
      const int left2 = x > 1 ? line[x - 2] : 0;
      wv_mask_counts *counts = wv_mask_context(all, key[x], left, left2);
      if (left == left2) { // the context stays while the pixels do
        const int n = read_run(in, counts, left, end - x);
        memset(line + x, left, (size_t)n);
        x += n;
        if (x == end)
          break;
        line[x] = (uint8_t)!left;
      } else {
        line[x] = (uint8_t)read_bit(in, counts);
      }
      if (x > 0 && line[x] != line[x - 1])
        wv_mask_note_edge(history, y, &edges, x);
      ++x;
    }
  }
  return edges;
}

void wv_mask_end_line(wv_mask_history *history, int y, int edges) {
  history->count[y % WV_MASK_HISTORY] = edges;
  if (y > 0 && history->count[(y - 1) % WV_MASK_HISTORY] == edges)
    history->alike += history->alike < WV_MASK_HISTORY;
  else
    history->alike = 1;
}

void wv_mask_get_line(uint8_t *out, const uint8_t *plane,
                      const wv_mask_layout *layout, int y) {
  const size_t length = (size_t)layout->length, lines = (size_t)layout->lines;
  memset(out, 0, length + 8);
  if (y >= layout->lines)
    return;
  if (!layout->across)
    memcpy(out, plane + (size_t)y * length, length);
  for (size_t x = 0; x < length && layout->across; ++x)
    out[x] = plane[x * lines + (size_t)y];
}

static void put_line(uint8_t *plane, const uint8_t *in,
                     const wv_mask_layout *layout, int y) {
  const size_t length = (size_t)layout->length, lines = (size_t)layout->lines;
  if (!layout->across)
    memcpy(plane + (size_t)y * length, in, length);
  for (size_t x = 0; x < length && layout->across; ++x)
    plane[x * lines + (size_t)y] = in[x];
}

static void read_common(coder *in, uint8_t *plane,
                        const wv_mask_layout *layout) {
  const int length = layout->length;
  wv_mask_counts all[WV_MASK_CONTEXTS] = {{{0}}};
  wv_mask_line lines[3] = {{0}}; // this one and the two before
  uint16_t key[WV_MAX_TILE_SIDE];
  wv_mask_history history = {{0}, {{0}}, 0};
  for (int y = 0; y < layout->lines; ++y) {
    uint8_t *line = lines[y % 3];
    const uint8_t *up = lines[(y + 2) % 3], *up2 = lines[(y + 1) % 3];
    wv_mask_mark_above(key, up, up2, length);
    wv_mask_mark_edges(key, &history, y, length);
    const int edges = read_line(in, all, line, key, up[0], &history, y, length);
    wv_mask_end_line(&history, y, edges);
    put_line(plane, line, layout, y);
  }
}

void wv_mask_next_lines(uint8_t *known, uint8_t *side, const uint8_t *common,
                        const uint8_t *before, const wv_mask_layout *layout,
                        int y) {
  wv_mask_get_line(known, common, layout, y);
  if (before == NULL)
    return;
  wv_mask_get_line(side, before, layout, y);
  for (int x = 0; x < layout->length; ++x)
    side[x] &= (uint8_t)!known[x];
}

// The holes of a band that has more than the common ones. plane may be the
// common plane itself, because every line is taken before it is written. before
// is the last band that was read here, or NULL.
static void read_band(coder *in, uint8_t *plane, const uint8_t *common,
                      const uint8_t *before, const wv_mask_layout *layout) {
  const int length = layout->length;
  wv_mask_counts all[WV_MASK_CONTEXTS] = {{{0}}};
  // Of every kind this line, the last one and the next one
  wv_mask_line lines[3] = {{0}}, known[3], side[3] = {{0}};
  uint16_t key[WV_MAX_TILE_SIDE];
  wv_mask_history history = {{0}, {{0}}, 0};
  wv_mask_next_lines(known[0], side[0], common, before, layout, 0);
  for (int y = 0; y < layout->lines; ++y) {
    const int now = y % 3, next = (y + 1) % 3, last = (y + 2) % 3;
    const uint8_t *near[3] = {side[last], side[now], side[next]};
    const uint8_t *up = lines[last], *up2 = lines[next];
    uint8_t *line = lines[now], *holes = known[now];
    wv_mask_next_lines(known[next], side[next], common, before, layout, y + 1);
    wv_mask_mark_above(key, up, up2, length);
    wv_mask_mark_edges(key, &history, y, length);
    wv_mask_mark_bands(key, holes, before != NULL ? near : NULL, length);
    const int edges = read_line(in, all, line, key, up[0], &history, y, length);
    wv_mask_end_line(&history, y, edges);
    for (int x = 0; x < length; ++x)
      holes[x] |= line[x];
    put_line(plane, holes, layout, y);
  }
}

int wv_mask_read(uint8_t *hole, int bands, int rows, int cols,
                 const uint8_t *src, size_t size) {
  if (size < 1 || src[0] > 1)
    return WV_CORRUPT;
  const int across = src[0];
  const wv_mask_layout layout = {across ? cols : rows, across ? rows : cols,
                                 across};
  const size_t area = (size_t)rows * (size_t)cols;
  coder in = start_coder(src + 1, size - 1);
  // the common plane waits where the last band goes, which is read last
  uint8_t *common = hole + (size_t)(bands - 1) * area;
  const uint8_t *before = NULL;
  wv_mask_counts more = {{0}};
  read_common(&in, common, &layout);
  for (int b = 0; b < bands; ++b) {
    uint8_t *plane = hole + (size_t)b * area;
    if (read_bit(&in, &more)) {
      read_band(&in, plane, common, before, &layout);
      before = plane;
    } else if (plane != common) {
      memcpy(plane, common, area);
    }
  }
  return WV_OK;
}
