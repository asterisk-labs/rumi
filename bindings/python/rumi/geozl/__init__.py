"""Compress frames with the GeoZL linked into Rumi.

This is the part of the geozl package that writes a frame, with the same codecs
and the same bytes. ``profile``, which tries chains on a tile, and ``decompress``
are only in that package.
"""

import numpy as np
from numpy.typing import ArrayLike

from .. import _dtype as _rumi_dtype
from .._ffi import _check, ffi, lib
from . import openzl
from ._chain import Chain, chain
from ._chain_codecs import (
    Average,
    Categorical,
    Delta,
    EcL1C,
    EcL2A,
    EcLandsatL1,
    EcLandsatL2,
    Group,
    Lanes,
    Med,
    Nodata,
    Pfor,
    Planar,
    QuantLinear,
    QuantLog,
    QuantSqrt,
    Sparse,
    Wavelet,
    WpStatic,
)
from ._dtype import dtype_code, refuse_object, unmasked_array

__all__ = [
    "chain", "compress", "Chain",
    "Nodata", "QuantLinear", "QuantLog", "QuantSqrt", "Delta", "Planar", "Med",
    "Average", "WpStatic", "Categorical", "Sparse", "Pfor", "Lanes", "Wavelet",
    "Group", "EcL1C", "EcL2A", "EcLandsatL1", "EcLandsatL2", "openzl",
]


def compress(tile: ArrayLike, chain: Chain) -> bytes:
    """Compress ``tile`` with a chain and return the frame bytes.

    One chain serves tiles of different shapes. The rows, the columns and the bands come
    from the shape of ``tile``, so a flat one has no row above for ``Planar()``. A
    quantizer reads each tile to choose its steps. It gives NaN back as NaN and refuses
    an infinity that ``Nodata()`` does not mark.
    """
    if not isinstance(chain, Chain):
        raise TypeError(f"chain must come from rumi.geozl.chain, got {chain!r}")
    arr = np.ascontiguousarray(unmasked_array(
        tile, "Fill them with tile.filled(value) and put Nodata(value) in the chain"))
    refuse_object(arr.dtype)
    if not arr.dtype.isnative:
        raise ValueError(f"dtype {arr.dtype} is not native byte order; the "
                         f"kernels read native, byte-swap it first")
    code = _rumi_dtype.dtype_code(arr.dtype)
    # The core refuses a Nodata on the dtypes whose values GeoZL does not read.
    codecs = chain._to_c(None if dtype_code(arr.dtype) is None else arr.dtype)
    out = ffi.new("unsigned char**")
    size = ffi.new("size_t*")
    _check(lib.rumi_geozl_compress(
        codecs, len(chain), code, ffi.new("size_t[]", arr.shape), arr.ndim,
        ffi.from_buffer(arr), out, size))
    try:
        return bytes(ffi.buffer(out[0], size[0]))
    finally:
        lib.rumi_free(out[0])
