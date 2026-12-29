// Decodes a tensor, group by group and tile by tile. wavelet_decode, at the
// end, does it in two passes. In the first one every pixel gets a value, also
// those without data, because later groups are predicted from it. The second
// one reads the masks, which the first one skips, and puts a 0 where there is
// no data. When the header says that another sample has none, all of them move
// at the end, and the 0 becomes that one.
//
// A tile is decoded right where it goes in the tensor. When a pixel fills
// several values, the pixels of the tile are first side by side in its corner,
// and repeat_pixels spreads them from there.

#include "decode_wavelet_kernel.h"

#include "common/endian.h"

#include <string.h>

// How many values of the tensor n pixels fill along an axis, from pixel first
// on. size is the length of the axis.
static int count_values(const wavelet_grid *grid, int axis, int first, int n,
                        int size) {
  return wv_min(wavelet_pixel_start(grid, axis, first + n), size) -
         wavelet_pixel_start(grid, axis, first);
}

// Where the planes of a tile begin in the tensor
static wv_view find_view(uint16_t *dst, const wavelet_layout *layout,
                         const wavelet_grid *grid, wavelet_area area) {
  const size_t row = (size_t)layout->cols, plane = (size_t)layout->rows * row;
  wv_view view = {.stride = row};
  for (int b = 0; b < grid->numPlanes; ++b)
    view.band[b] = dst + grid->planes[b] * plane +
                   (size_t)wavelet_pixel_start(grid, 0, area.row) * row +
                   (size_t)wavelet_pixel_start(grid, 1, area.col);
  return view;
}

// Spreads the pixels of a row, from column first of the grid on, over the
// values they fill. in may be the start of out, so the last pixel goes first
// and none is lost.
static void repeat_row(uint16_t *out, const uint16_t *in,
                       const wavelet_grid *grid, int first, int pixels,
                       int values) {
  const int left = wavelet_pixel_start(grid, 1, first);
  int end = values;
  for (int x = pixels - 1; x >= 0; --x) {
    const int start = wavelet_pixel_start(grid, 1, first + x) - left;
    const uint16_t v = in[x];
    for (int i = start; i < end; ++i)
      out[i] = v;
    end = start;
  }
}

// The same for a plane of a tile, also from the last row to the first
static void repeat_pixels(uint16_t *plane, const wavelet_layout *layout,
                          const wavelet_grid *grid, wavelet_area area) {
  const size_t row = (size_t)layout->cols;
  const int top = wavelet_pixel_start(grid, 0, area.row);
  const int width = count_values(grid, 1, area.col, area.cols, layout->cols);
  int end = count_values(grid, 0, area.row, area.rows, layout->rows);
  for (int y = area.rows - 1; y >= 0; --y) {
    const int start = wavelet_pixel_start(grid, 0, area.row + y) - top;
    uint16_t *out = plane + (size_t)start * row;
    repeat_row(out, plane + (size_t)y * row, grid, area.col, area.cols, width);
    for (int i = start + 1; i < end; ++i)
      memcpy(plane + (size_t)i * row, out, (size_t)width * sizeof(*out));
    end = start;
  }
}

// A tile whose pixels come as they are, plane after plane
static int copy_stored(const wv_view *view, const wavelet_grid *grid,
                       wavelet_area area, const uint8_t *src, size_t size) {
  if (size != wavelet_stored_size(grid, area))
    return 1;
  for (int b = 0; b < grid->numPlanes; ++b)
    for (int y = 0; y < area.rows; ++y, src += 2 * (size_t)area.cols)
      for (int x = 0; x < area.cols; ++x)
        view->band[b][(size_t)y * view->stride + (size_t)x] =
            geozl_ld_le16(src + 2 * x);
  return 0;
}

// A tile of no bytes, which has no data at all
static void clear_tile(const wv_view *view, const wavelet_grid *grid,
                       wavelet_area area) {
  for (int b = 0; b < grid->numPlanes; ++b)
    for (int y = 0; y < area.rows; ++y)
      memset(view->band[b] + (size_t)y * view->stride, 0,
             (size_t)area.cols * sizeof(uint16_t));
}

// The two passes over a tile. word is the one that the payload has for it, and
// src its bytes. Both return nonzero when it is damaged.
typedef int tile_pass(uint16_t *dst, const wavelet_layout *layout, int group,
                      int tile, uint32_t word, const uint8_t *src,
                      void *scratch);

static int read_tile(uint16_t *dst, const wavelet_layout *layout, int group,
                     int tile, uint32_t word, const uint8_t *src,
                     void *scratch) {
  const wavelet_grid *grid = &layout->grid[group];
  const wavelet_area area = wavelet_tile_area(grid, tile);
  const wv_view view = find_view(dst, layout, grid, area);
  const size_t size = word & ~WAVELET_STORED_FLAG;
  int damaged = 0;
  if (word == 0) {
    clear_tile(&view, grid, area);
  } else if (word & WAVELET_STORED_FLAG) {
    damaged = copy_stored(&view, grid, area, src, size);
  } else {
    wv_ref ref[WV_MAX_REFS];
    const int refs = wavelet_refs(ref, layout, group, dst, area);
    damaged = wv_decode(&view, grid->numPlanes, area.rows, area.cols, ref, refs,
                        src, size, scratch) != WV_OK;
  }
  for (int b = 0; b < grid->numPlanes && !damaged && grid->repeat > 1; ++b)
    repeat_pixels(view.band[b], layout, grid, area);
  return damaged;
}

