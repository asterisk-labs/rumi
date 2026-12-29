// Writes where the tile has no data, one bit for every pixel of every band. It
// is the other side of decode/mask.c, which explains the contexts, and both
// call the functions of decode/mask.h so that they see the same ones.
//
// The holes of the bands look alike, so the mask begins with a plane that is
// not of any band, the common one, with the pixels where all of them have a
// hole. After it every band has a bit that says whether it has more holes, and
// then a plane with those. A plane goes line by line, and an arithmetic coder
// takes few bits for a pixel that is easy to guess from the ones around.
//
// Edges down the tile and edges along it do not cost the same, so all that is
// done twice, with the rows as lines and with the columns, and the shorter one
// is the mask. Its first byte says which one it is.

#include "encoder.h"

#include "codecs/wavelet/decode/mask.h"

#include <stdlib.h>
#include <string.h>

// the arithmetic coder
//
// It holds a range of numbers, from low on. Every bit takes a part of the range
// as large as its probability, and in the end any number of what is left names
// all the bits. When the range gets small the first byte of low is settled, and
// goes out.

typedef struct {
  uint8_t *bytes;
  size_t size, room;
  uint64_t low; // bit 32 is a carry into the bytes before
  uint32_t range;
  int failed; // no memory
} range_encoder;

static void put_byte(range_encoder *e) {
  if (e->size == e->room) {
    const size_t room = 2 * e->room + 4096;
    uint8_t *bytes = realloc(e->bytes, room);
    if (bytes == NULL) {
      e->failed = 1;
      return;
    }
    e->bytes = bytes;
    e->room = room;
  }
  // The carry adds 1 to the bytes before. There is always one that takes it,
  // because the whole number stays under 1.
  for (size_t i = e->size; e->low >> 32 && i-- > 0;)
    if (++e->bytes[i] != 0)
      break;
  e->bytes[e->size++] = (uint8_t)(e->low >> 24);
  e->low = (e->low & 0xffffffu) << 8;
}

// Moves bytes out until the range has 24 bits again
static void renormalize(range_encoder *e) {
  for (; e->range < 1u << 24; e->range <<= 8)
    put_byte(e);
}

// A one takes the low part of the range
static void write_bit(range_encoder *e, wv_mask_counts *c, int bit) {
  const uint32_t part = (e->range >> 16) * wv_mask_share(c);
  e->low += bit ? 0 : part;
  e->range = bit ? part : e->range - part;
  renormalize(e);
  wv_mask_count(c, bit, 1);
}

// The same for n pixels equal to bit that share their counts. The probability
// only changes after some of them, and wv_mask_stretch says after how many.
static void write_run(range_encoder *e, wv_mask_counts *c, int bit,
                      uint32_t n) {
  while (n > 0) {
    const uint32_t share = wv_mask_share(c);
    const uint32_t most = wv_mask_stretch(c, bit, share);
    const uint32_t m = wv_min_u32(n, most);
    for (uint32_t i = 0; i < m; ++i) {
      const uint32_t part = (e->range >> 16) * share;
      e->low += bit ? 0 : part;
      e->range = bit ? part : e->range - part;
      if (e->range < 1u << 24)
        renormalize(e);
    }
    wv_mask_count(c, bit, m);
    n -= m;
  }
}

// Ends with the number of the range that has the fewest bytes. The decoder
// takes zeros past the end.
static void finish(range_encoder *e) {
  for (int k = 24; k >= 0; k -= 8) {
    const uint64_t below = (UINT64_C(1) << k) - 1;
    const uint64_t round = (e->low + below) & ~below;
    if (round < e->low + e->range) {
      e->low = round;
      break;
    }
  }
  for (int i = 0; i < 4; ++i)
    put_byte(e);
  while (e->size > 0 && e->bytes[e->size - 1] == 0)
    --e->size;
}

// the planes

// Writes a line and notes its edges for the next ones, as read_line in
// decode/mask.c. up is the pixel over the first one. Returns how many edges
// there are.
static int write_line(range_encoder *e, wv_mask_counts *all, const uint8_t *row,
                      const uint16_t *key, int up, wv_mask_history *h, int y,
                      int length) {
  int x = 0, edges = 0;
  while (x < length) {
    const int end = wv_mask_same_until(key, x, length);
    if (key[x] >> WV_KEY_KNOWN)
      x = end;
    while (x < end) {
      const int left = x > 0 ? row[x - 1] : up, left2 = x > 1 ? row[x - 2] : 0;
      wv_mask_counts *c = wv_mask_context(all, key[x], left, left2);
      if (left == left2) {
        const int from = x;
        while (x < end && row[x] == left)
          ++x;
        write_run(e, c, left, (uint32_t)(x - from));
        if (x == end)
          break;
      }
      write_bit(e, c, row[x]);
      if (x > 0 && row[x] != row[x - 1])
        wv_mask_note_edge(h, y, &edges, x);
      ++x;
    }
  }
  return edges;
}

