"""Regenerate the versioned fuzz corpora with valid OpenZL frames."""

import datetime as dt
import pathlib
import shutil
import sys

import geozl
import numpy as np

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]
                       / "bindings" / "python"))

import rumi  # noqa: E402
from rumi._write import write_frames  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parents[1]
UTM = (10.0, 0.0, 500000.0, 0.0, -10.0, 4600000.0)
# A CRS with no EPSG code, which takes pyproj to write and ends the trailer.
MODIS = (463.3127, 0.0, -20015109.354, 0.0, -463.3127, 10007554.677)
SINUSOIDAL = "+proj=sinu +R=6371007.181 +units=m +no_defs"

# Real band texts give the fuzzer lengths and multibyte UTF-8 to mutate.
TEXTS = ["B4, Red, 664.5nm (S2A) / 665nm (S2B)", "R\u00e9flectance, 842 nm",
         "VV"]
FIRST_DAY = dt.date(2024, 1, 1)

CASES = [
    ("image_tile",    (1, 16, 16),    8, "b (row h) (col w) -> row col b (h w)", {}),
    ("image_planar",  (3, 16, 16),    8, "b (row h) (col w) -> row col (b h w)",
     {"transform": UTM, "crs": 32630}),
    ("image_chunky",  (3, 16, 16),    8, "b (row h) (col w) -> row col (h w b)", {}),
    ("image_projjson", (2, 16, 16),   8, "b (row h) (col w) -> row col (b h w)",
     {"transform": MODIS, "crs": SINUSOIDAL}),
    ("image_dated",   (2, 16, 16),    8, "b (row h) (col w) -> row col (b h w)",
     {"time": ["2024-08-25"]}),
    ("image_ragged",  (2, 20, 26),    8, "b (row h) (col w) -> row col (b h w)", {}),
    ("cube_bt",       (3, 2, 16, 16), 8, "t b (row h) (col w) -> row col (b t h w)",
     {"time": ["2024-05-01", "2024-06-01", "2024-07-01"]}),
    ("cube_tb",       (3, 2, 16, 16), 8, "t b (row h) (col w) -> row col (t b h w)", {}),
    ("cube_index_bt", (3, 2, 16, 16), 8, "t b (row h) (col w) -> row col b t (h w)", {}),
    ("cube_index_tb", (3, 2, 16, 16), 8, "t b (row h) (col w) -> row col t b (h w)", {}),
    ("cube_chunky",   (3, 2, 16, 16), 8, "t b (row h) (col w) -> row col (h w t b)", {}),
    ("cube_spans",    (2, 2, 16, 16), 8, "t b (row h) (col w) -> row col (b t h w)",
     {"time": [("2024-05-01", "2024-06-01"), ("2024-07-01", "2024-08-01")]}),
    ("cube_one_band", (4, 1, 16, 16), 8, "t b (row h) (col w) -> row col (t b h w)",
     {"time": ["2024-05-01", "2024-06-01", "2024-07-01", "2024-08-01"]}),
    ("cube_clocked",  (2, 1, 16, 16), 8, "t b (row h) (col w) -> row col (t b h w)",
     {"time": ["2024-05-01T06:30:00Z", "2024-05-02T06:31:00Z"]}),
]


# Definitions readers refuse, swapped into the trailer of the PROJJSON seed so
# the fuzzer starts from each check of the JSON scan. The geographic one
# disagrees with the projected GeoKeys of that seed.
HOSTILE_CRS = {
    "crs_deep": b'{"type":"ProjectedCRS","a":' + b"[" * 40 + b"]" * 40 + b"}",
    "crs_unterminated": b'{"type":"ProjectedCRS","name":"x}',
    "crs_bad_escape": b'{"type":"ProjectedCRS","name":"\\x"}',
    "crs_nul_escape": b'{"type":"ProjectedCRS","name":"\\u0000"}',
    "crs_surrogate": b'{"type":"ProjectedCRS","name":"\\ud800\\u0041"}',
    "crs_compound": b'{"type":"CompoundCRS","name":"x","components":[]}',
    "crs_geographic": (
        b'{"type":"GeographicCRS","name":"MODIS Sphere","datum":{"type":"Geod'
        b'eticReferenceFrame","name":"unknown","ellipsoid":{"name":"unknown","'
        b'radius":6371007.181}},"coordinate_system":{"subtype":"ellipsoidal","'
        b'axis":[{"name":"Longitude","abbreviation":"lon","direction":"east","'
        b'unit":"degree"},{"name":"Latitude","abbreviation":"lat","direction":'
        b'"north","unit":"degree"}]}}'),
}


def hostile_crs(files: pathlib.Path) -> int:
    """Write each refused definition into a copy of the PROJJSON seed."""
    path = files / "image_projjson"
    seed = path.read_bytes()
    text = rumi.info(source=path).crs.encode()
    head = seed[:-(2 + len(text))]
    assert seed[len(head):len(head) + 2] == len(text).to_bytes(2, "little")
    for name, crs in HOSTILE_CRS.items():
        (files / name).write_bytes(head + len(crs).to_bytes(2, "little") + crs)
    return len(HOSTILE_CRS)


def build(out_files: pathlib.Path, out_header: pathlib.Path) -> int:
    for name, shape, tile, pattern, kw in CASES:
        arr = np.arange(int(np.prod(shape)), dtype=np.uint16).reshape(shape)
        tf = rumi.frames(arr, pattern, tile)
        graphs = {}
        for frame in tf:
            graph = graphs.get(frame.data.shape)
            if graph is None:
                graph = graphs[frame.data.shape] = geozl.graph(
                    frame.data, "planar>zigzag>zstd")
            frame.compressed = geozl.compress(frame.data, graph=graph)
        path = out_files / name
        days = [FIRST_DAY + dt.timedelta(days=t) for t in range(tf.time_count)]
        labels = {"bands": TEXTS[:tf.bands], "time": days}
        blob = write_frames(path, tf["compressed"], tf, **{**labels, **kw})
        (out_header / name).write_bytes(blob)
    return len(CASES) + hostile_crs(out_files)


def main() -> int:
    seeds = ROOT / "fuzz" / "replay"
    targets = ("info", "header", "read")
    for target in targets:
        d = seeds / target
        d.mkdir(parents=True, exist_ok=True)
        for old in d.glob("seed_*"):
            old.unlink()

    staged = ROOT / "fuzz" / "replay" / ".staging"
    if staged.exists():
        shutil.rmtree(staged)
    (staged / "files").mkdir(parents=True)
    (staged / "header").mkdir(parents=True)
    n = build(staged / "files", staged / "header")
    for target in targets:
        src = "files" if target in ("info", "read") else "header"
        for f in sorted((staged / src).iterdir()):
            (seeds / target / f"seed_{f.name}").write_bytes(f.read_bytes())
    shutil.rmtree(staged)
    print(f"wrote {n} seeds into " + ", ".join(str(seeds / t) for t in targets))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
