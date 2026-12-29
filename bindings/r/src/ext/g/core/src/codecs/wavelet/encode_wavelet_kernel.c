// The encoder of a tensor. The way in is wavelet_encode, at the end of this
// file, and encode_wavelet_binding.c calls it. A tensor of planes x rows x cols
// goes through these steps.
//
// 1. wavelet_groups_refused checks the groups that the caller asks for.
// 2. set_grids finds the grid of every group. A band that was coarser than the
//    tensor fills it with pixels that repeat over squares of up to 6 x 6
//    values, and only one value of each square has to be coded.
// 3. The groups are coded in order, because a group may be predicted by the
//    ones before it, its references. find_anchor compares both to know where
//    the centers of the coarser pixels are.
// 4. write_group cuts the grid in tiles, and write_tile codes each of them with
//    wv_encode, which is in encode/tile.c.
//
// Every coded tile is decoded at once. The next groups are predicted from the
// pixels that the decoder will have, not from the ones that came in.
// layout.h describes the header and the payload.

#include "encode_wavelet_kernel.h"

#include "codecs/wavelet/encode/encoder.h"
#include "codecs/wavelet/groups.h"

#include "common/endian.h"
#include "geozl/dtype.h"

#include <stdlib.h>
#include <string.h>

// What the tiles of a tensor share
typedef struct {
  wavelet_layout layout;
  const uint16_t *tensor; // as it came
  uint16_t *decoded;      // as the decoder will have it, up to the last tile
} coder;

// the grid of a group

// Marks every row of a plane that differs from the one before it, and every
// column. The marks of other planes stay.
static void mark_changes(uint8_t *rowChanges, uint8_t *colChanges,
                         const uint16_t *plane, int rows, int cols) {
  for (int y = 0; y < rows; ++y, plane += cols) {
    if (y > 0 && !rowChanges[y])
      rowChanges[y] =
          memcmp(plane, plane - cols, (size_t)cols * sizeof(*plane)) != 0;
    if (y > 0 && !rowChanges[y])
      continue; // the row before had the same columns
    for (int x = 1; x < cols; ++x)
      colChanges[x] |= plane[x] != plane[x - 1];
  }
}

// With pixels of repeat values, two values side by side only differ where a
// pixel ends. Returns how many values the first pixel lacks for that to hold,
// or -1 when it never does.
static int find_offset(const uint8_t *changes, int n, int repeat) {
  for (int offset = 0; offset < repeat; ++offset) {
    int fits = 1;
    for (int i = 1; i < n && fits; ++i)
      fits = !changes[i] || (i + offset) % repeat == 0;
    if (fits)
      return offset;
  }
  return -1;
}

// Sets the largest repeat that explains the changes of all the planes of a
// group. One pixel for each value always does.
static int find_repeat(wavelet_grid *grid, const uint16_t *x, int rows,
                       int cols) {
  const size_t plane = (size_t)rows * (size_t)cols;
  uint8_t *changes = calloc((size_t)rows + (size_t)cols, 1);
  if (changes == NULL)
    return WV_MEMORY;
  for (int i = 0; i < grid->numPlanes; ++i)
    mark_changes(changes, changes + rows, x + grid->planes[i] * plane, rows,
                 cols);
  for (grid->repeat = WV_MAX_REPEAT; grid->repeat > 0; --grid->repeat) {
    grid->offset[0] = find_offset(changes, rows, grid->repeat);
    grid->offset[1] = find_offset(changes + rows, cols, grid->repeat);
    if (grid->offset[0] >= 0 && grid->offset[1] >= 0)
      break;
  }
  free(changes);
  return WV_OK;
}

// The side of tiles that share n pixels almost evenly, a multiple of 64
static int even_side(int n) {
  const int tiles = (n + WV_MAX_TILE_SIDE - 1) / WV_MAX_TILE_SIDE;
  return ((n + tiles - 1) / tiles + 63) / 64 * 64;
}

static int set_grids(wavelet_layout *layout, const wavelet_group *groups,
                     const uint16_t *x) {
  for (int i = 0; i < layout->numGroups; ++i) {
    wavelet_grid *grid = &layout->grid[i];
    grid->numPlanes = groups[i].numPlanes;
    grid->predictedBy = groups[i].predictedBy;
    memcpy(grid->planes, groups[i].planes, (size_t)grid->numPlanes);
    if (find_repeat(grid, x, layout->rows, layout->cols) != WV_OK)
      return WV_MEMORY;
    // twice, because the side of the tiles comes from the rows and columns
    grid->tileSide = WV_MAX_TILE_SIDE;
    wavelet_grid_finish(grid, layout->rows, layout->cols);
    grid->tileSide = wv_max(even_side(grid->rows), even_side(grid->cols));
    wavelet_grid_finish(grid, layout->rows, layout->cols);
  }
  return WV_OK;
}

