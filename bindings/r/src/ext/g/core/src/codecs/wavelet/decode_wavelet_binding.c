// Connects the decoder to OpenZL, which calls this for every frame. It takes
// the codec header and the payload, asks the kernel how large the tensor is,
// gets memory for it and lets the kernel fill it.

#include "decode_wavelet_binding.h"

#include "decode_wavelet_kernel.h" // wavelet_open, wavelet_decode

#include "openzl/zl_data.h"
#include "openzl/zl_errors.h"
#include "openzl/zl_errors_types.h"
#include "openzl/zl_input.h"
#include "openzl/zl_output.h"

#include <assert.h>
#include <stdint.h>

ZL_Report DI_geozl_wavelet(ZL_Decoder *dictx, const ZL_Input *ins[]) {
  ZL_RESULT_DECLARE_SCOPE_REPORT(dictx);
  assert(ins != NULL && ins[0] != NULL);
  const ZL_Input *in = ins[0];
  assert(ZL_Input_type(in) == ZL_Type_serial);

  const uint8_t *src = ZL_Input_ptr(in);
  const size_t size = ZL_Input_numElts(in);
  const ZL_RBuffer header = ZL_Decoder_getCodecHeader(dictx);
  if (header.size == 0) {
    if (size != 0)
      ZL_ERR(corruption, "%zu bytes without a header", size);
    ZL_Output *empty = ZL_Decoder_create1OutStream(dictx, 0, 2);
    ZL_ERR_IF_NULL(empty, allocation);
    ZL_ERR_IF_ERR(ZL_Output_commit(empty, 0));
    return ZL_returnSuccess();
  }

  // A small damaged frame can declare a large image and request its memory.
  // There is no size limit, since a whole satellite scene in one frame is valid.
  size_t shape[3], room;
  if (wavelet_open(shape, &room, header.start, header.size, src, size) != 0)
    ZL_ERR(corruption, "the header and the tiles do not agree");
  if (shape[0] > SIZE_MAX / 2 / shape[1] / shape[2])
    ZL_ERR(corruption, "%zu planes of %zu x %zu overflow size_t", shape[0],
           shape[1], shape[2]);
  const size_t nbElts = shape[0] * shape[1] * shape[2];
  ZL_Output *out = ZL_Decoder_create1OutStream(dictx, nbElts, 2);
  ZL_ERR_IF_NULL(out, allocation);
  void *scratch = ZL_Decoder_getScratchSpace(dictx, room);
  ZL_ERR_IF_NULL(scratch, allocation);

  const void *wanted = ZL_Decoder_getOpaquePtr(dictx);
  const unsigned want = wanted == NULL ? ~0u : (unsigned)(uintptr_t)wanted;
  if (wavelet_decode(ZL_Output_ptr(out), header.start, header.size, src, size,
                     want, scratch) != 0)
    ZL_ERR(corruption, "a tile is damaged");
  ZL_ERR_IF_ERR(ZL_Output_commit(out, nbElts));
  return ZL_returnSuccess();
}