// Puts a 0 in every value of the pixels of a plane that hole says
static void clear_holes(uint16_t *plane, const uint8_t *hole,
                        const wavelet_layout *layout, const wavelet_grid *grid,
                        wavelet_area area) {
  int row = 0;
  for (int y = 0; y < area.rows; ++y, hole += area.cols) {
    const int below = count_values(grid, 0, area.row, y + 1, layout->rows);
    for (; row < below; ++row, plane += layout->cols) {
      if (grid->repeat == 1) {
        for (int x = 0; x < area.cols; ++x)
          plane[x] = (uint16_t)(plane[x] & (hole[x] - 1)); // 0 or all the bits
        continue;
      }
      for (int x = 0, col = 0; x < area.cols; ++x) {
        const int right = count_values(grid, 1, area.col, x + 1, layout->cols);
        for (; col < right; ++col)
          plane[col] = hole[x] ? 0 : plane[col];
      }
    }
  }
}

static int clear_tile_holes(uint16_t *dst, const wavelet_layout *layout,
                            int group, int tile, uint32_t word,
                            const uint8_t *src, void *scratch) {
  const wavelet_grid *grid = &layout->grid[group];
  const wavelet_area area = wavelet_tile_area(grid, tile);
  const wv_view view = find_view(dst, layout, grid, area);
  uint8_t *hole = scratch;
  int some = 0;
  if (word == 0 || (word & WAVELET_STORED_FLAG))
    return 0; // their pixels already have the zeros
  if (wv_holes(hole, &some, grid->numPlanes, area.rows, area.cols,
               wavelet_count_refs(layout, group), src, word) != WV_OK)
    return 1;
  for (int b = 0; b < grid->numPlanes && some; ++b)
    clear_holes(view.band[b],
                hole + (size_t)b * (size_t)area.rows * (size_t)area.cols,
                layout, grid, area);
  return 0;
}

// Takes the tiles of a group through a pass. src has their words and then the
// tiles.
static int run_tiles(tile_pass *pass, uint16_t *dst,
                     const wavelet_layout *layout, int group,
                     const uint8_t *src, void *scratch) {
  const int tiles = layout->grid[group].tileRows * layout->grid[group].tileCols;
  const uint8_t *bytes = src + 4 * (size_t)tiles;
  for (int i = 0; i < tiles; ++i) {
    const uint32_t word = geozl_ld_le32(src + 4 * (size_t)i);
    if (pass(dst, layout, group, i, word, bytes, scratch) != 0)
      return 1;
    bytes += word & ~WAVELET_STORED_FLAG;
  }
  return 0;
}

// The groups to decode, the wanted ones and all that predict them, also through
// others. A group is only predicted by earlier ones, so one pass from the last
// one finds them.
static unsigned find_needed(const wavelet_layout *layout, unsigned want) {
  unsigned needed = want;
  for (int i = layout->numGroups - 1; i > 0; --i)
    for (int k = 0; k < i && (needed >> i & 1); ++k)
      needed |= (unsigned)wavelet_predicts(layout, k, i) << k;
  return needed;
}

static void clear_group(uint16_t *dst, const wavelet_layout *layout,
                        const wavelet_grid *grid) {
  const size_t plane = (size_t)layout->rows * (size_t)layout->cols;
  for (int b = 0; b < grid->numPlanes; ++b)
    memset(dst + grid->planes[b] * plane, 0, plane * sizeof(*dst));
}

// What the group that needs most takes for a tile. The first tile of a group is
// its largest one.
static size_t count_scratch(const wavelet_layout *layout) {
  size_t most = 0;
  for (int i = 0; i < layout->numGroups; ++i) {
    const wavelet_grid *grid = &layout->grid[i];
    const wavelet_area area = wavelet_tile_area(grid, 0);
    most = wv_max_size(most,
                       wv_decode_work(grid->numPlanes, area.rows, area.cols));
  }
  return most;
}

int wavelet_open(size_t shape[3], size_t *scratch, const uint8_t *header,
                 size_t headerSize, const uint8_t *src, size_t size) {
  wavelet_layout layout;
  size_t at[WAVELET_MAX_GROUPS];
  if (wavelet_layout_read(&layout, header, headerSize) != 0 ||
      wavelet_find_tiles(at, &layout, src, size) != 0)
    return 1;
  shape[0] = (size_t)layout.planes;
  shape[1] = (size_t)layout.rows;
  shape[2] = (size_t)layout.cols;
  *scratch = count_scratch(&layout);
  return 0;
}

int wavelet_decode(uint16_t *dst, const uint8_t *header, size_t headerSize,
                   const uint8_t *src, size_t size, unsigned want,
                   void *scratch) {
  wavelet_layout layout;
  size_t at[WAVELET_MAX_GROUPS];
  if (wavelet_layout_read(&layout, header, headerSize) != 0 ||
      wavelet_find_tiles(at, &layout, src, size) != 0)
    return 1;
  const unsigned needed = find_needed(&layout, want);
  for (int i = 0; i < layout.numGroups; ++i)
    if ((needed >> i & 1) &&
        run_tiles(read_tile, dst, &layout, i, src + at[i], scratch) != 0)
      return 1;
  // Nothing is predicted any more, so the holes may get their zeros, and the
  // groups that nobody asked for are not needed.
  for (int i = 0; i < layout.numGroups; ++i) {
    if (!(want >> i & 1))
      clear_group(dst, &layout, &layout.grid[i]);
    else if (run_tiles(clear_tile_holes, dst, &layout, i, src + at[i],
                       scratch) != 0)
      return 1;
  }
  if (!wavelet_is_plain(&layout)) {
    const size_t count =
        (size_t)layout.planes * (size_t)layout.rows * (size_t)layout.cols;
    const uint16_t nodata = layout.nodata, last = layout.last;
    for (size_t i = 0; i < count; ++i) // one past the last would wrap
      dst[i] = (uint16_t)((dst[i] < last ? dst[i] : last) + nodata);
  }
  return 0;
}
