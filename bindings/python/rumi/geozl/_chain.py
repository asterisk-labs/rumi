# tools/sync_chains.py copies this file from GeoZL. Change it there.

import math
from collections.abc import Iterable, Mapping
from dataclasses import fields
from typing import Any

import numpy as np

from .._ffi import _check, ffi, lib
from . import _chain_codecs, openzl
from ._chain_codecs import Codec, Group

CODECS = _chain_codecs.CODECS + openzl.CODECS

# JSON has no infinity, so a list holds the text that Zarr writes for one.
_INFINITIES = {math.inf: "Infinity", -math.inf: "-Infinity"}


def _plain(value: Any) -> Any:
    """Return an argument of a codec as JSON holds it."""
    if isinstance(value, Group):
        return {f.name: _plain(getattr(value, f.name)) for f in fields(value)}
    if isinstance(value, tuple):
        return [_plain(item) for item in value]
    return _INFINITIES.get(value, value)


class Chain(tuple[Codec, ...]):
    """The codecs that a tile goes through, in order.

    ``rumi.geozl.chain`` returns one. It holds no state, so it can be compared,
    pickled and shared by threads.
    """

    __slots__ = ()

    def __new__(cls, codecs: Iterable[Codec]) -> "Chain":
        chain = super().__new__(cls, codecs)
        for codec in chain:
            if not isinstance(codec, Codec):
                raise TypeError("a chain takes the codecs of rumi.geozl and of "
                                "rumi.geozl.openzl, such as rumi.geozl.Planar(), got "
                                f"{codec!r}")
        _check(lib.rumi_geozl_chain_check(chain._to_c(), len(chain)))
        return chain

    def __repr__(self) -> str:
        return f"rumi.geozl.chain({', '.join(map(repr, self))})"

    def to_list(self) -> list[dict[str, Any]]:
        """Return the chain as a list that JSON can hold."""
        return [{"name": codec._name()}
                | {f.name: _plain(value) for f in fields(codec)
                   if (value := getattr(codec, f.name)) is not None}
                for codec in self]

    @classmethod
    def from_list(cls, items: Iterable[Mapping[str, Any]]) -> "Chain":
        """Return the chain that ``to_list`` wrote."""
        types = {codec._name(): codec for codec in CODECS}
        chain = []
        for item in items:
            args = dict(item)
            name = args.pop("name", None)
            if name not in types:
                raise ValueError(f"there is no codec {name!r}")
            if args.get("value") in _INFINITIES.values():
                args["value"] = float(args["value"])
            if "groups" in args:
                args["groups"] = [Group(**group) for group in args["groups"]]
            chain.append(types[name](**args))
        return cls(chain)

    def _to_c(self, dtype: np.dtype | None = None) -> Any:
        """Return an array of rumi_geozl_codec, with nodata as a sample of dtype."""
        out = ffi.new("rumi_geozl_codec[]", len(self))
        for codec, c in zip(self, out, strict=True):
            c.kind = codec._kind
            codec._fill(c, dtype)
        return out


def chain(*codecs: Codec) -> Chain:
    """Join codecs into a chain for ``rumi.geozl.compress``.

    A tile goes through them in the order they are written, and the last one
    stores it. One chain serves tiles of different shapes.

    >>> rumi.geozl.chain(rumi.geozl.Planar(), rumi.geozl.openzl.Zigzag(), rumi.geozl.Pfor())
    rumi.geozl.chain(rumi.geozl.Planar(), rumi.geozl.openzl.Zigzag(), rumi.geozl.Pfor())
    """
    return Chain(codecs)
