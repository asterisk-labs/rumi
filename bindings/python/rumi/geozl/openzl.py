# tools/sync_chains.py copies this file from GeoZL. Change it there.

"""The codecs of OpenZL that fit in a chain, under the names of its Python package."""

from dataclasses import dataclass, field
from typing import Any, ClassVar

import numpy as np

from ._chain_codecs import Codec, whole_number


@dataclass(frozen=True, repr=False)
class _OpenZLCodec(Codec):
    _module: ClassVar[str] = "openzl."


@dataclass(frozen=True, repr=False)
class Zigzag(_OpenZLCodec):
    """Store the signed differences of a predictor as small unsigned numbers.

    0, -1, 1, -2 and 2 become 0, 1, 2, 3 and 4. A chain without it works too, but
    small negative differences look like large numbers there, and the frame is
    usually larger.
    """

    _kind = 100


@dataclass(frozen=True, repr=False)
class DeltaInt(_OpenZLCodec):
    """Subtract the previous sample, with the tile as a single row.

    ``rumi.geozl.Delta`` starts again in every row and can take another axis.
    """

    _kind = 101


@dataclass(frozen=True, repr=False)
class DivideBy(_OpenZLCodec):
    """Divide every sample by ``divisor``, which has to divide them all.

    Without one it takes the greatest that divides every sample of the tile.
    It reads signed samples as unsigned numbers, so it refuses negative multiples
    of ``divisor`` unless that is a power of two.
    """

    _kind = 102
    divisor: int | np.integer | None = field(default=None, kw_only=True)

    def __post_init__(self) -> None:
        if self.divisor is not None:
            divisor = whole_number(self.divisor, "divisor", 1, 2**64 - 1)
            object.__setattr__(self, "divisor", divisor)

    def _fill(self, c: Any, dtype: np.dtype | None) -> None:
        c.divisor = self.divisor or 0


@dataclass(frozen=True, repr=False)
class RangePack(_OpenZLCodec):
    """Subtract the smallest sample and keep the bytes that the largest one needs."""

    _kind = 103


@dataclass(frozen=True, repr=False)
class TransposeSplit(_OpenZLCodec):
    """Put the first byte of every sample together, then the second, and so on.

    It does not swap the axes of the tile.
    """

    _kind = 104


@dataclass(frozen=True, repr=False)
class TokenizeNumeric(_OpenZLCodec):
    """Replace each value by its position in a table of the tile's values.

    It suits tiles with few distinct ones. ``sort=True`` sorts the table, so
    close values have nearby positions for a predictor after it.
    """

    _kind = 105
    sort: bool | np.bool_ = field(default=False, kw_only=True)

    def __post_init__(self) -> None:
        if not isinstance(self.sort, (bool, np.bool_)):
            raise TypeError("sort must be a boolean")
        object.__setattr__(self, "sort", bool(self.sort))

    def _fill(self, c: Any, dtype: np.dtype | None) -> None:
        c.sort = self.sort


@dataclass(frozen=True, repr=False)
class Float16Deconstruct(_OpenZLCodec):
    """Take the exponent of each ``float16`` apart from its sign and its fraction.

    The chain goes on with the exponents, and OpenZL compresses the rest.
    """

    _kind = 106


@dataclass(frozen=True, repr=False)
class BFloat16Deconstruct(_OpenZLCodec):
    """The same as ``Float16Deconstruct`` for ``bfloat16``."""

    _kind = 107


@dataclass(frozen=True, repr=False)
class Float32Deconstruct(_OpenZLCodec):
    """The same as ``Float16Deconstruct`` for ``float32``."""

    _kind = 108


@dataclass(frozen=True, repr=False)
class Entropy(_OpenZLCodec):
    """End a chain with short codes for the frequent samples, of 1 or 2 bytes.

    OpenZL chooses ``Huffman()`` or ``Fse()`` for each tile. Wider samples need
    ``TransposeSplit()`` before it.
    """

    _kind = 109


@dataclass(frozen=True, repr=False)
class Huffman(_OpenZLCodec):
    """End a chain with Huffman codes, for samples of 1 or 2 bytes."""

    _kind = 110


@dataclass(frozen=True, repr=False)
class Fse(_OpenZLCodec):
    """End a chain with finite state entropy codes, one for each byte."""

    _kind = 111


@dataclass(frozen=True, repr=False)
class _Lz(_OpenZLCodec):
    compression_level: int | np.integer | None = field(default=None, kw_only=True)

    def __post_init__(self) -> None:
        if self.compression_level is not None:
            level = whole_number(self.compression_level, "compression_level")
            object.__setattr__(self, "compression_level", level or None)

    def _fill(self, c: Any, dtype: np.dtype | None) -> None:
        c.level = self.compression_level or 0


@dataclass(frozen=True, repr=False)
class Zstd(_Lz):
    """End a chain with Zstandard.

    Samples of 2 bytes or more usually do better with ``TransposeSplit()`` before
    it. A higher ``compression_level`` takes longer to write a smaller frame.
    """

    _kind = 112


@dataclass(frozen=True, repr=False)
class FieldLz(_Lz):
    """End a chain with an LZ that looks for repeated samples, not bytes.

    ``compression_level`` is as in ``Zstd``.
    """

    _kind = 113


@dataclass(frozen=True, repr=False)
class Bitpack(_OpenZLCodec):
    """End a chain with as many bits for every sample as the largest one needs."""

    _kind = 114


@dataclass(frozen=True, repr=False)
class Flatpack(_OpenZLCodec):
    """End a chain of few different bytes, each stored as its position in a table."""

    _kind = 115


@dataclass(frozen=True, repr=False)
class Constant(_OpenZLCodec):
    """End a chain whose samples are all the same, which is stored once."""

    _kind = 116


@dataclass(frozen=True, repr=False)
class Compress(_OpenZLCodec):
    """End a chain with the codecs that OpenZL chooses for each tile."""

    _kind = 117


@dataclass(frozen=True, repr=False)
class Store(_OpenZLCodec):
    """End a chain with the samples as they are."""

    _kind = 118


CODECS: tuple[type[Codec], ...] = (
    Zigzag, DeltaInt, DivideBy, RangePack, TransposeSplit, TokenizeNumeric,
    Float16Deconstruct, BFloat16Deconstruct, Float32Deconstruct, Entropy,
    Huffman, Fse, Zstd, FieldLz, Bitpack, Flatpack, Constant, Compress, Store,
)

__all__ = [codec.__name__ for codec in CODECS]


def __dir__() -> list[str]:
    return __all__
