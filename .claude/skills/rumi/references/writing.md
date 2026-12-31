# Writing

Sources: `bindings/python/rumi/_write.py`, `geozl/` and `_time.py`,
`core/src/write.cpp`, `core/src/geozl.cpp`, `core/src/trailer.cpp`,
`core/src/geokeys.cpp`, and the Georeferencing, Trailer and Header blob sections of
`SPEC.md`. Examples describe rumi 0.38.0, whose `rumi.geozl` links GeoZL 0.41.0.

## Contents

1. The pipeline
2. Compressing frames with GeoZL
3. Which neighbour a codec looks at
4. Lossy and NoData frames
5. What a payload must decode to
6. Band texts and time
7. Georeferencing
8. Headers and catalogs
9. Memory, parallel compression and failures

## 1. The pipeline

```text
array --rumi.frames--> FrameTable --you compress--> payloads --rumi.write--> header
```

Rumi checks structure (frame count, shapes, dtype, boolean values, band text, time and
CRS rules) and never decodes a payload. Compression, the choice of codecs and lossy
bounds belong to the caller, usually through `rumi.geozl`.
R has `rumi_geozl_chain` and `rumi_geozl_compress`, and Julia `Rumi.GeoZL`.

## 2. Compressing frames with GeoZL

```python
import rumi
from rumi import geozl

frames = rumi.frames(image, "b (row h) (col w) -> row col (b h w)", tile_size=256)
chain = geozl.chain(geozl.Planar(), geozl.openzl.Zigzag(), geozl.openzl.Zstd())
for frame in frames:
    frame.compressed = geozl.compress(frame.data, chain)

header = rumi.write("scene.rumi", frames, bands=bands, time=["2026-01-01"])
```

- A chain lists the codecs that a tile goes through, in order, and the last one stores it.
  It holds no state and does not depend on a tile, so build it once for every frame,
  clipped ones too, and share it between threads.
- Choose a chain with `geozl.profile(frame.data)` from the `geozl` package on interior
  frames that represent the product. It writes the frames `rumi.geozl` writes for the
  same GeoZL version. A chain of that package goes with its own `geozl.compress`, and
  `rumi.geozl.compress` refuses it.
- Every frame says which codecs made it, so chains may differ per frame. With tile frames
  a mask band can use its own,
  `chain = mask if frame.band == 3 else image`, with
  `mask = geozl.chain(geozl.Categorical())`.
- `Pfor()` or `Lanes()` at the end, alone or after `Planar()` and `openzl.Zigzag()`, makes
  frames that a GPU can decode if the samples have 1 or 2 bytes. `Lanes()` takes 4 too
  (`reading.md`).

## 3. Which neighbour a codec looks at

`Planar()`, `Med()`, `Average()` and `WpStatic()` predict each sample from the one before
it along the last axis and the one before it along `axis`, which is -2 by default.
`Delta()` takes only one of them, along the last axis by default. `axis` counts the axes
of `frame.data`, so its meaning follows the layout.

| Layout | `frame.data` | Last axis | Default `axis=-2` | Others to try |
| --- | --- | --- | --- | --- |
| `h w` | `(h, w)` | pixel on the left | row above | |
| `b h w`, `t h w` | `(B, h, w)` | pixel on the left | row above | `axis=0`, the band or step before |
| `h w b`, `h w t` | `(h, w, B)` | band or step before | pixel on the left | `axis=0`, the row above |
| `b t h w`, `t b h w` | `(B, T, h, w)` | pixel on the left | row above | `axis=0` and `axis=1` |
| `b h w t`, `t h w b` | `(B, h, w, T)` | inner band or step before | pixel on the left | `axis=1`, the row above |
| `h w b t`, `h w t b` | `(h, w, B, T)` | inner band or step before | outer one before | `axis=0` and `axis=1`, the row above and the pixel on the left |

`profile` tries the default and `axis=0`. In interleaved layouts try `Delta(axis=0)` and
`Delta(axis=1)` too, which look at the same band of another pixel.

