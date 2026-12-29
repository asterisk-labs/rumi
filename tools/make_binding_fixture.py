#!/usr/bin/env python3
"""Write the small shared fixtures used by the R and Julia tests."""

from __future__ import annotations

import argparse
from datetime import UTC, datetime
from pathlib import Path

import geozl
import numpy as np
import rumi


def predicted(*first: object, last: object = None) -> geozl.Chain:
    """Return a chain with a row predictor after the codecs given."""
    return geozl.chain(*first, geozl.Planar(), geozl.openzl.Zigzag(), last or geozl.openzl.Zstd())


def frames(data: np.ndarray) -> rumi.FrameTable:
    table = rumi.frames(
        data,
        "t b (row h) (col w) -> row col t b (h w)",
        tile_size=4,
    )
    for frame in table:
        frame.compressed = geozl.compress(frame.data, predicted())
    return table


UTM = (10.0, 0.0, 500000.0, 0.0, -10.0, 8000000.0)
# A CRS with no EPSG code: the PROJJSON pyproj writes for the MODIS grid,
# given as text so the fixtures need no pyproj.
MODIS = (463.3127, 0.0, -20015109.354, 0.0, -463.3127, 10007554.677)
SINUSOIDAL = (
    '{"$schema":"https://proj.org/schemas/v0.7/projjson.schema.json",'
    '"type":"ProjectedCRS","name":"unknown","base_crs":{"type":"Geogr'
    'aphicCRS","name":"unknown","datum":{"type":"GeodeticReferenceFra'
    'me","name":"unknown","ellipsoid":{"name":"unknown","radius":6371'
    '007.181}},"coordinate_system":{"subtype":"ellipsoidal","axis":[{'
    '"name":"Longitude","abbreviation":"lon","direction":"east","unit'
    '":"degree"},{"name":"Latitude","abbreviation":"lat","direction":'
    '"north","unit":"degree"}]}},"conversion":{"name":"unknown","meth'
    'od":{"name":"Sinusoidal"},"parameters":[{"name":"Longitude of '
    'natural origin","value":0,"unit":"degree","id":{"authority":"EPS'
    'G","code":8802}},{"name":"False easting","value":0,"unit":"metre'
    '","id":{"authority":"EPSG","code":8806}},{"name":"False northing'
    '","value":0,"unit":"metre","id":{"authority":"EPSG","code":8807}'
    '}]},"coordinate_system":{"subtype":"Cartesian","axis":[{"name":"'
    'Easting","abbreviation":"E","direction":"east","unit":"metre"},{'
    '"name":"Northing","abbreviation":"N","direction":"north","unit":'
    '"metre"}]}}'
)


def write(directory: Path, name: str, table: rumi.FrameTable,
          transform: tuple = UTM, crs: object = 32618) -> None:
    path = directory / f"{name}.rumi"
    header = rumi.write(
        path,
        table,
        bands=["B02", "B03", "B04"],
        time=[
            datetime(2026, 1, 1, tzinfo=UTC),
            datetime(2026, 1, 6, tzinfo=UTC),
        ],
        transform=transform,
        crs=crs,
    )
    (directory / f"{name}.header").write_bytes(header)
    print(path)


def geozl_cases() -> dict[str, tuple[np.ndarray, geozl.Chain]]:
    """Tiles the R and Julia tests rebuild by formula, and the chain of each."""
    b, y, x = np.indices((3, 48, 40))
    counts = (200 + b * 977 + y * 31 + x * 17
              + (x * 7919 + y * 104729 + b * 31) % 97).astype(np.uint16)
    y, x = np.indices((48, 40))
    reflectance = (((y * 131 + x * 71) % 1000) / 4000 + 0.1).astype(np.float32)
    holes = reflectance.copy()
    holes[(y * 40 + x) % 97 == 0] = np.nan
    # Exercises float16 ties, subnormals and NaNs.
    half = np.where(y == 0, 2048 + x % 8,
                    np.where(y == 1, (x - 20) / 3 * 2.0 ** -14,
                             ((y * 131 + x * 71) % 1000) / 7 - 60)).astype(np.float16)
    half[(y * 40 + x) % 89 == 0] = np.nan
    # int64 samples below 2^53, so R holds them exactly as doubles.
    wide = ((x * 7919 + y * 104729) % 1000 * 10**12 - 5 * 10**14).astype(np.int64)
    wide[(y * 40 + x) % 83 == 0] = -2**63
    y, x = np.indices((128, 128))
    radiance = (50 + 4000 * (x + y) / 254
                + (x * 7919 + y * 104729) % 61).astype(np.float32)
    return {
        "lossless": (counts, predicted()),
        "bands": (counts, geozl.chain(
            geozl.Delta(axis=0), geozl.Med(), geozl.openzl.Zigzag(),
            geozl.openzl.TransposeSplit(), geozl.openzl.Entropy())),
        "linear": (counts, predicted(geozl.QuantLinear(3), last=geozl.Pfor())),
        "linear-float": (reflectance, predicted(geozl.QuantLinear(0.01))),
        "log": (reflectance, predicted(geozl.QuantLog("1%"))),
        "sqrt": (radiance, predicted(geozl.QuantSqrt(0.5, a=25, b=2))),
        "sentinel": (counts, predicted(geozl.Nodata(200))),
        "nan": (holes, predicted(geozl.Nodata())),
        "half": (half, predicted(geozl.Nodata())),
        "int64": (wide, predicted(geozl.Nodata(-2**63))),
    }


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("directory", type=Path, nargs="+")
    args = parser.parse_args()

    t, b, y, x = np.indices((2, 3, 6, 8), dtype=np.uint16)
    data = t * 10000 + b * 1000 + y * 100 + x
    integer = frames(data)
    floating = frames(data.astype(np.float64) / 10)

    expected = {name: geozl.compress(tile, chain)
                for name, (tile, chain) in geozl_cases().items()}

    for directory in args.directory:
        directory.mkdir(parents=True, exist_ok=True)
        write(directory, "binding", integer)
        write(directory, "binding-f64", floating)
        write(directory, "binding-projjson", integer, MODIS, SINUSOIDAL)
        for name, frame in expected.items():
            (directory / f"geozl-{name}.frame").write_bytes(frame)


if __name__ == "__main__":
    main()
