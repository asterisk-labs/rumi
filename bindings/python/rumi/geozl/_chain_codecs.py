# tools/sync_chains.py copies this file from GeoZL. Change it there.

import math
import operator
import sys
from collections.abc import Sequence
from dataclasses import dataclass, field, fields, replace
from decimal import Decimal, InvalidOperation
from typing import Any, ClassVar

import numpy as np

from .._ffi import ffi, lib
from ._dtype import is_nan, nodata_bits, refuse_non_number

Number = int | float | np.integer | np.floating


def plain_number(value: Any, name: str) -> int | float:
    """Return a number of NumPy or of the standard library as an int or a float."""
    refuse_non_number(value, name)
    if isinstance(value, (np.generic, np.ndarray)):
        value = value.item()
    if is_nan(value):
        return math.nan
    if math.inf > abs(value) > sys.float_info.max:
        raise ValueError(f"{name} does not fit a float64")
    if isinstance(value, float) or abs(value) == math.inf or value != int(value):
        return float(value)
    return int(value)


def whole_number(value: Any, name: str, lowest: int = -(2**31),
                 highest: int = 2**31 - 1) -> int:
    """Return a whole number that C can hold, in an int unless told otherwise.

    ``int()`` would truncate 3.7 and parse a text.
    """
    try:
        if isinstance(value, (bool, np.bool_)):
            raise TypeError
        number = operator.index(value)
    except TypeError:
        raise TypeError(f"{name} must be a whole number") from None
    if not lowest <= number <= highest:
        raise ValueError(f"{name} must be from {lowest} to {highest}, got {number}")
    return number


def percent(value: Any) -> float:
    """Return the fraction that a text such as "1%" stands for."""
    if isinstance(value, str) and value.endswith("%"):
        try:
            return float(Decimal(value[:-1])) / 100
        except InvalidOperation:
            pass
    raise ValueError(f'max_error is a percentage of each sample, such as "1%", '
                     f"got {value!r}")


def _several(value: Any) -> tuple:
    """Return a list as a tuple, and anything else as a tuple of one."""
    return tuple(value) if np.iterable(value) else (value,)


def _code(value: Any) -> str:
    """Return the code of an argument. Python has no name ``inf``."""
    if isinstance(value, tuple):
        return f"[{', '.join(map(repr, value))}]"
    return f"float('{value}')" if value in (math.inf, -math.inf) else repr(value)


@dataclass(frozen=True, repr=False)
class Codec:
    """One codec in a chain."""

    _kind: ClassVar[int]  # rumi_geozl_kind
    _module: ClassVar[str] = ""  # what goes before its name
    _reads_values: ClassVar[bool] = False

    @classmethod
    def _name(cls) -> str:
        return cls._module + cls.__name__

    def __repr__(self) -> str:
        return f"rumi.geozl.{self._short()}"

    def _short(self) -> str:
        """Return the code that builds it, without ``geozl.`` in front."""
        args = [f"{f.name}={_code(getattr(self, f.name))}" if f.kw_only
                else _code(getattr(self, f.name))
                for f in fields(self) if getattr(self, f.name) != f.default]
        return f"{self._name()}({', '.join(args)})"

    def _fill(self, c: Any, dtype: np.dtype | None) -> None:
        """Write the fields of a rumi_geozl_codec that this codec reads."""


@dataclass(frozen=True, repr=False)
class Nodata(Codec):
    """Keep the samples equal to ``value`` apart from the others.

    They come back exactly, also after a quantizer. Without a ``value`` it keeps
    the NaN of a float tile.
    """

    _kind = 0
    _reads_values = True
    value: Number | None = None

    def __post_init__(self) -> None:
        if self.value is not None:
            value = plain_number(self.value, "nodata")
            object.__setattr__(self, "value", None if is_nan(value) else value)

    def _fill(self, c: Any, dtype: np.dtype | None) -> None:
        if dtype is not None:
            c.nodata = nodata_bits(math.nan if self.value is None else self.value, dtype)


@dataclass(frozen=True, repr=False)
class QuantLinear(Codec):
    """Round each sample to within ``max_error`` of its value."""

    _kind = 1
    _reads_values = True
    max_error: Number

    def __post_init__(self) -> None:
        object.__setattr__(self, "max_error", plain_number(self.max_error, "max_error"))

    def _fill(self, c: Any, dtype: np.dtype | None) -> None:
        c.error = self.max_error


@dataclass(frozen=True, repr=False)
class QuantLog(Codec):
    """Round each sample to within a percentage of its value, such as ``"1%"``."""

    _kind = 2
    _reads_values = True
    max_error: str

    def __post_init__(self) -> None:
        percent(self.max_error)

    def _fill(self, c: Any, dtype: np.dtype | None) -> None:
        c.error = percent(self.max_error)