## 4. Lossy and NoData frames

- `QuantLinear(4)` keeps every sample within 4 of its value, `QuantLog("1%")` within 1 % of
  it, and `QuantSqrt` follows the noise of a sensor. They go first in the chain, or right
  after `Nodata`. A `(6, 600, 520)` product written as `b h w` frames with
  `QuantLinear(4)` read back with a worst error of 4.
- A quantizer reads each frame to choose its steps, so one chain serves the whole product.
- `Nodata(-9999)` goes first. Its samples come back exactly and stay out of the error. NaN
  needs no `Nodata` before a quantizer, and an infinity is refused unless `Nodata` marks it.
- `Wavelet` and `EcL1C`, `EcL2A`, `EcLandsatL1` and `EcLandsatL2` compress all the bands of
  a satellite image in one `b h w` frame, within the root mean square error given as `rmse`.
- Rumi stores no NoData value, scale or offset. Keep them in the catalog, or as integer
  GeoZL coefficients inside each frame, which only the `geozl` package writes
  (`geozl.compress(..., coeffs=[[10000, 0]])`); Rumi carries them without reading them.

## 5. What a payload must decode to

The reader decodes each frame with OpenZL plus every GeoZL codec (GeoZL is linked into
`librumi`), then requires one numeric output stream whose element width is the file's
decoded sample width (or the registered component width for complex types) and whose
byte size matches the frame's decoded samples (`plan.cpp`). Boolean frames contain only
the byte values zero and one.

| Payload | Result at read time |
| --- | --- |
| `rumi.geozl.compress(frame.data, ...)` or `geozl.compress(frame.data, ...)` | reads |
| same bytes through another dtype of an accepted width (`frame.data.view(np.int16)`) | reads |
| complex samples as components (`frame.data.view(np.float64)` for `complex128`) | reads |
| plain OpenZL frame (`openzl.ext`, standard codecs only) | reads |
| lossy GeoZL frame | reads, within its bound |
| arbitrary bytes | `OSError: rumi: OpenZL decode failed: Code: Unknown header ...` |
| a uint8 view of uint16 samples | `OSError: rumi: unexpected frame output (type 4, width 1, size 16384; expected numeric width 2, size 16384)` |
| samples of a smaller frame | `OSError: rumi: unexpected frame output (type 4, width 2, size 16128; expected numeric width 2, size 16384)` |
| a custom OpenZL codec | `NotImplementedError: rumi: file uses an unknown OpenZL custom codec (CTid N)` |
| a GeoZL codec newer than the linked GeoZL | `NotImplementedError: rumi: file uses a geozl codec this build lacks, update geozl (CTid N)` |

Decode failures raise a `rumi.RumiError` of kind `"decode"`, which is an `OSError`. An
unknown codec raises kind `"unsupported"`, which is a `NotImplementedError`.

Each payload must be non-empty and below 4 GiB (its size is a `uint32`). The linked
OpenZL accepts frame format versions up to 27
(`rumi._ffi.lib.rumi_openzl_format_version()`).

## 6. Band texts and time

Every file names each band and labels each time step. Both are required, and both go in
the trailer after the frames, so they never move a frame and a read never opens them.

```python
bands = ["B4, Red, 664.5nm (S2A) / 665nm (S2B)", "B8, NIR, 835.1nm (S2A) / 833nm (S2B)"]
rumi.write("scene.rumi", frames, bands=bands, time=["2026-01-01"])
rumi.write("cube.rumi", cube_frames, bands=bands,
           time=["2026-01-01", "2026-02-01", "2026-03-01"])
rumi.write("cube.rumi", cube_frames, bands=bands,
           time=[("2026-01-01", "2026-01-16"), ("2026-02-01", "2026-02-15"),
                 ("2026-03-01", "2026-03-10")])
```

