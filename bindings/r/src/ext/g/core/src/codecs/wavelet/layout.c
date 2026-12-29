// Reads and writes the codec header, and finds from it where the tiles are in
// the payload, which pixels each one has and which planes are its references.
// Both sides use it. layout.h says what the fields mean.

#include "layout.h"

#include "common/endian.h"

#include <string.h>

// the codec header

size_t wavelet_layout_write(uint8_t *dst, const wavelet_layout *layout) {
  uint8_t *p = dst;
  *p++ = (uint8_t)layout->planes;
  geozl_st_le32(p, (uint32_t)layout->rows);
  geozl_st_le32(p + 4, (uint32_t)layout->cols);
  p += 8;
  *p++ = (uint8_t)layout->numGroups;
  for (int i = 0; i < layout->numGroups; ++i) {
    const wavelet_grid *grid = &layout->grid[i];
    *p++ = (uint8_t)grid->numPlanes;
    memcpy(p, grid->planes, (size_t)grid->numPlanes);
    p += grid->numPlanes;
    *p++ = (uint8_t)(grid->repeat | grid->offset[0] << 4);
    *p++ = (uint8_t)(grid->offset[1] | grid->anchor[0] << 4 |
                     grid->anchor[1] << 6);
    *p++ = (uint8_t)grid->predictedBy;
    *p++ = (uint8_t)(grid->tileSide / 64);
  }
  if (!wavelet_is_plain(layout)) {
    geozl_st_le16(p, layout->nodata);
    geozl_st_le16(p + 2, layout->last);
    p += 4;
  }
  return (size_t)(p - dst);
}

// Reads one group. seen has a count for every plane of the tensor, how many
// groups before this one have it. Returns the bytes that the group takes, or 0
// when they are damaged.
static size_t read_grid(wavelet_grid *grid, uint8_t *seen, int group,
                        int planes, const uint8_t *src, size_t size) {
  const uint8_t *p = src + 1;
  if (size < 1 || src[0] < 1 || src[0] > WAVELET_MAX_GROUP_PLANES ||
      size < 5 + (size_t)src[0])
    return 0;
  grid->numPlanes = src[0];
  for (int i = 0; i < grid->numPlanes; ++i) {
    grid->planes[i] = *p++;
    if (grid->planes[i] >= planes || seen[grid->planes[i]]++)
      return 0;
  }
  grid->repeat = p[0] & 15;
  grid->offset[0] = p[0] >> 4;
  grid->offset[1] = p[1] & 15;
  grid->anchor[0] = p[1] >> 4 & 3;
  grid->anchor[1] = p[1] >> 6;
  grid->predictedBy = p[2];
  grid->tileSide = 64 * p[3];
  if (grid->repeat < 1 || grid->repeat > WV_MAX_REPEAT ||
      grid->offset[0] >= grid->repeat || grid->offset[1] >= grid->repeat ||
      grid->anchor[0] > 2 || grid->anchor[1] > 2 ||
      grid->predictedBy >> group || grid->tileSide < 64 ||
      grid->tileSide > WV_MAX_TILE_SIDE)
    return 0;
  return 5 + (size_t)grid->numPlanes;
}

int wavelet_layout_read(wavelet_layout *layout, const uint8_t *src,
                        size_t size) {
  uint8_t seen[WAVELET_MAX_PLANES] = {0};
  size_t at = 10;
  int planes = 0;
  memset(layout, 0, sizeof(*layout));
  if (size < at)
    return 1;
  const uint32_t rows = geozl_ld_le32(src + 1), cols = geozl_ld_le32(src + 5);
  if (src[0] < 1 || src[0] > WAVELET_MAX_PLANES || rows < 1 ||
      rows > WAVELET_MAX_EXTENT || cols < 1 || cols > WAVELET_MAX_EXTENT ||
      src[9] < 1 || src[9] > WAVELET_MAX_GROUPS)
    return 1;
  layout->planes = src[0];
  layout->rows = (int)rows;
  layout->cols = (int)cols;
  layout->numGroups = src[9];
  for (int i = 0; i < layout->numGroups; ++i) {
    wavelet_grid *grid = &layout->grid[i];
    const size_t used =
        read_grid(grid, seen, i, layout->planes, src + at, size - at);
    if (used == 0)
      return 1;
    wavelet_grid_finish(grid, layout->rows, layout->cols);
    if (wavelet_count_refs(layout, i) > WV_MAX_REFS)
      return 1;
    at += used;
    planes += grid->numPlanes;
  }
  layout->last = UINT16_MAX;
  if (size - at == 4) {
    layout->nodata = geozl_ld_le16(src + at);
    layout->last = geozl_ld_le16(src + at + 2);
    if (wavelet_is_plain(layout))
      return 1; // it would not be written
    at += 4;
  }
  // no plane is in two groups, so with this sum all of them are in one
  return at != size || planes != layout->planes;
}

