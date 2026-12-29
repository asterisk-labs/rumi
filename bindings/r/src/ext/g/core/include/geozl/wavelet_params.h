#ifndef GEOZL_WAVELET_PARAMS_H
#define GEOZL_WAVELET_PARAMS_H

#define WAVELET_MAX_GROUPS 8
#define WAVELET_MAX_GROUP_PLANES 8

// Planes that look alike and are coded together, with the root mean square
// error they may have, in units of the samples. The codec cuts a group into
// tiles, and every tile holds the error over all the pixels of its planes that
// have data. The planes of a group should have pixels of the same size. When
// all of them repeat theirs, each one counts once.
//
// A group can be predicted from groups that come before it, which have at most
// 16 planes in all and which the reader then needs too. One whose pixels do not
// fit a whole number of times in those of the group is left out.
typedef struct {
  unsigned char numPlanes;                        // 1 to 8
  unsigned char planes[WAVELET_MAX_GROUP_PLANES]; // places in the raster
  unsigned char predictedBy; // bit k is set when group k predicts this one
  double rmse;               // over 0 and at most 65535
} wavelet_group;

#endif // GEOZL_WAVELET_PARAMS_H
