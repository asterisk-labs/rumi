// Where everything is in a frame. The codec header says how the planes of the
// tensor go in groups, and from there follow the tiles of every group and the
// references that predict them.
//
// The planes of a group share a grid. A pixel of the grid fills repeat x repeat
// values of the tensor, all of them the same. The first row and the first
// column of pixels may be cut, offset says by how many values, so pixel k
// starts at value max(k * repeat - offset, 0) of its row or column.

#ifndef GEOZL_WAVELET_LAYOUT_H
#define GEOZL_WAVELET_LAYOUT_H

#include "codecs/wavelet/decode/tile.h"
#include "geozl/wavelet_params.h"

#define WAVELET_MAX_PLANES (WAVELET_MAX_GROUPS * WAVELET_MAX_GROUP_PLANES)
#define WAVELET_MAX_EXTENT (1 << 20) // rows or columns of the tensor

// A pair of numbers is for the rows and for the columns.
typedef struct {
  int numPlanes;                            // 1 to 8
  uint8_t planes[WAVELET_MAX_GROUP_PLANES]; // which ones of the tensor
  unsigned predictedBy; // bit k is set when group k may predict this one
  int repeat;           // values along a side of a pixel, 1 to 6
  int offset[2];        // values cut from the first pixel, under repeat
  // Where the center of a pixel is. 0 is its middle, 1 its first value and 2
  // its last one.
  int anchor[2];
  int tileSide; // pixels along a side of its tiles, a multiple of 64
  // wavelet_grid_finish sets these from the others
  int rows, cols;         // pixels of a plane
  int tileRows, tileCols; // tiles of the group
} wavelet_grid;

typedef struct {
  int planes, rows, cols; // the shape of the tensor
  int numGroups;          // 1 to 8, in the order in which they are decoded
  // The bits of a sample without data, and how far over it the last value of
  // the type is. Every sample is coded as how far it is over nodata, modulo
  // 2^16, so the tiles always have 0 for no data.
  uint16_t nodata, last;
  wavelet_grid grid[WAVELET_MAX_GROUPS];
} wavelet_layout;

// Whether the samples are what the tiles have, as in uint16 with 0 for no data.
// The header says nothing about them then.
static inline int wavelet_is_plain(const wavelet_layout *layout) {
  return layout->nodata == 0 && layout->last == UINT16_MAX;
}

// The codec header, at most so many bytes
#define WAVELET_HEADER_MAX                                                     \
  (14 + WAVELET_MAX_GROUPS * (5 + WAVELET_MAX_GROUP_PLANES))
size_t wavelet_layout_write(uint8_t *dst, const wavelet_layout *layout);
// Reads and checks it. Returns nonzero when it is damaged.
int wavelet_layout_read(wavelet_layout *layout, const uint8_t *src,
                        size_t size);
// rows and cols are those of the tensor
void wavelet_grid_finish(wavelet_grid *grid, int rows, int cols);

// The value of the tensor where pixel k starts, axis 0 for rows, 1 for columns
static inline int wavelet_pixel_start(const wavelet_grid *grid, int axis,
                                      int k) {
  const int at = k * grid->repeat - grid->offset[axis];
  return at > 0 ? at : 0;
}

// The pixels of a grid that a tile has, from row and col on
typedef struct {
  int row, col, rows, cols;
} wavelet_area;
// Tile i of a group, which go row by row
wavelet_area wavelet_tile_area(const wavelet_grid *grid, int i);

// The payload has a word for every tile, its size in bytes. With this bit the
// tile is not coded and its pixels come as they are, in two bytes each. A word
// of 0 is a tile without data.
#define WAVELET_STORED_FLAG (UINT32_C(1) << 31)
static inline size_t wavelet_stored_size(const wavelet_grid *grid,
                                         wavelet_area area) {
  return 2 * (size_t)grid->numPlanes * (size_t)area.rows * (size_t)area.cols;
}

// Sets at[i] to where the words of group i are in the payload. Its tiles come
// after them. Returns nonzero when all of that is not the size of the payload.
int wavelet_find_tiles(size_t at[WAVELET_MAX_GROUPS],
                       const wavelet_layout *layout, const uint8_t *src,
                       size_t size);

// Whether group k predicts a group. It has to be in predictedBy, and its pixels
// have to fit a whole number of times in those of the group.
int wavelet_predicts(const wavelet_layout *layout, int k, int group);
// The references of a tile of a group, returns how many. They are the planes of
// the groups that predict it. tensor may be NULL, and then they have no pixels.
int wavelet_refs(wv_ref out[WV_MAX_REFS], const wavelet_layout *layout,
                 int group, const uint16_t *tensor, wavelet_area area);
// How many wavelet_refs would return, also when that is more than WV_MAX_REFS
int wavelet_count_refs(const wavelet_layout *layout, int group);

#endif // GEOZL_WAVELET_LAYOUT_H