// common is the common plane, whose holes a band does not send again, or NULL
// when plane is that one. before is the last band sent, or NULL. Three lines of
// everything are enough, the one before, this one and the next one.
static void write_plane(range_encoder *e, const uint8_t *plane,
                        const uint8_t *common, const uint8_t *before,
                        const wv_mask_layout *layout) {
  wv_mask_counts all[WV_MASK_CONTEXTS] = {{{0}}};
  wv_mask_line rows[3] = {{0}}, known[3], side[3] = {{0}};
  uint16_t key[WV_MAX_TILE_SIDE];
  wv_mask_history h = {{0}, {{0}}, 0};
  if (common != NULL)
    wv_mask_next_lines(known[0], side[0], common, before, layout, 0);
  for (int y = 0; y < layout->lines; ++y) {
    const int now = y % 3, next = (y + 1) % 3, last = (y + 2) % 3;
    const uint8_t *near[3] = {side[last], side[now], side[next]};
    uint8_t *row = rows[now];
    wv_mask_mark_above(key, rows[last], rows[next], layout->length);
    wv_mask_mark_edges(key, &h, y, layout->length);
    wv_mask_get_line(row, plane, layout, y);
    if (common != NULL) {
      wv_mask_next_lines(known[next], side[next], common, before, layout,
                         y + 1);
      wv_mask_mark_bands(key, known[now], before != NULL ? near : NULL,
                         layout->length);
      for (int x = 0; x < layout->length; ++x)
        row[x] &= (uint8_t)!known[now][x];
    }
    wv_mask_end_line(
        &h, y,
        write_line(e, all, row, key, rows[last][0], &h, y, layout->length));
  }
}

// Writes the whole mask with the lines of a layout
static void write_layout(range_encoder *e, const uint8_t *holes, int bands,
                         const uint8_t *common, const wv_mask_layout *layout) {
  const size_t area = (size_t)layout->lines * (size_t)layout->length;
  const uint8_t *before = NULL;
  wv_mask_counts more = {{0}};
  e->range = 0xffffffffu;
  write_plane(e, common, NULL, NULL, layout);
  for (size_t b = 0; b < (size_t)bands && !e->failed; ++b) {
    const uint8_t *plane = holes + b * area;
    const int hasMore = memcmp(plane, common, area) != 0;
    write_bit(e, &more, hasMore);
    if (hasMore) {
      write_plane(e, plane, common, before, layout);
      before = plane;
    }
  }
  finish(e);
}

// The pixels where every band has a hole
static void find_common(uint8_t *common, const uint8_t *holes, int bands,
                        size_t area) {
  memset(common, 1, area);
  for (size_t b = 0; b < (size_t)bands; ++b)
    for (size_t i = 0; i < area; ++i)
      common[i] &= holes[b * area + i];
}

int wve_mask_write(uint8_t *dst, size_t room, size_t *size,
                   const uint8_t *holes, int bands, int rows, int cols) {
  const wv_mask_layout layouts[2] = {{rows, cols, 0}, {cols, rows, 1}};
  const size_t area = (size_t)rows * (size_t)cols;
  range_encoder e[2] = {{0}, {0}};
  uint8_t *common = malloc(area);
  int best, status;
  if (common == NULL)
    return WV_MEMORY;
  find_common(common, holes, bands, area);
  for (int i = 0; i < 2; ++i)
    write_layout(&e[i], holes, bands, common, &layouts[i]);
  best = e[1].size < e[0].size;
  status = e[0].failed || e[1].failed ? WV_MEMORY
           : e[best].size >= room     ? WV_NO_FIT
                                      : WV_OK;
  if (status == WV_OK) {
    *size = 1 + e[best].size;
    dst[0] = (uint8_t)best;
    memcpy(dst + 1, e[best].bytes, e[best].size);
  }
  free(common);
  free(e[0].bytes);
  free(e[1].bytes);
  return status;
}