- `bands` is a list of `str`, one per band in band order. Each text is non-empty, free of
  NUL, at most 65535 bytes of UTF-8, and different from the others. The recommended text
  gives the band name, a short description and the wavelength, as in Earth Engine's band
  tables. Rumi stores the text and never interprets it.
- A time entry is a `datetime.date`, a `datetime.datetime`, ISO text or a
  `numpy.datetime64`. ISO text is `YYYY-MM-DD`, or a date and `HH:MM[:SS[.000]]` joined
  by `T` or a space, with an optional `Z` or offset (`+02`, `+0200`, `-02:00`). R and
  Julia use the same grammar, so `"20250808"` and `"2025-08-08T10"` are refused
  everywhere. The outer value is a list (or other iterable) with one entry per step; a
  `(start, end)` tuple is one interval. A step without a single instant, such as
  a DEM or an annual composite, takes an interval.
- UTC, whole seconds. Naive datetimes are UTC; aware datetimes and ISO offsets are
  converted (`"2026-01-03T10:30:00+02:00"` is stored as 08:30 UTC). A fraction of a second
  other than zero is refused.
- Instants never decrease. Intervals have `start < end` and may meet or leave gaps, but
  never overlap.
- Storage is days when every coordinate is a whole UTC day, else seconds, as residuals
  from a straight line. A regular series costs nothing beyond the fixed 28 bytes and the
  band texts.
- `rumi.info(source=...)` returns `bands` and `time`: each whole-day coordinate as
  `datetime.date` and others as UTC `datetime`; intervals come back as tuples and
  `time_kind` says which. The header carries neither.

| `bands=` | Error |
| --- | --- |
| missing | `TypeError: write() missing 1 required keyword-only argument: 'bands'` |
| two texts for three bands | `ValueError: a file with 3 bands needs one text per band; got 2` |
| `"B4, Red"` | `TypeError: bands is a list with one text per band; wrap a single text as bands=['B4, Red']` |
| a repeated text | `ValueError: the 1st and 3rd bands have the same text` |
| `""` | `ValueError: the 2nd band has an empty text` |
| a text with `"\x00"` | `ValueError: band 1 text contains a NUL character, which a C string cannot carry` |
| a text over 65535 bytes | `ValueError: band 0 text exceeds the 65535 bytes a trailer stores` |

| `time=` | Error |
| --- | --- |
| `None` | `TypeError: every file labels its time steps; pass one date per step, or a (start, end) pair for a step without a single instant` |
| one entry for three steps | `ValueError: an instant axis needs one entry per time step, so 3 of them; got 1` |
| `"2026-01-01"` | `TypeError: time is a list with one entry per time step; wrap a single coordinate as time=['2026-01-01']` |
| `("2026-01-01", "2026-01-02")` | `TypeError: a tuple is one step's start and end, so it cannot be the list of steps; wrap it as time=[(start, end)]` |
| instants mixed with pairs | `ValueError: a file records one kind of time step, so the list is either all plain coordinates (instants) or all pairs (intervals), not a mix` |
| microseconds | `ValueError: 2026-01-01T00:00:00.000005 carries a fraction of a second; rumi records whole seconds; round the value before writing` |
| decreasing instants | `ValueError: the 2nd time step goes backwards` |
| overlapping intervals | `ValueError: the 1st time step ends after the 2nd starts; rumi records steps that meet or leave a gap, never steps that overlap` |
| an interval whose end is not after its start | `ValueError: the 1st time step starts at or after it ends, so it covers nothing` |
| integers | `TypeError: a time coordinate is a date, a datetime or an ISO string, got int` |
| `"20250808"` | `ValueError: '20250808' is not an ISO date or datetime` |

## 7. Georeferencing

```python
from affine import Affine

rumi.write("scene.rumi", frames, bands=bands, time=time,
           transform=src.transform, crs=src.crs)            # a rasterio dataset
rumi.write("scene.rumi", frames, bands=bands, time=time,
           transform=Affine.from_gdal(*geotransform), crs=32718)
```

