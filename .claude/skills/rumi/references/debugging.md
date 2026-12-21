# Debugging

Messages below describe rumi 0.37.0 (GeoZL 0.38.0).
Numeric values inside them vary; match on the text. Pattern messages are in
`patterns.md` section 7 and `time=` messages in `writing.md` section 6.

The prefix names the builtin class to catch. Invalid requests raise it directly. Every
other library failure raises a `rumi.RumiError` that also derives from it, and its
`.kind` names the failure (`python-api.md` section 11).

## Contents

1. Error lookup
2. Library loading and editable installs
3. Inspecting files, headers and plans
4. Reporting security issues

## 1. Error lookup

### Loading

| Message (excerpt) | Cause | Fix |
| --- | --- | --- |
| `OSError: librumi is not bundled; set RUMI_LIB to its path` | no bundled library and no explicit `RUMI_LIB` | `pip install rumi-eo`, run `make python`, or set `RUMI_LIB` |
| `ImportError: librumi C interface does not match this binding` | `RUMI_LIB` or a stale library from another checkout | unset `RUMI_LIB`, rebuild with `make python` |
| `editable install check failed: import rumi loaded ..., expected ...` | another `rumi` distribution shadows the checkout | uninstall it, rerun `make python` |
| `editable install check failed: native library is X, expected Y` | staged library older than `VERSION` | `make python` |

### Building frames and writing

| Message (excerpt) | Cause | Fix |
| --- | --- | --- |
| `TypeError: dtype <U1 is not supported by rumi's NumPy writer` | type outside the registry | cast to a registered writable type (`dtypes.md`) |
| `ValueError: expected 4 (b h w) frames for this grid, got 3` | `FrameTable(...)` with the wrong number of frames | cut one frame per index position (`patterns.md` section 4) |
| `ValueError: frame K at row R col C has shape S, expected E` | a hand-cut frame in the wrong order or shape | follow the frame order; clip edge frames |
| `TypeError: frame 0 must be bytes-like, got int` / `ValueError: the 1st frame has an empty payload` | bad payload assignment | assign the bytes GeoZL returned |
| `KeyError: "'data' is not assignable, only 'compressed' is"` | assigning another column | only `tf["compressed"] = ...` |
| `AttributeError: this frame holds every axis and is identified by its cell; use 'cell'` | `frame.tile` on a cell frame | use `frame.cell` |
| `AttributeError: this frame holds every band and has no separate band index` | `frame.band` on a cell frame | the band is an axis of `frame.data` |
| `ValueError: 1 of 16 frames have no payload, first is 0; compress every frame before writing` | missing payloads | compress every frame |
| `ValueError: transform and a CRS must be given together` | only one of them | pass both, or neither |
| `ValueError: a transform is six coefficients (x_res, row_rot, x_origin, col_rot, y_res, y_origin), got 5` | short transform | pass six values in `Affine` order |
| `ValueError: crs 'ESRI:54009' is not an EPSG code; rumi stores it as PROJJSON, which needs pyproj` | a CRS with no EPSG code, pyproj missing | install pyproj, or pass an EPSG code |
| `ValueError: crs 'unknown' is a Compound CRS; rumi stores a 2-D geographic or projected CRS` | compound, 3-D, geocentric or engineering CRS | its 2-D horizontal part |
| `ValueError: EPSG:99999 is not a projected or geographic CRS` | unknown or unsupported code | a projected or geographic EPSG code |
| `OSError: could not open s3://bucket/x.rumi for writing: No such file or directory` | remote write target | write locally, then upload |

### Reading

