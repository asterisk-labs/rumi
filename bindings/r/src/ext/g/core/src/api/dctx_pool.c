#include "dctx_pool.h"

#if !defined(__STDC_NO_ATOMICS__)
#include <stdatomic.h>
#endif

// Bound the number of contexts held between calls.
#define SLOTS 64

// Avoid retaining contexts grown by large tiles.
#define LARGEST_TILE ((size_t)16 << 20)

// Decoding a small tile can need large intermediate streams. The codecs use
// about 80 MiB at LARGEST_TILE.
#define LARGEST_CONTEXT ((size_t)128 << 20)

#if defined(__STDC_NO_ATOMICS__)

ZL_DCtx *geozl_dctx_take(void) { return NULL; }

void geozl_dctx_give(ZL_DCtx *dctx, size_t decodedSize) {
  (void)decodedSize;
  ZL_DCtx_free(dctx);
}

#else

static _Atomic(ZL_DCtx *) slots[SLOTS];

ZL_DCtx *geozl_dctx_take(void) {
  for (size_t i = 0; i < SLOTS; ++i) {
    if (atomic_load_explicit(&slots[i], memory_order_relaxed) == NULL)
      continue;
    ZL_DCtx *dctx =
        atomic_exchange_explicit(&slots[i], NULL, memory_order_acquire);
    if (dctx != NULL)
      return dctx;
  }
  return NULL;
}

void geozl_dctx_give(ZL_DCtx *dctx, size_t decodedSize) {
  const int keep = decodedSize <= LARGEST_TILE &&
                   ZL_DCtx_sizeof(dctx) <= LARGEST_CONTEXT;
  for (size_t i = 0; keep && i < SLOTS; ++i) {
    ZL_DCtx *empty = NULL;
    if (atomic_compare_exchange_strong_explicit(&slots[i], &empty, dctx,
                                                memory_order_release,
                                                memory_order_relaxed))
      return;
  }
  ZL_DCtx_free(dctx);
}

#endif

#if defined(__GNUC__) && !defined(_WIN32)
// Free kept contexts when the library unloads.
__attribute__((destructor)) static void drain(void) {
  for (ZL_DCtx *dctx; (dctx = geozl_dctx_take()) != NULL;)
    ZL_DCtx_free(dctx);
}
#endif