int wavelet_find_tiles(size_t at[WAVELET_MAX_GROUPS],
                       const wavelet_layout *layout, const uint8_t *src,
                       size_t size) {
  size_t pos = 0;
  for (int i = 0; i < layout->numGroups; ++i) {
    const wavelet_grid *grid = &layout->grid[i];
    const size_t tiles = (size_t)grid->tileRows * (size_t)grid->tileCols;
    const uint8_t *words = src + pos;
    if (tiles > (size - pos) / 4)
      return 1;
    at[i] = pos;
    pos += 4 * tiles;
    for (size_t k = 0; k < tiles; ++k) {
      const uint32_t bytes =
          geozl_ld_le32(words + 4 * k) & ~WAVELET_STORED_FLAG;
      if (bytes > size - pos)
        return 1;
      pos += bytes;
    }
  }
  return pos != size;
}

// grids and tiles

// Pixels that it takes to fill an axis of the tensor
static int count_pixels(int values, int repeat, int offset) {
  return (values + offset + repeat - 1) / repeat;
}

void wavelet_grid_finish(wavelet_grid *grid, int rows, int cols) {
  grid->rows = count_pixels(rows, grid->repeat, grid->offset[0]);
  grid->cols = count_pixels(cols, grid->repeat, grid->offset[1]);
  grid->tileRows = (grid->rows + grid->tileSide - 1) / grid->tileSide;
  grid->tileCols = (grid->cols + grid->tileSide - 1) / grid->tileSide;
}

wavelet_area wavelet_tile_area(const wavelet_grid *grid, int i) {
  const int row = i / grid->tileCols * grid->tileSide;
  const int col = i % grid->tileCols * grid->tileSide;
  return (wavelet_area){row, col, wv_min(grid->rows - row, grid->tileSide),
                        wv_min(grid->cols - col, grid->tileSide)};
}

// references

int wavelet_predicts(const wavelet_layout *layout, int k, int group) {
  return (layout->grid[group].predictedBy >> k & 1) &&
         layout->grid[group].repeat % layout->grid[k].repeat == 0;
}

int wavelet_count_refs(const wavelet_layout *layout, int group) {
  int n = 0;
  for (int k = 0; k < group; ++k)
    n += wavelet_predicts(layout, k, group) ? layout->grid[k].numPlanes : 0;
  return n;
}

// Where the center of the first pixel is along an axis of the tensor, in halves
// of a value, which keeps it an integer
static int find_center(const wavelet_grid *grid, int axis) {
  const int anchor = grid->anchor[axis], last = grid->repeat - 1;
  const int inside = anchor == 0 ? last : anchor == 1 ? 0 : 2 * last;
  return inside - 2 * grid->offset[axis];
}

static int divide_down(int a, int b) {
  return a >= 0 ? a / b : -((b - 1 - a) / b);
}

int wavelet_refs(wv_ref out[WV_MAX_REFS], const wavelet_layout *layout,
                 int group, const uint16_t *tensor, wavelet_area area) {
  const wavelet_grid *grid = &layout->grid[group];
  const size_t row = (size_t)layout->cols, plane = (size_t)layout->rows * row;
  const int first[2] = {area.row, area.col};
  int n = 0;
  for (int k = 0; k < group; ++k) {
    const wavelet_grid *from = &layout->grid[k];
    if (!wavelet_predicts(layout, k, group))
      continue;
    for (int i = 0; i < from->numPlanes; ++i) {
      wv_ref *ref = &out[n++];
      *ref =
          (wv_ref){.plane = from->planes[i],
                   .pixels = tensor ? tensor + from->planes[i] * plane : NULL,
                   .stride = row,
                   .rows = from->rows,
                   .cols = from->cols,
                   .repeat = from->repeat,
                   .offset = {from->offset[0], from->offset[1]},
                   .ratio = grid->repeat / from->repeat};
      for (int axis = 0; axis < 2; ++axis)
        ref->center[axis] =
            divide_down(find_center(grid, axis) - find_center(from, axis),
                        from->repeat) +
            2 * ref->ratio * first[axis];
    }
  }
  return n;
}