| Message (excerpt) | Cause | Fix |
| --- | --- | --- |
| `TypeError: source must be path-like or bytes-like` | unsupported source object | pass one path, URI, or bytes-like object; use `read_many` for a sequence |
| `TypeError: read needs one bytes-like header` | missing or `str` header | pass the header bytes |
| `ValueError: bad magic` / `ValueError: blob size does not match frame count` | not a header blob, or a truncated one | rebuild with `rumi.info(source=...).header` |
| `ValueError: frame data needs 544743 bytes, source has 490914` | header of another file, or a truncated file | pair the right header; check the download |
| `OSError: rumi: OpenZL decode failed: Code: Source size too small` or `Unknown header` | header of another file, or corrupt payload bytes | `rumi.info(source=..., header=...)` to check the pair |
| `OSError: rumi: unexpected frame output (type 4, width 1, size 16384; expected numeric width 2, size 16384)` | payload compressed from other bytes than `frame.data` | recompress `frame.data` (`writing.md` section 5) |
| `NotImplementedError: rumi: file uses an unknown OpenZL custom codec (CTid N)` | a frame graph with a codec Rumi does not link | recompress with standard OpenZL or GeoZL codecs |
| `NotImplementedError: rumi: file uses a geozl codec this build lacks, update geozl (CTid N)` | frame written by a newer GeoZL | upgrade Rumi |
| `ValueError: bands selects the 5th band, but this file has 4` / `ValueError: time selects the 4th time step, but this file has 3` | position outside the axis, or a `range` past it | zero-based positions within the axis |
| `ValueError: bands selects no band` | an empty list or `range` | pass `None` for all, or at least one position |
| `TypeError: bands takes a list or a range, not a tuple` | a tuple selection | `[1, 3]` for two positions, `range(1, 3)` for a range |
| `TypeError: bands takes an integer, a list, a range or a 1-D integer array, got str` | another type, or a 2-D or float array | an `int`, a list, a `range` or a 1-D integer array |
| `TypeError: window: expected four integers (row, column, height, width)` | a `str`, or not four values | `(row, column, height, width)` as a tuple, list or 1-D array |
| `ValueError: the window extends past the image, which is 1000 rows by 1000 columns` / `ValueError: the window starts before the image` | window outside the image | clamp the window |
| `ValueError: b > 1 needs b in the pattern` | output pattern drops an axis longer than one | select one position or keep the axis |
| `ValueError: unknown framework 'cupy'; expected ...` | unsupported framework | choose `numpy`, `torch`, `jax`, `tensorflow`, or `dlpack` |
| `RuntimeError: this RumiArray was already exported` | second export of one result | keep the first array or tensor |
| `TypeError: FRAMEWORK cannot represent rumi dtype ...` | dtype outside that framework's exact subset | choose a compatible framework or consume `dlpack` yourself |
| `TypeError: JAX cannot represent ... while jax_enable_x64 is disabled` | a 64-bit dtype under JAX's default configuration | enable JAX x64 before the read |

### Batches

| Message (excerpt) | Cause | Fix |
| --- | --- | --- |
| `TypeError: read_many takes a sequence of sources; use read for one` | one source | a list of sources |
| `TypeError: read_many needs one header per source` | one header for all | repeat the header per source |
| `ValueError: sources and windows length mismatch: 2 vs 1` | fewer windows than sources | one window per source |
| `ValueError: windows[1]: every window must be the same size; got 9x9 after 8x8` | mixed sizes | one size per call |
| `ValueError: item 2: dtype mismatch` (also tile size, band count, time step count) | incompatible files | batch compatible files separately |
| `ValueError: item 2: frame layout mismatch, 'h w' against 'b h w'` | tile and cell layouts mixed | batch per layout family |
| `ValueError: item 2: image is 96x160, not 96x96; pass windows to read images of different sizes` | whole images of different sizes | pass `windows` |
| `ValueError: item 2: the window extends past the image, which is 96 rows by 96 columns` | window outside that item's image | clamp per item |
| `TypeError: windows: an array holds one (row, column, height, width) row per source, got shape (2, 3)` | a `windows` array that is not `(n, 4)` | one row of four integers per source |
| `ValueError: n > 1 needs n in the pattern` | custom pattern without `n` | add `n` |

### Sources and transport