- `transform` is `(x_res, row_rot, x_origin, col_rot, y_res, y_origin)`, the order of
  rasterio's `Affine`. A GDAL geotransform `(x_origin, x_res, row_rot, y_origin, col_rot,
  y_res)` must be converted first. Fewer than six values raise `ValueError: a transform is
  six coefficients ...`.
- `crs` is an EPSG code from 1 to 4294967295, given as an `int`, `"EPSG:4326"`, `"4326"`,
  or an object with `to_epsg()` (rasterio and pyproj CRS). Zero is refused (`crs must be
  an EPSG code from 1 to 4294967295, got 0`). A code missing from the bundled EPSG table,
  newer than it or deprecated, is stored as PROJJSON through pyproj; without pyproj it
  raises `EPSG:4001 is not a projected or geographic CRS`.
  Any other CRS, such as `"ESRI:54009"`, a PROJ string or WKT, goes through pyproj: one
  with an EPSG code is stored as the code, and one without is stored as PROJJSON at the
  end of the trailer, which leaves the header and every frame where they were. Without
  pyproj that raises `crs 'ESRI:54009' is not an EPSG code; rumi stores it as PROJJSON,
  which needs pyproj`, but PROJJSON text is stored as given. The core checks the
  PROJJSON and takes the model from its `type`: only a 2-D geographic or projected CRS
  is stored, and compound, vertical, geocentric and engineering CRSs raise `the CRS
  definition is of type CompoundCRS; rumi stores a 2-D geographic or projected CRS`.
  R does the same through the optional sf package and Julia through `using ArchGDAL`;
  PROJJSON text needs neither.
- `transform` and `crs` travel together. Without them the file records undefined
  georeferencing, and `Metadata.transform` and `Metadata.crs` are `None`.
- `pixel_is_point=True` records PixelIsPoint; the default is PixelIsArea.
- Georeferencing occupies a fixed 160 bytes, so it never moves the frame data.

## 8. Headers and catalogs

- `header` is `32 + ceil(N * count_bits / 8)` bytes. Files with equal structure and equal
  frame sizes have equal headers.
- It holds image and tile sizes, band and time counts, sample type, frame unit and frame
  sizes. It holds no band texts, time, transform, CRS or NoData.
- Store it next to the path: a binary column in Parquet or Arrow, a database blob, or a
  sidecar file. The public fixtures use `headers/<name>.header` beside
  `data/<name>.rumi`.
- `rumi.info(header=h)` describes it without I/O; `rumi.info(source=p).header` rebuilds
  it from a local or remote file.

## 9. Memory, parallel compression and failures

- There is no streaming or append writer. The input array, every frame array and every
  payload live in memory until `write`. Split products larger than memory into several
  files.
- `rumi.geozl` releases the GIL, so threads compress in parallel and share one chain:

```python
from concurrent.futures import ThreadPoolExecutor

chain = geozl.chain(geozl.Planar(), geozl.openzl.Zigzag(),
                    geozl.openzl.TransposeSplit(), geozl.openzl.Zstd())

with ThreadPoolExecutor(8) as pool:
    payloads = pool.map(lambda frame: geozl.compress(frame.data, chain), frames)
    for frame, payload in zip(frames, payloads):
        frame.compressed = payload
```

  On a `(4, 4096, 4096)` product eight threads took a fifth of the serial time and
  wrote the same bytes.
- `write` validates everything it can before opening the file, then opens it with
  truncation. A failure after that removes the file, including a file that existed
  before, so write under a new name and rename.
- The writer also refuses with `expected 4 (b h w) frames for this grid, got 3`, `the
  1st frame has an empty payload`, `the Nth frame is X bytes, over the uint32 the header
  holds`, `N variable-size frames need an expanded index larger than this reader
  accepts` (above 5,592,405 frames of varying size), and `band texts exceed the trailer
  size a reader accepts` (67108864 bytes).