// Copies an area of plane k of a group, one value for each pixel, with 0 for no
// data
static void copy_area(uint16_t *out, const coder *c, int group, int k,
                      wavelet_area area) {
  const wavelet_grid *grid = &c->layout.grid[group];
  const size_t cols = (size_t)c->layout.cols;
  const uint16_t *plane =
      c->tensor + (size_t)grid->planes[k] * (size_t)c->layout.rows * cols;
  for (int y = 0; y < area.rows; ++y, out += area.cols) {
    const uint16_t *row =
        plane + (size_t)wavelet_pixel_start(grid, 0, area.row + y) * cols;
    if (grid->repeat == 1)
      memcpy(out, row + area.col, (size_t)area.cols * sizeof(*out));
    for (int x = 0; x < area.cols && grid->repeat > 1; ++x)
      out[x] = row[wavelet_pixel_start(grid, 1, area.col + x)];
    for (int x = 0; x < area.cols && c->layout.nodata != 0; ++x)
      out[x] = (uint16_t)(out[x] - c->layout.nodata);
  }
}

// the anchor of a group, which is where the center of its pixels is
//
// The center of a coarse pixel is in the middle of the values that repeat it.
// But some products resample a coarse band so that its centers fall on pixels
// of the finer grid, and then it is on the first or on the last value. An odd
// repeat has a value in the middle, so there is no doubt. Else each of the nine
// anchors brings the references to the grid of the group, and the one where
// their detail looks most like that of the bands is right.

#define ANCHORS 9      // middle, first or last value, for rows and columns
#define PATCH 256      // side of the patches where they are compared
#define MOST_PATCHES 5 // along an axis, spread over the grid
#define CLEARLY 1e-3   // how much better another anchor than the middle must be

// The detail of a pixel, what it has over its four neighbours
static float detail_of(const uint16_t *p, int cols) {
  return 4.f * p[0] - p[-1] - p[1] - p[-cols] - p[cols];
}

static int has_neighbours(const uint16_t *p, int cols) {
  return (p[0] != 0) & (p[-1] != 0) & (p[1] != 0) & (p[-cols] != 0) &
         (p[cols] != 0);
}

// Sums over the pixels of some patches, of the squared detail of a reference,
// of that of a band and of the product of both
typedef double detail_sums[3];

static void add_detail(detail_sums sum, const uint16_t *ref,
                       const uint16_t *band, int rows, int cols) {
  for (int y = 1; y < rows - 1; ++y) {
    const uint16_t *r = ref + (size_t)y * (size_t)cols;
    const uint16_t *b = band + (size_t)y * (size_t)cols;
    float refSquares = 0, bandSquares = 0, products = 0;
    for (int x = 1; x < cols - 1; ++x) {
      const float counts =
          (float)(has_neighbours(r + x, cols) & has_neighbours(b + x, cols));
      const float u = detail_of(r + x, cols) * counts;
      const float v = detail_of(b + x, cols) * counts;
      refSquares += u * u;
      bandSquares += v * v;
      products += u * v;
    }
    sum[0] += refSquares;
    sum[1] += bandSquares;
    sum[2] += products;
  }
}

// The squared correlation of every band with its best reference, from 0 to 1,
// and the mean of them
static double mean_agreement(detail_sums sums[WV_MAX_BANDS][WV_MAX_REFS],
                             int bands, int refs) {
  double mean = 0;
  for (int b = 0; b < bands; ++b) {
    double best = 0;
    for (int r = 0; r < refs; ++r) {
      const double *s = sums[b][r];
      const double agreement = s[2] * s[2] / (s[0] * s[1]);
      best = agreement > best ? agreement : best;
    }
    mean += best / bands;
  }
  return mean;
}

static int count_patches(int n) {
  return n <= PATCH                 ? 1
         : n < MOST_PATCHES * PATCH ? (n + PATCH - 1) / PATCH
                                    : MOST_PATCHES;
}

// Patch i of down x across, row by row
static wavelet_area patch_at(const wavelet_grid *grid, int i, int down,
                             int across) {
  wavelet_area area = {0, 0, wv_min(grid->rows, PATCH),
                       wv_min(grid->cols, PATCH)};
  if (down > 1)
    area.row = (grid->rows - PATCH) * (i / across) / (down - 1);
  if (across > 1)
    area.col = (grid->cols - PATCH) * (i % across) / (across - 1);
  return area;
}