| Message (excerpt) | Cause | Fix |
| --- | --- | --- |
| `OSError: could not open missing.rumi: missing.rumi: No such file or directory` | local path | check the working directory |
| `OSError: could not resolve /vsizip/x.zip/a.rumi: unsupported virtual filesystem '/vsizip/'; ...` | unsupported VSI handler | extract, or use `/vsisubfile/` for stored members |
| `OSError: transport read failed at 560: https://...: HTTP 404: ... NoSuchKey ...` | missing remote object | check the URI |
| `OSError: could not open https://...: https://...: HTTP 404: ...` | `rumi.info(source=...)` on a missing object | check the URI |
| `OSError: transport read failed at 560: /vsis3/...: no AWS credentials; set AWS_ACCESS_KEY_ID and AWS_SECRET_ACCESS_KEY, install a custom provider, or set AWS_NO_SIGN_REQUEST=YES for a public object` | no credentials | configure credentials (`reading.md` section 2) |
| `HTTP Error 403: Forbidden` from `urllib` on `data.source.coop` | no `User-Agent` on your own download | send a `User-Agent` header |

### Metadata, threads and limits

| Message (excerpt) | Cause | Fix |
| --- | --- | --- |
| `ValueError: info needs a source, a header, or both` | no argument | pass `source=` or `header=` |
| `TypeError: header must be bytes-like, got str` | text header | bytes |
| `ValueError: external header does not match source` | stale or foreign header | rebuild it from the source |
| `RuntimeError: thread count is pinned at 4, not 8` | pool already started | configure before the first parallel read, or use a new process |
| `RuntimeError: checksum verification is pinned at 0, not 1` | a frame was already decoded | configure before the first read, or use a new process |
| `ValueError: num_threads must be in [1, 1024]` / `TypeError: num_threads must be an integer, got 1.5` | bad count | an `int` in range |
| `ValueError: selecting every time step is past what this reader will allocate; pass the steps you want` | `time=None` on a file with very many steps | pass the steps you want |
| `ValueError: that window reaches N frames, past the N bytes of ranges this reader will allocate` | `rumi_plan_ranges` over a huge window of tile frames | smaller windows, or raise `rumi_set_max_frame_bytes` |
| `ValueError: a decoded frame is past the size limit for this reader` | a frame above 1 GiB decoded | smaller tiles, or raise the limit from C |

## 2. Library loading and editable installs

```python
import rumi
from rumi._ffi import ffi, lib

print(rumi.__version__, rumi.__file__)
print(ffi.string(lib.rumi_version_string()).decode(), lib.rumi_api_version())
print(lib.rumi_openzl_format_version(), lib.rumi_get_max_frame_bytes())   # 27 1073741824
```

- The library is found through `RUMI_LIB`, then `rumi/_lib/`.
- `python tools/check_editable.py` checks that a checkout's editable install loads the
  checkout's module and a native library with the same version.
- For C applications link `core/build/librumi` (`c-api.md` section 2), not the renamed
  copy under `rumi/_lib/`.

## 3. Inspecting files, headers and plans

- `rumi.info(source=path)` prints shape, dtype, tile, layout, index order, frame count,
  band texts, time, transform and CRS; `rumi.info(header=h)` does the same from the
  header alone.
- `print(frames)` shows each frame's shape and payload size before writing;
  `frames.to_pandas()` gives the same as a DataFrame.
- To see which byte ranges a read would fetch, call `rumi_plan_ranges` from C
  (`c-api.md` section 4). From Python it is reachable only through the private cffi layer:

```python
from rumi._ffi import ffi, lib
from rumi._native import _Spec

spec = _Spec(header)
out, count = ffi.new("rumi_range**"), ffi.new("size_t*")
bands = ffi.new("int[]", [3])                                  # 1-based
assert lib.rumi_plan_ranges(spec.handle, ffi.NULL, 0, bands, 1,
                            10, 64, 20, 64, out, count) == 0   # y_off, y_size, x_off, x_size
ranges = [(out[0][i].offset, out[0][i].length) for i in range(count[0])]
lib.rumi_free(out[0])
```

- The independent reader in `format.md` section 8 decodes single frames with GeoZL,
  which separates a bad header from a bad payload.

## 4. Reporting security issues

Malformed files, headers or frames that crash, hang, read out of bounds, corrupt data
silently or exhaust resources are security issues. Report them privately to
`hello@asterisk.coop` with `[rumi security]` in the subject, including the version,
platform, impact and a reproducer.