@dataclass(frozen=True, repr=False)
class QuantSqrt(Codec):
    """Round each sample ``x`` to within ``max_error * sqrt(a + b*x)``.

    That is ``max_error`` standard deviations of the noise of a sensor that counts
    photons. ``geozl.lossy.fit_noise`` in the geozl package measures ``a`` and
    ``b`` on a sample of the product. Without them every tile gets its own.
    """

    _kind = 3
    _reads_values = True
    max_error: Number
    a: Number | None = field(default=None, kw_only=True)
    b: Number | None = field(default=None, kw_only=True)

    def __post_init__(self) -> None:
        object.__setattr__(self, "max_error", plain_number(self.max_error, "max_error"))
        if self.a is None and self.b is None:
            return
        if self.a is None or self.b is None:
            raise ValueError("QuantSqrt takes both a and b, or neither")
        object.__setattr__(self, "a", plain_number(self.a, "a"))
        object.__setattr__(self, "b", plain_number(self.b, "b"))
        if self.b == 0:
            raise ValueError("b must be a positive number")

    def _fill(self, c: Any, dtype: np.dtype | None) -> None:
        c.error = self.max_error
        if self.b is not None:
            c.a, c.b = self.a, self.b


@dataclass(frozen=True, repr=False)
class _Predictor(Codec):
    axis: int | np.integer = field(default=-2, kw_only=True)

    def __post_init__(self) -> None:
        object.__setattr__(self, "axis", whole_number(self.axis, "axis"))

    def _fill(self, c: Any, dtype: np.dtype | None) -> None:
        c.axis = self.axis


@dataclass(frozen=True, repr=False)
class Delta(_Predictor):
    """Subtract the previous sample along ``axis``.

    It is the pixel on the left by default. ``axis=-2`` is the pixel above and, on
    a ``(bands, rows, columns)`` tile, ``axis=0`` is the previous band.
    """

    _kind = 4
    axis: int | np.integer = field(default=-1, kw_only=True)


@dataclass(frozen=True, repr=False)
class Planar(_Predictor):
    """Subtract ``left + above - above left``.

    Above is the previous row by default. On a ``(bands, rows, columns)`` tile
    ``axis=0`` takes the previous band in its place.
    """

    _kind = 5


@dataclass(frozen=True, repr=False)
class Med(_Predictor):
    """Subtract the median of left, above and ``left + above - above left``.

    This is the predictor of JPEG-LS. ``axis`` is as in ``Planar``.
    """

    _kind = 6


@dataclass(frozen=True, repr=False)
class Average(_Predictor):
    """Subtract the mean of left and above. ``axis`` is as in ``Planar``."""

    _kind = 7


@dataclass(frozen=True, repr=False)
class WpStatic(_Predictor):
    """Subtract left plus a weighted sum of four samples above.

    The weights are fitted to each tile. ``axis`` is as in ``Planar``.
    """

    _kind = 8


@dataclass(frozen=True, repr=False)
class Categorical(Codec):
    """End a chain of classes or masks of 1 or 2 bytes.

    It works as ``openzl.FieldLz()`` when one value fills almost all of the tile and
    as ``openzl.Entropy()`` otherwise.
    """

    _kind = 9


@dataclass(frozen=True, repr=False)
class Sparse(Codec):
    """End a chain where one value fills most of the tile.

    It stores the other values and the distances between them.
    """

    _kind = 10


@dataclass(frozen=True, repr=False)
class Pfor(Codec):
    """End a chain with bit packing, which decodes fast.

    The name is short for patched frame of reference.
    """

    _kind = 11


@dataclass(frozen=True, repr=False)
class Lanes(Codec):
    """End a chain with entropy coding that a GPU can decode.

    Each byte of the sample is a lane with its own codes. It also decodes faster
    than ``openzl.Entropy()`` on a CPU, for a slightly larger frame.
    """

    _kind = 12