// How well the references agree with a group under the anchor that its grid has
// now. room holds two patches and what wv_ref_reduce needs.
static double try_anchor(const coder *c, int group, uint16_t *room) {
  const wavelet_grid *grid = &c->layout.grid[group];
  const int down = count_patches(grid->rows);
  const int across = count_patches(grid->cols);
  uint16_t *band = room, *reduced = band + PATCH * PATCH;
  detail_sums sums[WV_MAX_BANDS][WV_MAX_REFS];
  int refs = 0;
  for (int b = 0; b < WV_MAX_BANDS; ++b)
    for (int r = 0; r < WV_MAX_REFS; ++r)
      memcpy(sums[b][r], (const detail_sums){1, 1, 0}, sizeof(sums[b][r]));
  for (int i = 0; i < down * across; ++i) {
    const wavelet_area area = patch_at(grid, i, down, across);
    wv_ref ref[WV_MAX_REFS];
    refs = wavelet_refs(ref, &c->layout, group, c->decoded, area);
    for (int b = 0; b < grid->numPlanes; ++b) {
      copy_area(band, c, group, b, area);
      for (int r = 0; r < refs; ++r) {
        wv_ref_reduce(reduced, (size_t)area.cols, area.rows, area.cols, &ref[r],
                      reduced + PATCH * PATCH);
        add_detail(sums[b][r], reduced, band, area.rows, area.cols);
      }
    }
  }
  return mean_agreement(sums, grid->numPlanes, refs);
}

static int find_anchor(coder *c, int group) {
  wavelet_grid *grid = &c->layout.grid[group];
  double best = -1;
  int found = 0;
  if (wavelet_count_refs(&c->layout, group) == 0 || grid->repeat % 2 != 0)
    return WV_OK;
  uint16_t *room =
      malloc(2 * PATCH * PATCH * sizeof(*room) + wv_predict_work());
  if (room == NULL)
    return WV_MEMORY;
  for (int i = 0; i < ANCHORS; ++i) {
    grid->anchor[0] = i / 3;
    grid->anchor[1] = i % 3;
    const double agreement = try_anchor(c, group, room);
    if (agreement > best + (i > 0 ? CLEARLY : 0)) {
      best = agreement;
      found = i;
    }
  }
  grid->anchor[0] = found / 3;
  grid->anchor[1] = found % 3;
  free(room);
  return WV_OK;
}

// tiles

// Puts the decoded pixels of a tile in the tensor for the groups that they
// predict, which only look at the first of the values that repeat a pixel
static void keep_decoded(coder *c, int group, const uint16_t *pixels,
                         wavelet_area area) {
  const wavelet_grid *grid = &c->layout.grid[group];
  const size_t cols = (size_t)c->layout.cols;
  for (int b = 0; b < grid->numPlanes; ++b) {
    uint16_t *plane =
        c->decoded + grid->planes[b] * (size_t)c->layout.rows * cols;
    for (int y = 0; y < area.rows; ++y, pixels += area.cols) {
      uint16_t *row =
          plane + (size_t)wavelet_pixel_start(grid, 0, area.row + y) * cols;
      for (int x = 0; x < area.cols; ++x)
        row[wavelet_pixel_start(grid, 1, area.col + x)] = pixels[x];
    }
  }
}

// Codes the pixels of a tile and replaces them by what the decoder will have
static int code_pixels(uint8_t *dst, size_t room, size_t *size, const coder *c,
                       int group, wavelet_area area, double rmse,
                       uint16_t *pixels, void *work) {
  const int bands = c->layout.grid[group].numPlanes;
  wv_view view = {.stride = (size_t)area.cols};
  wv_ref ref[WV_MAX_REFS];
  const int refs = wavelet_refs(ref, &c->layout, group, c->decoded, area);
  const int e = wv_encode(dst, room, size, pixels, bands, area.rows, area.cols,
                          rmse, ref, refs);
  if (e != WV_OK)
    return e;
  for (int b = 0; b < bands; ++b)
    view.band[b] = pixels + (size_t)b * (size_t)area.rows * (size_t)area.cols;
  return wv_decode(&view, bands, area.rows, area.cols, ref, refs, dst, *size,
                   work);
}

