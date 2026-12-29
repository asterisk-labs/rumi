#include "groups.h"

#include "codecs/wavelet/layout.h"

#include "common/fail.h"

// The end of "2nd". The messages name places so, because Python counts them
// from 0 and R from 1.
static const char *ending(size_t place) {
  static const char *const kEndings[] = {"th", "st", "nd", "rd"};
  return place % 10 < 4 && place / 10 % 10 != 1 ? kEndings[place % 10] : "th";
}

// Marks the planes of a group in seen, which has those of the groups before it
static int planes_refused(const wavelet_group *groups, size_t group,
                          uint8_t *seen, size_t planes, char *err,
                          size_t errSize) {
  const wavelet_group *g = &groups[group];
  if (g->numPlanes < 1 || g->numPlanes > WAVELET_MAX_GROUP_PLANES)
    return geozl_fail(
        err, errSize, "the %zu%s group has %d bands, and it takes 1 to %d",
        group + 1, ending(group + 1), g->numPlanes, WAVELET_MAX_GROUP_PLANES);
  for (int k = 0; k < g->numPlanes; ++k) {
    const size_t place = (size_t)g->planes[k] + 1;
    if (place > planes)
      return geozl_fail(err, errSize,
                        "the %zu%s group names the %zu%s band, and there are "
                        "%zu",
                        group + 1, ending(group + 1), place, ending(place),
                        planes);
    if (seen[place - 1]++)
      return geozl_fail(err, errSize, "the %zu%s band is named twice", place,
                        ending(place));
  }
  return 0;
}

static int prediction_refused(const wavelet_group *groups, size_t group,
                              char *err, size_t errSize) {
  const unsigned predictedBy = groups[group].predictedBy;
  int refs = 0;
  if (predictedBy >> group)
    return geozl_fail(err, errSize,
                      "the %zu%s group is predicted by one that does not come "
                      "before it",
                      group + 1, ending(group + 1));
  for (size_t k = 0; k < group; ++k)
    refs += predictedBy >> k & 1 ? groups[k].numPlanes : 0;
  if (refs > WV_MAX_REFS)
    return geozl_fail(err, errSize,
                      "the %zu%s group is predicted by %d bands, more than %d",
                      group + 1, ending(group + 1), refs, WV_MAX_REFS);
  return 0;
}

int wavelet_groups_refused(const wavelet_group *groups, size_t numGroups,
                           size_t planes, char *err, size_t errSize) {
  uint8_t seen[UINT8_MAX + 1] = {0};
  if (planes < 1 || planes > WAVELET_MAX_PLANES)
    return geozl_fail(err, errSize, "%zu bands, the codec takes 1 to %d",
                      planes, WAVELET_MAX_PLANES);
  if (groups == NULL || numGroups < 1 || numGroups > WAVELET_MAX_GROUPS)
    return geozl_fail(err, errSize, "%zu groups, the codec takes 1 to %d",
                      numGroups, WAVELET_MAX_GROUPS);
  for (size_t i = 0; i < numGroups; ++i) {
    if (planes_refused(groups, i, seen, planes, err, errSize))
      return 1;
    if (!(groups[i].rmse > 0 && groups[i].rmse <= UINT16_MAX))
      return geozl_fail(err, errSize,
                        "the %zu%s group has an rmse of %g, it must be over 0 "
                        "and at most %d",
                        i + 1, ending(i + 1), groups[i].rmse, UINT16_MAX);
    if (prediction_refused(groups, i, err, errSize))
      return 1;
  }
  for (size_t k = 0; k < planes; ++k)
    if (!seen[k])
      return geozl_fail(err, errSize, "the %zu%s band is in no group", k + 1,
                        ending(k + 1));
  return 0;
}

size_t wavelet_groups_planes(const wavelet_group *groups, size_t numGroups) {
  size_t planes = 1;
  for (size_t i = 0; i < numGroups && i < WAVELET_MAX_GROUPS; ++i)
    for (int k = 0; k < groups[i].numPlanes && k < WAVELET_MAX_GROUP_PLANES;
         ++k)
      if (groups[i].planes[k] >= planes)
        planes = (size_t)groups[i].planes[k] + 1;
  return planes;
}