@dataclass(frozen=True, repr=False)
class Group:
    """Bands of a tile that ``Wavelet`` codes together.

    ``bands`` are the places of 1 to 8 that look alike and have pixels of the same
    size, counted from 0. ``rmse`` is the largest root mean square error of the group
    in units of the samples, up to 65535. The codec cuts a group into tiles, and
    every one holds the error over its pixels that have data. A pixel that repeats
    over several samples counts once.

    ``predicted_by`` has the groups that predict this one, which go before it in the
    list of ``Wavelet`` and have at most 16 bands in all. It takes them or their
    places in that list, counted from 0. One whose pixels do not fit a whole number
    of times in those of this group is left out.
    """

    bands: int | np.integer | Sequence[int | np.integer]
    rmse: Number
    predicted_by: "Group | int | np.integer | Sequence[Group | int | np.integer]" = ()

    def __post_init__(self) -> None:
        bands = tuple(whole_number(band, "bands", 0, 63) for band in _several(self.bands))
        if len(bands) > 8:
            raise ValueError(f"a group takes 1 to 8 bands, got {len(bands)}")
        object.__setattr__(self, "bands", bands)
        object.__setattr__(self, "rmse", plain_number(self.rmse, "rmse"))
        object.__setattr__(self, "predicted_by", tuple(
            other if isinstance(other, Group) else whole_number(other, "predicted_by", 0, 7)
            for other in _several(self.predicted_by)))

    def __repr__(self) -> str:
        others = f", predicted_by={_code(self.predicted_by)}" if self.predicted_by else ""
        return f"rumi.geozl.Group({_code(self.bands)}, rmse={self.rmse!r}{others})"


def _places(some: Any, groups: Sequence[Group]) -> list[int]:
    """Return where some groups are in a list. Their bands tell them apart."""
    bands = [group.bands for group in groups]
    try:
        return sorted({bands.index(group.bands) if isinstance(group, Group) else int(group)
                       for group in some})
    except ValueError:
        raise ValueError("predicted_by has a group that is not in the list") from None


@dataclass(frozen=True, repr=False)
class Wavelet(Codec):
    """End a chain with the bands of a satellite image, in ``uint16`` or ``int16``.

    The tile is ``(bands, rows, columns)``, and every band goes in one of the
    ``groups``. A band with larger pixels than the others repeats them. The error
    of a group is measured over many samples, so a single one can be further off.

    A sample of 0 has no data in ``uint16``, and one of -32768 in ``int16``. It
    comes back as it was. Put ``Nodata(v)`` in front for another value.
    """

    _kind = 13
    _reads_values = True
    groups: Group | Sequence[Group]

    def __post_init__(self) -> None:
        groups = _several(self.groups)
        for group in groups:
            if not isinstance(group, Group):
                raise TypeError(f"Wavelet takes a list of rumi.geozl.Group, got {group!r}")
        object.__setattr__(self, "groups", tuple(
            replace(group, predicted_by=_places(group.predicted_by, groups))
            for group in groups))

    def _fill(self, c: Any, dtype: np.dtype | None) -> None:
        groups = _several(self.groups)
        c.numGroups = len(groups)
        for group, out in zip(groups, c.groups, strict=False):  # C refuses more
            out.numPlanes, out.rmse = len(group.bands), group.rmse
            out.planes[0:len(group.bands)] = group.bands
            for place in group.predicted_by:
                out.predictedBy |= 1 << place


def _product(name: str, rmse: Number) -> Wavelet:
    c = ffi.new("rumi_geozl_codec*")
    lib.rumi_geozl_product(name.encode(), plain_number(rmse, "rmse"), c)
    return Wavelet([
        Group(tuple(g.planes[0:g.numPlanes]), g.rmse,
              tuple(k for k in range(8) if g.predictedBy >> k & 1))
        for g in c.groups[0:c.numGroups]])


def EcL1C(*, rmse: Number) -> Wavelet:
    """Return the ``Wavelet`` for the 13 bands of Sentinel-2 L1C.

    ``rmse`` is the largest root mean square error of the bands of reflectance, in
    units of the samples. A sample of 0 has no data in ``uint16``. In ``int16`` it is
    a number like the others, unless ``Nodata(0)`` goes in front.
    """
    return _product("EcL1C", rmse)


def EcL2A(*, rmse: Number) -> Wavelet:
    """The same as ``EcL1C`` for the 12 bands of Sentinel-2 L2A."""
    return _product("EcL2A", rmse)


def EcLandsatL1(*, rmse: Number) -> Wavelet:
    """The same as ``EcL1C`` for the 11 bands of Landsat 8 and 9 Level 1."""
    return _product("EcLandsatL1", rmse)


def EcLandsatL2(*, rmse: Number) -> Wavelet:
    """The same as ``EcL1C`` for the 8 bands of Landsat 8 and 9 Level 2."""
    return _product("EcLandsatL2", rmse)


CODECS: tuple[type[Codec], ...] = (
    Nodata, QuantLinear, QuantLog, QuantSqrt, Delta, Planar, Med, Average,
    WpStatic, Categorical, Sparse, Pfor, Lanes, Wavelet,
)
