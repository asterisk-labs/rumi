import json
from dataclasses import dataclass, fields

import numpy as np

from ._dtype import DType, dtype_info
from ._ffi import _check, ffi, lib
from ._native import Header, ReadSource, _Source
from ._pattern import index_axes, layout_name
from ._repr import _human, meta_html, meta_text
from ._time import INSTANT, INTERVAL, from_seconds_axis

_MAX_CELLS = 24  # the drawn face bins past this, one cell per block

InfoSource = ReadSource


@dataclass(repr=False)
class Metadata:
    """Metadata needed to understand and read one rumi source."""

    header: bytes
    shape: tuple[int, ...]
    time_count: int
    dtype: DType
    tile: tuple[int, int]
    frame_layout: str
    index_order: tuple[str, ...]
    frames: int
    bands: list[str] | None
    time: list | None
    time_kind: str | None
    transform: tuple[float, ...] | None
    crs: int | str | None
    pixel_is_point: bool | None

    def _facts(self):
        steps, b, y, x = (self.shape if len(self.shape) == 4
                          else (1, *self.shape))
        height, width = self.tile
        return {"b": b, "y": y, "x": x, "steps": steps,
                "across": -(-x // width), "down": -(-y // height),
                "done": 0, "n": self.frames}

    def _attrs(self):
        """Every attribute and its value, in the order the reprs show them."""
        rows = [(field.name, _shown(getattr(self, field.name)))
                for field in fields(self)]
        return sorted(rows, key=lambda row: row[0] == "header")

    def _states(self):
        """A face with no compression state; the grid is only a drawing."""
        f = self._facts()
        step = max(1, -(-max(f["across"], f["down"]) // _MAX_CELLS))
        return np.zeros((-(-f["down"] // step), -(-f["across"] // step)),
                        np.int64)

    def __repr__(self) -> str:
        return meta_text(self._facts(), self._attrs())

    def _repr_html_(self) -> str:
        f, attrs = self._facts(), self._attrs()
        return meta_html(f, attrs, self._states(),
                         meta_text(f, attrs))


def _shown(value) -> str:
    """One attribute value on one line, never a whole list."""
    if value is None:
        return "\u2014"
    if isinstance(value, bytes):
        return _human(len(value))
    if isinstance(value, DType):
        return value.name
    if isinstance(value, list):
        return _shown_axis(value)
    if isinstance(value, str) and value.startswith("{"):
        # The reader has checked the JSON, but Python refuses an integer of
        # over 4300 digits.
        try:
            name = json.loads(value).get("name")
        except ValueError:
            name = None
        return f"{name if isinstance(name, str) and name else 'unnamed'} (PROJJSON)"
    return str(value)


def _shown_axis(steps) -> str:
    """The ends of a list of bands or time steps, with its length."""
    if not steps:
        return "[]"
    ends = steps[:1] if len(steps) == 1 else [steps[0], steps[-1]]
    shown = " \u2026 ".join(_shown_step(s) for s in ends)
    return f"{shown}  ({len(steps)})"


def _shown_step(step) -> str:
    """A short band text or a time coordinate with both interval endpoints."""
    if isinstance(step, str):
        text = repr(step[:80])[1:-1]
        return text[:79] + "\u2026" if len(step) > 80 or len(text) > 80 else text
    if isinstance(step, tuple):
        return f"{step[0]}/{step[1]}"
    return str(step)


def _native_info(source: _Source | None, header: Header | None = None):
    if header is not None and not isinstance(header, (bytes, bytearray,
                                                        memoryview)):
        raise TypeError(
            f"header must be bytes-like, got {type(header).__name__}")

    header_buf = (ffi.from_buffer("unsigned char[]", header)
                  if header is not None else ffi.NULL)
    result = ffi.new("rumi_metadata*")
    _check(lib.rumi_info(
        source.handle if source is not None else ffi.NULL,
        header_buf, len(header) if header is not None else 0, result))
    return result


def _metadata(source: _Source | None, header: Header | None) -> Metadata:
    result = _native_info(source, header)
    try:
        h = result.fields
        shape: tuple[int, ...] = (
            int(h.samples_per_pixel), int(h.image_length), int(h.image_width))
        if h.time_count > 1:
            shape = (int(h.time_count), *shape)

        has_source = bool(result.has_source)
        bands = None
        steps = None
        kind = None
        if has_source:
            bands = [ffi.string(result.band_texts[b]).decode("utf-8")
                     for b in range(result.band_text_count)]
            coords = [int(result.time[i]) for i in range(result.time_coords)]
            values = from_seconds_axis(coords, result.time_type)
            if result.time_type == INSTANT:
                steps = values
                kind = "instant"
            elif result.time_type == INTERVAL:
                steps = [(values[i], values[i + 1])
                         for i in range(0, len(values), 2)]
                kind = "interval"
            else:
                raise RuntimeError(
                    f"librumi returned invalid time_type {result.time_type}")

        crs = (int(result.epsg) or None) if has_source else None
        if crs is not None and result.crs_projjson != ffi.NULL:
            crs = ffi.string(result.crs_projjson).decode("utf-8")
        transform = None
        if has_source and crs is not None:
            transform = tuple(float(value) for value in result.transform)

        index_order = index_axes(
            h.frame_unit, h.samples_per_pixel, h.time_count)
        frames = int(h.tiles_across) * int(h.tiles_down)
        if "b" in index_order:
            frames *= int(h.samples_per_pixel)
        if "t" in index_order:
            frames *= int(h.time_count)

        return Metadata(
            header=bytes(ffi.buffer(result.blob, result.blob_size)),
            shape=shape,
            time_count=int(h.time_count),
            dtype=dtype_info(h.dtype),
            tile=(int(h.tile_length), int(h.tile_width)),
            frame_layout=layout_name(
                h.frame_unit, h.samples_per_pixel, h.time_count),
            index_order=index_order,
            frames=frames,
            bands=bands,
            time=steps,
            time_kind=kind,
            transform=transform,
            crs=crs,
            pixel_is_point=(bool(result.pixel_is_point)
                            if has_source else None),
        )
    finally:
        lib.rumi_metadata_free(result)


def info(source: InfoSource | None = None, *,
         header: Header | None = None) -> Metadata:
    """Inspect a source or header, validating their match when both are given.

    ``source`` may be a local path, remote URI or the file's bytes. Rumi reads
    its index, georeferencing and trailer, including band texts and time, and
    rebuilds its canonical external header.

    ``header`` is the bytes returned by ``write`` or an earlier source
    inspection. A header alone opens no source and contains only the fields
    required for reading. When both arguments are given, Rumi verifies that
    the rebuilt header matches ``header``.

    Returns ``Metadata``. Its ``shape`` follows ``(B, Y, X)`` or
    ``(T, B, Y, X)``, and ``tile`` is ``(height, width)``. ``crs`` is an EPSG
    integer, or the PROJJSON text of a CRS with no EPSG code. Without ``source``,
    the ``bands``, ``time``, ``time_kind``, ``transform``, ``crs`` and
    ``pixel_is_point`` fields are ``None``.
    """
    native_source = _Source(source) if source is not None else None
    try:
        return _metadata(native_source, header)
    finally:
        if native_source is not None:
            native_source.close()
