// The wavelet codec as an OpenZL encoder node. It reads the shape, the groups,
// the type and the sample without data from the parameters of the node, checks
// them against the stream, and hands the tensor to wavelet_encode.

#include "encode_wavelet_binding.h"

#include "encode_wavelet_kernel.h" // wavelet_encode
#include "graph_wavelet.h"         // WAVELET_PARAM_GROUPS

#include "openzl/zl_data.h"
#include "openzl/zl_errors.h"
#include "openzl/zl_errors_types.h"
#include "openzl/zl_input.h"
#include "openzl/zl_output.h"

#include <assert.h>
#include <stdint.h>
#include <string.h>

ZL_Report EI_geozl_wavelet(ZL_Encoder *eictx, const ZL_Input *in) {
  ZL_RESULT_DECLARE_SCOPE_REPORT(eictx);
  assert(in != NULL);
  assert(ZL_Input_type(in) == ZL_Type_numeric);

  const size_t eltWidth = ZL_Input_eltWidth(in);
  const size_t nbElts = ZL_Input_numElts(in);
  const ZL_IntParam widthParam =
      ZL_Encoder_getLocalIntParam(eictx, GEOZL_PARAM_WIDTH);
  const ZL_IntParam planesParam =
      ZL_Encoder_getLocalIntParam(eictx, GEOZL_PARAM_PLANES);
  const ZL_IntParam dtypeParam =
      ZL_Encoder_getLocalIntParam(eictx, WAVELET_PARAM_DTYPE);
  const ZL_IntParam nodataParam =
      ZL_Encoder_getLocalIntParam(eictx, WAVELET_PARAM_NODATA);
  const ZL_CopyParam groupsParam =
      ZL_Encoder_getLocalCopyParam(eictx, WAVELET_PARAM_GROUPS);
  wavelet_group groups[WAVELET_MAX_GROUPS];
  if (widthParam.paramId != GEOZL_PARAM_WIDTH ||
      planesParam.paramId != GEOZL_PARAM_PLANES ||
      dtypeParam.paramId != WAVELET_PARAM_DTYPE ||
      nodataParam.paramId != WAVELET_PARAM_NODATA ||
      groupsParam.paramId != WAVELET_PARAM_GROUPS ||
      groupsParam.paramSize > sizeof(groups) ||
      groupsParam.paramSize % sizeof(*groups) != 0)
    return ZL_returnError(ZL_ErrorCode_node_invalid_input);
  memcpy(groups, groupsParam.paramPtr, groupsParam.paramSize);

  if (eltWidth != 2)
    ZL_ERR(node_invalid_input, "wavelet takes samples of 2 bytes, not %zu",
           eltWidth);
  if (nbElts == 0) { // no codec header either
    ZL_Output *empty = ZL_Encoder_createTypedStream(eictx, 0, 0, 1);
    ZL_ERR_IF_NULL(empty, allocation);
    ZL_ERR_IF_ERR(ZL_Output_commit(empty, 0));
    return ZL_returnSuccess();
  }

  const uint32_t width = (uint32_t)widthParam.paramValue;
  const uint32_t planes = (uint32_t)planesParam.paramValue;
  const uint64_t row = (uint64_t)width * planes; // one of every plane
  if (row == 0 || nbElts % row != 0)
    ZL_ERR(node_invalid_input, "%zu samples are not %u planes of rows of %u",
           nbElts, planes, width);
  const size_t rows = (size_t)(nbElts / row);
  const size_t room = wavelet_encode_bound(planes, rows, width);
  if (room == 0)
    ZL_ERR(node_invalid_input, "a plane has at most %d rows and columns",
           WAVELET_MAX_EXTENT);

  ZL_Output *out = ZL_Encoder_createTypedStream(eictx, 0, room, 1);
  ZL_ERR_IF_NULL(out, allocation);
  uint8_t header[WAVELET_HEADER_MAX];
  size_t size, headerSize;
  const int e = wavelet_encode(
      ZL_Output_ptr(out), &size, header, &headerSize, ZL_Input_ptr(in), planes,
      rows, width, dtypeParam.paramValue, (uint16_t)nodataParam.paramValue,
      groups, groupsParam.paramSize / sizeof(*groups));
  if (e == WV_MEMORY)
    ZL_ERR(allocation, "wavelet ran out of memory");
  if (e == WV_ARGUMENT) // the builder checked the groups
    ZL_ERR(node_invalid_input, "a sample is under the one without data");
  if (e != WV_OK)
    ZL_ERR(GENERIC, "wavelet failed with status %d", e);
  ZL_Encoder_sendCodecHeader(eictx, header, headerSize);
  ZL_ERR_IF_ERR(ZL_Output_commit(out, size));
  return ZL_returnSuccess();
}