// Writes tile i of a group to dst and sets its word, 0 for a tile without data.
// The pixels go as they are when coding them does not pay or fails to meet the
// error. pixels and work are for the largest tile of the group.
static int write_tile(uint8_t *dst, uint32_t *word, coder *c, int group, int i,
                      double rmse, uint16_t *pixels, void *work) {
  const wavelet_grid *grid = &c->layout.grid[group];
  const wavelet_area area = wavelet_tile_area(grid, i);
  const size_t stored = wavelet_stored_size(grid, area), count = stored / 2;
  size_t size = 0;
  int hasData = 0, e = WV_OK;
  for (int b = 0; b < grid->numPlanes; ++b)
    copy_area(pixels + (size_t)b * (size_t)area.rows * (size_t)area.cols, c,
              group, b, area);
  for (size_t k = 0; k < count && !hasData; ++k)
    hasData = pixels[k] != 0;
  if (hasData)
    e = code_pixels(dst, stored, &size, c, group, area, rmse, pixels, work);
  *word = (uint32_t)size;
  if (e == WV_NO_FIT) {
    for (size_t k = 0; k < count; ++k)
      geozl_st_le16(dst + 2 * k, pixels[k]);
    *word = (uint32_t)stored | WAVELET_STORED_FLAG;
    e = WV_OK;
  }
  if (e == WV_OK)
    keep_decoded(c, group, pixels, area);
  return e;
}

// The words of all the tiles of a group and then the tiles
static int write_group(uint8_t *dst, size_t *size, coder *c, int group,
                       double rmse) {
  const wavelet_grid *grid = &c->layout.grid[group];
  const wavelet_area largest = wavelet_tile_area(grid, 0);
  const size_t tiles = (size_t)grid->tileRows * (size_t)grid->tileCols;
  int e = WV_OK;
  uint16_t *pixels = malloc(wavelet_stored_size(grid, largest));
  void *work =
      malloc(wv_decode_work(grid->numPlanes, largest.rows, largest.cols));
  if (pixels == NULL || work == NULL)
    e = WV_MEMORY;
  *size = 4 * tiles;
  for (size_t i = 0; i < tiles && e == WV_OK; ++i) {
    uint32_t word = 0;
    e = write_tile(dst + *size, &word, c, group, (int)i, rmse, pixels, work);
    geozl_st_le32(dst + 4 * i, word);
    *size += word & ~WAVELET_STORED_FLAG;
  }
  free(pixels);
  free(work);
  return e;
}

// the tensor

size_t wavelet_encode_bound(size_t planes, size_t rows, size_t cols) {
  if (planes < 1 || planes > WAVELET_MAX_PLANES || rows < 1 ||
      rows > WAVELET_MAX_EXTENT || cols < 1 || cols > WAVELET_MAX_EXTENT)
    return 0;
  // A tile never takes more than its pixels. even_side gives at least 256 to
  // the side of a grid that needs more than one tile, so there are never more
  // words than with every plane alone in tiles of that side.
  const uint64_t tiles =
      (uint64_t)planes * ((rows + 255) / 256) * ((cols + 255) / 256);
  const uint64_t bytes = 4 * tiles + 2 * (uint64_t)planes * rows * cols;
  return bytes > SIZE_MAX ? 0 : (size_t)bytes;
}

// Whether a value is under nodata, which puts it past the last one
static int is_under(const uint16_t *x, size_t n, uint16_t nodata,
                    uint16_t last) {
  int under = 0;
  for (size_t i = 0; i < n; ++i)
    under |= (uint16_t)(x[i] - nodata) > last;
  return under;
}

int wavelet_encode(uint8_t *dst, size_t *size, uint8_t *header,
                   size_t *headerSize, const uint16_t *src, size_t planes,
                   size_t rows, size_t cols, int dtype, uint16_t nodata,
                   const wavelet_group *groups, size_t numGroups) {
  const uint16_t top = dtype == GEOZL_DT_I16 ? INT16_MAX : UINT16_MAX;
  coder c = {.layout = {.planes = (int)planes,
                        .rows = (int)rows,
                        .cols = (int)cols,
                        .numGroups = (int)numGroups,
                        .nodata = nodata,
                        .last = (uint16_t)(top - nodata)},
             .tensor = src};
  int e;
  *size = *headerSize = 0;
  if (wavelet_groups_refused(groups, numGroups, planes, NULL, 0) ||
      wavelet_encode_bound(planes, rows, cols) == 0 ||
      is_under(src, planes * rows * cols, nodata, c.layout.last))
    return WV_ARGUMENT;
  e = set_grids(&c.layout, groups, src);
  if (e != WV_OK)
    return e;
  c.decoded = malloc(planes * rows * cols * sizeof(*c.decoded));
  if (c.decoded == NULL)
    return WV_MEMORY;
  for (int i = 0; i < c.layout.numGroups && e == WV_OK; ++i) {
    size_t groupSize = 0;
    e = find_anchor(&c, i);
    if (e == WV_OK)
      e = write_group(dst + *size, &groupSize, &c, i, groups[i].rmse);
    *size += groupSize;
  }
  free(c.decoded);
  *headerSize = wavelet_layout_write(header, &c.layout);
  return e;
}
