#include "geozl/chain.h"

#include <string.h>

#define PRODUCT_GROUPS 4

typedef struct {
  const char *name;
  wavelet_group groups[PRODUCT_GROUPS]; // up to the first one without planes
} product;

// The bands of each product, in the groups that suit the wavelet codec. There
// is a plane for each band, counted from 0 in the order of the band numbers,
// with B8A after B08. Bit k of predictedBy is set when group k of the product
// predicts this one.
//
// Here rmse is a share of the error that the caller asks for. It is 1 for the
// bands of reflectance, except B10 of Sentinel-2 and B9 of Landsat, which do
// not see the ground and take a fifth. The thermal bands of Landsat take the
// share that leaves about 0.2 kelvin where reflectance has an error of 0.002.
static const product kProducts[] = {
    {"EcL1C",
     {
         {4, {1, 2, 3, 7}, 0, 1.0},         // B02 B03 B04 B08
         {6, {4, 5, 6, 8, 11, 12}, 1, 1.0}, // B05 B06 B07 B8A B11 B12,
                                            // predicted by group 0
         {2, {0, 9}, 3, 1.0}, // B01 B09, predicted by groups 0 and 1
         {1, {10}, 0, 0.2},   // B10
     }},
    {"EcL2A", // has no B10
     {
         {4, {1, 2, 3, 7}, 0, 1.0},         // B02 B03 B04 B08
         {6, {4, 5, 6, 8, 10, 11}, 1, 1.0}, // B05 B06 B07 B8A B11 B12,
                                            // predicted by group 0
         {2, {0, 9}, 3, 1.0}, // B01 B09, predicted by groups 0 and 1
     }},
    {"EcLandsatL1",
     {
         {1, {7}, 0, 1.0},                   // B8
         {7, {0, 1, 2, 3, 4, 5, 6}, 1, 1.0}, // B1 to B7, predicted by group 0
         {1, {8}, 0, 0.2},                   // B9
         {2, {9, 10}, 0, 0.78},              // B10 B11
     }},
    {"EcLandsatL2",
     {
         {7, {0, 1, 2, 3, 4, 5, 6}, 0, 1.0}, // SR_B1 to SR_B7
         {1, {7}, 0, 0.806},                 // ST_B10
     }},
};

int geozl_2d_product_c(const char *name, double rmse, geozl_codec *codec) {
  for (size_t p = 0; p < sizeof(kProducts) / sizeof(kProducts[0]); ++p) {
    const wavelet_group *groups = kProducts[p].groups;
    if (strcmp(name, kProducts[p].name) != 0)
      continue;
    *codec = (geozl_codec){.kind = GEOZL_CODEC_WAVELET};
    for (size_t g = 0; g < PRODUCT_GROUPS && groups[g].numPlanes != 0; ++g) {
      codec->groups[g] = groups[g];
      codec->groups[g].rmse *= rmse;
      codec->numGroups = g + 1;
    }
    return 0;
  }
  return 1;
}
