# Changelog

Notable user-visible changes are recorded here.

## [Unreleased]

## [0.38.1] - 2026-12-31

### Added

- The JavaScript reader now runs in Safari and Node.js 22. Without WebAssembly
  Memory64, each decoded frame must be smaller than 512 MiB.

### Changed

- Rumi now builds with GeoZL 0.41.0.

### Fixed

- `QuantSqrt` preserves integers when their error bound is below one.
- In Python, `rumi.geozl.compress` accepts tiles with unaligned memory, such as an array
  mapped after a file header.
- R chains accept bit64 `integer64` numbers and refuse one that a double cannot hold
  exactly. They used to read another number when bit64 was not loaded.

## [0.38.0] - 2026-12-30

### Breaking

- Chains of codecs replace the text recipes and the graphs of GeoZL. With
  `from rumi import geozl`,
  `geozl.chain(geozl.Planar(), geozl.openzl.Zigzag(), geozl.Pfor())` lists the codecs in
  order and `geozl.compress(tile, chain)` runs them. A chain does not depend on a tile, so
  one serves every frame of a file, clipped ones too, and threads can share it.
  `graph` and its objects are gone in Python, R and Julia, with `width`, `planes`,
  `error` and `nodata`. The format of a Rumi file does not change.
  [From recipes to chains](https://github.com/asterisk-labs/geozl/blob/main/docs/compatibility.md#from-recipes-to-chains)
  gives the chain of each recipe.
- In C, `rumi_geozl_compress` takes the chain as an array of `rumi_geozl_codec` and the
  shape of the tile. `rumi_geozl_graph_open`, `rumi_geozl_graph_error` and
  `rumi_geozl_graph_close` are gone.

### Security

- Malformed or conflicting `Content-Range` headers are refused before any byte is stored.

### Added

- Python, R and Julia have every codec of GeoZL and, under `openzl`, those of OpenZL, with
  the names and the arguments of the GeoZL packages.
- `Wavelet` compresses all the bands of a satellite image in one frame, within the root mean
  square error that you give. `EcL1C`, `EcL2A`, `EcLandsatL1` and `EcLandsatL2` give its
  groups of bands for Sentinel-2 and for Landsat 8 and 9. Its `uint16` frames decode on the
  GPU.
- `device="cuda"` now also reads on NVIDIA GPUs on Windows and, with PyTorch for AMD, on AMD
  GPUs on Linux x86-64. `device="xpu"` reads on Intel GPUs on Linux and Windows. The samples
  go into memory that PyTorch uses without a copy.
- In C, `RUMI_DEVICE_ROCM` opens an AMD GPU and `rumi_gpu_create_sycl` an Intel one.
- In C, `rumi_geozl_chain_check` checks a chain without a tile and `rumi_geozl_product`
  gives the groups of a satellite product.

### Changed

- Rumi now builds with GeoZL 0.40.0 and Karu 0.7.0.
- Files compressed with `planar>zigzag>...` or `med>zigzag>...` still read, but GeoZL 1.0
  will not read most of those frames. See [COMPATIBILITY.md](COMPATIBILITY.md).
- Some AWS and Azure credentials are now chosen in a different order, as listed in the Karu changelog.

### Fixed

- R `rumi_frames` cuts a bit64 `integer64` array into `int64` frames. It used to store
  other values without an error.
- A lossy graph of `rumi.geozl` built from a frame without NaN lost the NaN of the other
  frames. A quantizer now keeps the NaN of every frame.

## [0.37.0] - 2026-12-21

### Added

- Linux arm64 wheels on PyPI, and a `librumi` archive for Linux arm64 that Rumi.jl downloads.

### Changed

- Rumi now builds with GeoZL 0.38.0 and Karu 0.6.3.

### Fixed

- On Windows, successive reads reuse their connections, as on Linux and macOS.
- On Windows, a variable set after rumi loads, such as through `os.environ` or `Sys.setenv`, is read.

## [0.36.0] - 2026-12-20

### Added

- A CRS with no EPSG code is stored as PROJJSON in the trailer (spec 1.1.0).
- R writes any CRS through the optional sf package.
- Julia writes any CRS through the optional ArchGDAL package.
- Python, R and Julia store an EPSG code missing from rumi's table as PROJJSON.
- `rumi_epsg_model` gives the model rumi stores for an EPSG code.

### Changed

- The C structs gain `crs_projjson`; C callers recompile.
- Python stores an EPSG code only when it equals the CRS given.
- Rumi now builds with GeoZL 0.37.0.

## [0.35.0] - 2026-12-20

### Added

- Windows x86-64 wheels on PyPI for Python 3.11 to 3.15, and a `librumi`
  archive for Windows in each release, which Rumi.jl downloads. `rumi.dll`
  links libcurl, OpenSSL and the C runtime statically, so it needs only DLLs
  that Windows ships. HTTPS goes through Schannel and the Windows certificate
  store. GPU decode is not available on Windows.

## [0.34.0] - 2026-12-19

### Added

- Python 3.15 is supported, so the Python package covers 3.11 to 3.15.

### Changed

- Rumi now builds with GeoZL 0.36.0 and the OpenZL 0.3.0 release it pins.
- Rumi now builds with Karu 0.6.2. Remote range reads accept only HTTP 200 and
  206, `file://` takes only an empty or `localhost` authority and percent-decodes
  its path, and credential errors name their source.

## [0.33.0] - 2026-11-29

### Changed

- Rumi now builds with GeoZL 0.35.0 and Karu 0.5.1, both under the BSD
  3-Clause License. On CUDA and Metal, `float32`, `int32` and `uint32`
  frames written with `lanes` now decode on the device. Karu 0.5 adds
  parallel downloads and reuses S3 regions and DNS lookups across reads.
- Release builds of `librumi` leave out the debug information that OpenZL
  compiles in, so wheels and archives are much smaller. `RelWithDebInfo`
  builds keep it.

## [0.32.1] - 2026-11-29

### Changed

- Rumi is now licensed under the BSD 3-Clause License, like GeoZL and OpenZL.
  Earlier releases remain under the GPL-3.0.

## [0.32.0] - 2026-11-22

### Breaking

- Dropped `rumi.open`, `rumi_open`, `rumi_close`, `Rumi.open` and `Dataset`.
  Just pass the source and its header to `read`. R reads lose their band and
  time names; `rumi_info` has them. Use open was a bad idea :c

## [0.31.0] - 2026-11-20

### Breaking

- GeoZL 0.33.0 limits decoded `lanes` and `planar>zigzag>lanes` tiles to
  256 MiB. Older oversized frames need rewriting as smaller tiles.
- Python, R and Julia now share one contract for inputs and outputs. The
  remaining differences are the language idioms the API pages list.
- Python `rumi.write` returns only the external header, as R and Julia do.
- A tuple is no longer a half-open range in Python. `time` and `bands` take an
  int, a list, a `range` or a 1-D integer array, and Python and Julia refuse a
  tuple, so `(1, 3)` cannot mean a range in one language and two positions in
  another.
- R `rumi_read` and `rumi_read_many` take `time` before `bands`, as the other
  bindings list them. Their first parameters are `source` and `sources`, the
  dataset field `path` is now `source`, and `rumi_close` takes `dataset`.
- R calls the sample type `dtype`, not `datatype`, in `rumi_frames`,
  `rumi_geozl_graph`, their results and each frame's `rumi_dtype` attribute.
- Julia exports only `Dataset`, `FrameTable`, `Metadata` and `RumiError`, so
  `Rumi.info` and `Rumi.read_many` take the prefix like every other call. A
  `Dataset` holds `source`, `header` and `metadata`, and `GeoZL.Graph{T}`
  names its sample type in `dtype`.
- R and Julia return `Date` time coordinates when every step is a whole UTC
  day, as Python returns `date`.
- ISO time text follows one grammar in all three. Python now refuses compact
  dates such as `20250808` and an hour without minutes, as R and Julia did.
- Python refuses `crs=0` and a `pixel_is_point` that is not a bool.
- Library failures other than an invalid request carry a kind, such as `io`
  or `decode`. Python raises `rumi.RumiError` subclasses that still derive
  from the earlier builtins, Julia throws `RumiError(kind, message)`, and R
  signals conditions of class `rumi_error_<kind>` and `rumi_error`.
- Trailer messages name bands and time steps as ordinals, such as "the 2nd
  band has an empty text", so they read the same from zero- and one-based
  bindings.
- R names the batch axis `n` in `rumi_axes`, as the patterns do.
- `rumi.geozl`, `rumi_geozl_*` and `Rumi.GeoZL` raise the texts and classes
  of the geozl packages for the checks they share. A 16-byte sample type is an
  invalid request, not an unsupported one, and graph and compress failures name
  the method and the ZL error code.
- The writer keeps time coordinates between the years 1 and 9999, which every
  binding's date type holds. The core and the R and Julia readers still accept
  any coordinate the format allows. Python, whose `datetime` holds only those
  years, refuses the rest with a `ValueError` that names the step.
- R refuses a matrix as `bands` or `time`, as Python and Julia do.
- A Julia `Dataset` opened from bytes exposes them as a read-only view, so
  nothing reachable through it can free the buffer the native source reads.
- `rumi.geozl.Graph` refuses `pickle`, `copy.copy` and `copy.deepcopy` with
  `TypeError`, as `geozl.Graph` does. A copy used to share the native handle.
- GeoZL 0.34.0 refuses a tile longer than one row that is not whole rows
  of a row predictor, and a raster or tile not aligned to its samples, as
  invalid input. `rumi_geozl_*` return `RUMI_ERR_INVALID` with a one-line
  reason, an invalid request in every binding, where these were
  `RUMI_ERR_INTERNAL` and `RUMI_ERR_OOM`.

### Added

- `rumi_info` and `Rumi.info` take a source, a header or both, as `rumi.info`
  does, so R and Julia can rebuild a missing external header from the file.
- R and Julia read from the file's bytes as well as from a path or URI, and R
  `rumi_read_many` takes sources with their headers, as Python and Julia do.
- R and Julia frame tables report `pattern`, `tiles_across`, `tiles_down` and
  each frame's `row`, `col`, `band` and `time`.
- `rumi_frame_start` and `Rumi.frame_start`, and the thread and checksum
  settings `rumi_set_num_threads` and `Rumi.set_num_threads` with their
  getters and checksum counterparts.
- `Rumi.open(f, source, header)` closes the dataset when `f` returns.
- Python takes a window as any sequence of four integers, and `read_many`
  takes an `(n, 4)` array of windows or `None` for a whole image, as R and
  Julia do.
- `rumi.geozl.compress` takes the graph by position too.
- `Metadata.dtype` compares equal to its name in Python, as in R and Julia.
- R `crs` takes EPSG codes up to 4294967295 and an `sf` CRS object.
- Graphs report `itemsize` in all three bindings, and print the same fields.
- R and Julia can cut arrays into frames and write local `.rumi` files from
  compressed payloads. Both writers return the external header and accept band
  texts, time coordinates and EPSG georeferencing.
- The docs now show the same write and read workflow in Python, R and Julia.
  `make docs-examples` runs the executable examples in the docs pages.
- `rumi_read_gpu_dlpack` and `rumi_read_many_gpu_dlpack` allocate the output on
  the GPU and return a `kDLCUDA` or `kDLMetal` DLPack tensor. CUDA reads run on
  a stream the context owns and take memory from a stream-ordered pool, so
  releasing a tensor never waits for the whole device. `rumi_dlpack_wait` makes
  the consumer's stream wait for the read through an event.
- `rumi_gpu_current_device` reports the device of the calling thread's current
  CUDA context.
- `tools/benchmark_gpu_read.py` times GPU reads to a ready PyTorch tensor,
  for whole scenes and for `read_many` batches, one fresh process per trial.
- `rumi_read_layout` and `rumi_read_many_layout` validate selections and
  windows and return the output layout and required buffer size.
- `rumi.geozl` in Python, `rumi_geozl_graph` and `rumi_geozl_compress` in R,
  and `Rumi.GeoZL` in Julia compress frames with the GeoZL linked into
  `librumi`. The C API adds `rumi_geozl_graph_open`, `rumi_geozl_compress`,
  `rumi_geozl_graph_error` and `rumi_geozl_graph_close`. A graph reports its
  normalized error recipe, and a text error must be a percentage or a recipe,
  as in the GeoZL packages. In R a frame from `rumi_frames()` carries its
  dtype, which `rumi_geozl_graph()` uses. `rumi.write` still stores payloads
  as given.

### Changed

- Python `write` expands a leading `~` in its path, as R and Julia do.
- R and Julia reads from a path or bytes with a header no longer read the
  file's index and trailer to check the pair, as Python reads.
  `rumi_open` and `Rumi.open` still check it.
- `rumi-eo` no longer depends on the `geozl` package, and R and Julia need
  no separate GeoZL package to write.

- Python GPU reads no longer depend on PyTorch. `device="cuda:N"` and
  `device="mps"` work with every framework but NumPy, and `framework="dlpack"`
  returns the GPU `RumiArray` for CuPy or any other DLPack consumer.
  `device="cuda"` follows the device the calling thread made current, as
  PyTorch's `set_device` leaves it.
- CUDA reads in Python no longer run on PyTorch's current stream. Importing the
  result makes the framework's current stream wait for the read on the device,
  and its memory comes from Rumi's pool rather than PyTorch's allocator. The
  pool keeps freed blocks for four outputs of the largest size read and returns
  the rest to the driver.
- GPU reads land compressed frames in host staging the context keeps, bounded
  by its decode budget, instead of one transport buffer per frame. Batches no
  longer fault fresh pages on every read.
- Read validation for bands, time steps, windows and batch compatibility now
  runs in the core before output allocation. Python, R and Julia use the same
  checks and error messages. Out-of-range indices are named as ordinals.
- An explicit empty selection fails; `(NULL, 0)` still selects all indices.
- The writer rejects non-finite transform coefficients.
- R and Julia retain the `n` axis for a one-item `read_many`. R previously
  failed on that read.
- Julia maps `RUMI_ERR_INVALID` to `ArgumentError`.
- Local CPU reads skip a copy of the task list; interleaved reads use
  fixed-width sample copies.
- `rumi_write_base_offset` no longer allocates memory per frame.
- GeoZL refusals in `rumi_geozl_*` are one line without build-machine paths,
  and the decode error for a damaged GeoZL frame names the check it failed.

### Fixed

- R processes on Windows exit cleanly after a parallel read.
- On Windows, CPU DLPack reads free aligned buffers with the matching allocator.
- Invalid dtype values such as 257 are rejected consistently, including by
  `rumi_geozl_graph_open` and the writer.
- Frame-pattern names accept only ASCII letters, digits and `_`, regardless of
  the process locale. Errors report non-ASCII bytes in hex.
- Allocation failures no longer free a transport client twice or leak a GPU
  decoder handle.
- A read into memory that is not aligned to its samples decodes through
  scratch, where GeoZL used to write the samples misaligned.
- A decode worker whose OpenZL context could not be allocated tries again on
  its next frame instead of failing every later read.
- Threads that share a GeoZL graph in `rumi_geozl_*`, `rumi.geozl` or
  `Rumi.GeoZL` take turns on it instead of crashing the process.

## [0.30.0] - 2026-11-11

### Breaking

- `rumi_read_gpu` and `rumi_read_many_gpu` now take `decode_backend`, and the
  `_ex` variants are removed. Recompile C callers.
- Files using the earlier `planar>zigzag>pfor` payload must be rewritten.

### Changed

- Update GeoZL to 0.32.0. Its byte-lane codecs are named `lanes` and
  `planar_zigzag_lanes`, so GPU recipes use `planar>zigzag>lanes`.
- Python tests and the R and Julia fixtures write frames with the GeoZL binding
  built from the submodule (`make geozl-python`), not with an installed `geozl`.

## [0.29.0] - 2026-11-05

### Changed

- Updated the native GeoZL pin and Python and JavaScript dependencies to 0.31.0.
  GeoZL carries OpenZL's integrated `dev` commit `b7f498b`, with OpenZL's
  `range_pack` header-write fix and configurable abort and logging callbacks.
- Refreshed the R vendor from the new pins and excluded unused OpenZL GNU
  Makefiles.

### Fixed

- The JavaScript package now depends on the same GeoZL release as the native
  library and Python package.
- The R package routes OpenZL aborts and logs through R instead of terminating
  the session or writing to stderr.
- macOS builds give the bundled GeoZL Metal classes private names so loading
  Rumi alongside GeoZL does not register duplicate Objective-C classes.

## [0.28.1] - 2026-11-05

### Changed

- Updated the GeoZL pin and Python dependency to 0.21.1.

### Fixed

- Failed GPU reads wait for queued work before releasing the output tensor.
- Local file batches use a 4 MiB merge limit. `KARU_COALESCE_LIMIT` overrides it.

## [0.28.0] - 2026-11-03

### Added

- `read` and `read_many` accept `decode_backend="cpu"` for PyTorch GPU reads.
  Every selected frame then decodes fully on the CPU before its samples are
  placed on the GPU. The default `"auto"` uses GPU decoding for supported
  single-chunk frames and CPU decoding for the rest.
- `rumi_read_gpu_ex` and `rumi_read_many_gpu_ex` expose the same per-call
  choice to C callers; the existing entry points keep automatic routing.

### Changed

- Updated the GeoZL pin and Python dependency to 0.21.0, which no longer has
  the four retired decoders.
  CTids `0x72D708` through `0x72D70B` remain reserved.

### Fixed

- Direct GPU reads batch local frame I/O and overlap it with decoding.

## [0.27.1] - 2026-11-02

### Fixed

- PyTorch MPS reads wait on an event from the current stream instead of
  synchronizing the whole device.

### Changed

- Documented CUDA stream ownership and event handoff for direct GPU reads.

## [0.27.0] - 2026-11-02

### Fixed

- Metal reads work from default and non-default PyTorch MPS streams across the
  supported PyTorch versions.

## [0.27.0-alpha.4] - 2026-11-01

### Fixed

- PyTorch MPS reads wait for pending work before GeoZL writes through its own
  Metal queue, preventing recycled buffers from being overwritten later.
- Metal reads release GeoZL's reference to the output tensor when the read
  finishes, and GPU contexts are not destroyed while another thread uses them.

## [0.27.0-alpha.3] - 2026-11-01

### Added

- Python reads on macOS can write directly into a PyTorch MPS tensor with
  `framework="torch", device="mps"`.

### Changed

- Updated the bundled codec and package dependency to GeoZL 0.20.0.

## [0.27.0-alpha.2] - 2026-11-01

### Changed

- CUDA frame planning now uses and pins the process-wide Rumi thread setting,
  which defaults to one. `rumi_gpu_create(..., threads=0, ...)` uses the current
  setting instead of selecting its own count.
- Updated to GeoZL 0.20.0-alpha.2, which bounds allocations from malformed
  PivCo and PFOR frame headers.
- Windows releases transport clients at the end of each operation so an
  embedding runtime can unload `librumi` without waiting on worker threads.

### Fixed

- The JavaScript reader loads GeoZL only when data is first read and retries a
  failed decoder initialization on the next read.

## [0.27.0-alpha.1] - 2026-10-31

### Added

- R and Julia readers with the same external-header, partial-read and batch API.
- A JavaScript reader for complete `.rumi` files, backed by GeoZL WebAssembly.
- `rumi.open(source, header)` pairs a Python source with its header and metadata.
- The R source package carries the native sources; Julia releases use artifacts.
- Python reads can write directly into a PyTorch CUDA tensor with
  `framework="torch", device="cuda:N"`. Partial reads and `read_many` use the
  active PyTorch stream and return the result on the selected GPU.

### Changed

- Updated to GeoZL 0.20.0-alpha.1. Python writers accept the prerelease, and
  Linux Python wheels include its CUDA decoders.

### Fixed

- Release libraries no longer require external libcurl or OpenSSL libraries.

## [0.26.1] - 2026-09-29

### Changed

- `rumi.read_many` now reads each image in full when `windows` is omitted;
  images in the batch must have the same dimensions.

## [0.26.0] - 2026-09-27

### Changed

- The sample registry is the exact CPU DLPack subset that PyTorch imports
  without changing dtype. Other file encodings are reserved and rejected.
- Python reads accept `framework="numpy"`, `"torch"`, `"jax"`, `"tensorflow"`
  or `"dlpack"`; the last returns `RumiArray`. Framework compatibility is
  checked before opening or decoding the source, and reads never cast a dtype.
- `Metadata.dtype` is a `rumi.DType` descriptor. `DType.numpy_dtype` is `None`
  for types NumPy cannot represent.
- Public dtype names and C symbols use `complex32/64/128`, `bool`, and
  `float8_e8m0fnu`.
- `rumi_dtype_info` and `rumi_dtype_registry` expose logical bits, decoded
  storage bytes, complex component width, the NumPy scalar when one exists,
  and all three DLPack dtype fields. The C API and shared-library SONAME remain
  at 1; C applications must be recompiled.
- Thread and checksum setters in the C API return `rumi_status`; their getters
  write through an output pointer. Changing a setting after it is pinned is an
  `RUMI_ERR_STATE` error (`RuntimeError` in Python) instead of a silently
  ignored request.
- The frame-pattern C API exposes indexed axes through
  `rumi_unit_index_axes`, which rejects invalid frame units.
- The Python binding loads only `RUMI_LIB` or its bundled library.
- File paths must be `str` or path-like objects returning `str`. `write` no
  longer accepts a `bytes` path; bytes-like sources are file contents.
- Updated to [Karu 0.4.0], inheriting parallel I/O threads, reads that resume
  on the same object version, eight attempts per request by default, and
  strong ETags for anonymous and SAS Azure reads.

### Added

- `rumi.frame_start(shape, pattern, tile_size)` and the C function
  `rumi_frame_start` return the byte offset of the first frame without
  materializing an array or any frames.
- Boolean data exports as `(kDLBool, 8, 1)` and reads directly into
  `torch.bool`, while retaining its one-bit logical file encoding and one-byte
  decoded storage.
- Added float8 E4M3FNUZ and E5M2FNUZ sample encodings. Every registered type is
  tested through `torch.from_dlpack` on CPU.
- `RumiArray` can transfer directly to JAX and TensorFlow. JAX requires
  `jax_enable_x64` for 64-bit dtypes; framework-specific unsupported dtypes
  fail explicitly.

### Performance

- DLPack read buffers are 256-byte aligned so JAX can import them without an
  alignment copy.
- `rumi.info(source=...)` reads the first and last 16 KiB of a file together,
  which hold the metadata of most files: two requests to a remote object
  instead of one per metadata field. A longer header region or trailer takes
  one more request each, pinned to the same object version.

### Fixed

- Dtype validation rejects integer values above 255, and DLPack metadata
  allocation failures report `RUMI_ERR_OOM`.
- Axis selections, frame dimensions, tile sizes, checksum settings, affine
  transforms, writer frame units and C writer time arrays reject invalid input
  instead of coercing or normalizing it.
- Metadata returns one Python time type for an entire axis: dates when every
  coordinate is a whole day, otherwise timezone-aware UTC datetimes.

## [0.25.0] - 2026-09-24

### Breaking

- Every file now names each band and labels each time step. `rumi.write`
  requires `bands=`, one text per band, and `time=`; a file can no longer leave
  its time undefined. A step without a single instant, such as a DEM or an
  annual composite, takes a `(start, end)` interval. Band and time inputs must
  be ordered; sets are rejected, and iterators are consumed only up to one
  entry beyond the expected axis length.
- The trailer after the frames now starts with `TAIL` and stores the band texts
  before the time axis. The header blob, the IFD and every frame offset are
  unchanged, so reads never touch the trailer. `rumi.info(source=...)` refuses
  files written by 0.24 and earlier, so their headers can no longer be rebuilt,
  and 0.25 is the new compatibility baseline.
- The C API adds `band_texts` and `band_text_count` to `rumi_write_desc` and
  `rumi_metadata`, and `time_type` no longer accepts 0. The writer checks
  individual and combined band-text sizes before copying, and time conversion
  checks its coordinate budget before allocating. `rumi_write_base_offset`
  uses only the layout, without accessing trailer metadata.

### Added

- `Metadata.bands` returns the band texts of a source. Metadata previews
  truncate long band texts and escape control characters.
- Bindings that load Rumi without compiling against Python can now use
  `rumi_dlpack_capsule_api` and `rumi_dlpack_capsule_destructor` to clean up
  rejected DLPack capsules.

### Fixed

- A DLPack consumer that refuses a `RumiArray`, such as `np.from_dlpack` on an
  ML float, now keeps its own error and frees the decoded samples. The old
  Python destructor could not run while the consumer had an exception pending.
  That turned the useful error into `SystemError` and leaked the samples.
- Long paths, remote URIs and decoder failures now appear in full instead of
  being cut at a fixed buffer boundary.
- `rumi.write` and `rumi.info(source=...)` now report file and transport failures
  as `OSError` with the system reason. In C they return `RUMI_ERR_IO`. A source
  that ends early remains a format error and therefore raises `ValueError`.
- Missing GeoZL codecs now name their CTid and suggest updating GeoZL. This makes
  an old reader easier to distinguish from a file that uses an unknown codec.
- Read plans that cannot fit in memory now raise `MemoryError` and return
  `RUMI_ERR_OOM` instead of being reported as internal failures.
- `rumi_plan_ranges` now uses the same validation messages as a read, including
  the rejected band, time step or window.

## [0.24.1] - 2026-09-24

### Changed

- `geozl` and `ml_dtypes` are plain dependencies of `rumi-eo`, so
  `pip install rumi-eo` installs everything writing and every dtype need. The
  `write` and `ml` extras are gone.
- `rumi-eo` requires `numpy>=2`. The old `numpy>=1.24` floor was never tested,
  and no framework Rumi reads into holds you below it.

## [0.24.0] - 2026-09-20

### Fixed

- Reading a sub-byte dtype into PyTorch, JAX or TensorFlow now fails in `read`
  and `read_many`, naming the dtype and the framework that works, instead of
  raising `BufferError` about padded storage after the frames were decoded.

### Changed

- `rumi_dtype_info` carries a `scalar` field naming the NumPy or ml_dtypes
  scalar for a dtype, NULL when neither has one. The Python bindings read it
  from the registry instead of keeping their own mapping.
- Updated GeoZL to 0.18.0. MED recipes now write GeoZL's fused `med_zigzag`
  codec, so frames using a MED predictor need a reader built with GeoZL 0.18.
  Frames written by earlier releases stay readable.

## [0.23.0] - 2026-09-20

### Added

- `rumi.set_checksum_verification` and `rumi.get_checksum_verification`
  (`rumi_set_checksum_verification`, `rumi_get_checksum_verification` in C)
  control OpenZL checksum verification. `RUMI_VERIFY` is the environment
  equivalent. The first decoded frame pins the process-wide setting.

### Changed

- Decode no longer verifies OpenZL checksums by default. Type and byte-count
  checks remain enabled. Set `RUMI_VERIFY=1` to restore the previous behavior.

### Fixed

- Workers no longer split one output-plane tile row. This avoids repeated page
  faults on whole-image reads while keeping separate bands, batch items, and
  remote completions available to other workers.

## [0.22.0] - 2026-09-19

### Changed

- Updated GeoZL to 0.17.0. Files written with a NoData sentinel now require a
  reader built with GeoZL 0.17. Older files remain readable.

### Fixed

- NumPy reads of `float8_e4m3fn`, `float8_e5m2`, `float8_e8m0` and `bfloat16`
  data return `ml_dtypes` arrays instead of raising `SystemError`.
- `complex128` files are readable. OpenZL numeric streams hold at most 8-byte
  elements, so a complex frame may now decode as a stream of its components;
  compress `frame.data.view(np.float64)`.

## [0.21.3] - 2026-09-13

### Changed

- Updated to [Karu 0.2.2], inheriting safer cross-origin redirect handling for
  custom HTTP headers and a corrected lifetime for concurrent credential
  refresh results.

## [0.21.2] - 2026-09-12

### Added

- `FrameTable` notebook output gives tile-frame layouts a compact square SVG.
  It shows the independently addressable frames in their actual band/time
  index order, distinguishing frame units `0` and `9` visually.

### Changed

- Changed the `FrameTable` SVGs.

### Fixed

- Files whose nominal tile is larger than the raster are validated using the
  clipped edge dimensions that are actually decoded.
- The writer now rejects variable-size frame indexes that exceed the reader's
  fixed expansion budget before it creates an output file.
- Time coordinates reconstructed from compact metadata have an independent,
  predictable allocation limit.
- Concurrent or interrupted DLPack exports cannot transfer the same decoded
  allocation twice.

## [0.21.1] - 2026-09-10

### Fixed

- macOS wheels discover the host system CA bundle at runtime, so remote reads
  do not depend on the certificate path from the build environment.

## [0.21.0] - 2026-09-10

### Added

- `Metadata` displays every attribute it carries. Notebooks show an HTML table
  and tile grid; its text representation is aligned.

### Changed

- Updated Karu to 0.2.0. VSI paths and chaining are unchanged; HTTP and GCS
  configuration now use Karu-owned option names. Credential discovery for
  independent cloud paths no longer blocks the network scheduler.

### Fixed

- `make python` now verifies that the editable install loads this checkout and
  its matching native library instead of accepting an unrelated `rumi` module.

## [0.20.1] - 2026-09-09

### Fixed

- Linux wheels now discover the host system's CA bundle instead of retaining
  the certificate path from the build container.

## [0.20.0] - 2026-09-09

### Added

- `rumi.info(source=..., header=...)` is the single metadata operation. It can
  inspect either input and validates their synchronization when both are
  supplied. `Metadata` combines the external header, shape, dtype, tile and
  frame layout with time and georeferencing when a source is available.
- `rumi_info` exposes the same operation for C, R and Julia over any
  `rumi_source`, including paths, remote URIs and borrowed memory.

- `rumi.read_many` reads one fixed-size window per source:
  `windows[i]` is the `(row, column, height, width)` taken from `sources[i]`.
  Every window must be the same size, and items come back along the `n` axis
  in the order given, including a one-item call. Sources must agree on tile
  size, band count, dtype, time step count, and which of band and time a frame
  holds; image dimensions may differ.

- `rumi_read_many` and `rumi_read_many_dlpack` expose the same operation through
  an array of `rumi_read_item` structs. The struct keeps each source, header and
  window origin together so R and Julia bindings do not need parallel arrays.

- Local paths and remote object URIs now share `rumi_source_file` and the same
  read operations.
- The README documents the supported cloud URI/VSI paths and links to the
  transport configuration reference.

### Performance

- Remote frames are decoded as Karu completes them, overlapping network reads
  with CPU decoding while preserving item order. A decode failure cancels
  outstanding transfers.
- Successive reads on the same calling thread reuse Karu's connection pool
  while their complete transport configuration remains unchanged. Environment
  changes still take effect on the next operation.
- Full frames whose decoded byte order exactly matches the requested output now
  decode directly into the result. This removes the scratch-buffer copy for the
  common one-chip `b h w` training layout. Batched plan vectors also grow
  geometrically and reserve their plane offsets up front.

### Changed

- `rumi.read` and `rumi.read_many` now require a header for every source. Use
  `rumi.info(source=...).header` to rebuild one from an existing file.
- Updated the internal Karu transport with bounded range coalescing, strict
  response validation, safer credential refresh, and Source Cooperative
  paths. Each Rumi operation owns one client shared by all of its sources;
  sources retain only immutable locators, and no object data or metadata is
  cached.
- GitHub Actions are commit-pinned, time-bounded, and fetch the public Karu
  submodule without a deploy key or persisted checkout credentials.
- Buffer and DLPack forms of single and multi-item reads now share one C++
  preparation path for selections, default layouts, and output sizing. Python
  DLPack reads consume the shape produced by the core instead of compiling the
  layout a second time.
- The C header now states the concurrent-read and borrowed-buffer contract, and
  a C11 compile check protects the surface intended for future R and Julia
  bindings.

### Removed

- `rumi.chunks`; applications own their sampling policy and pass selections to
  `read` or `read_many`.
- `RumiHeader`, `Geo`, `Time`, `read_geo`, and `read_time`. Their overlapping
  metadata responsibilities are replaced by `Metadata` and `info`.
- `rumi_index_file`, `rumi_read_geo`, and `rumi_read_time`; `rumi_info` replaces
  all three without restricting metadata inspection to local paths.

- The Python read API no longer accepts `n`, `t`, `b`, `y`, or `x`. Use
  `time`, `bands`, and `window` for one source, and order the sources passed to
  `read_many` for the `n` axis.
- `rumi.read` no longer accepts a sequence of sources. `rumi.read_many` is the
  only multi-source Python operation; repeat a window to apply it to several
  sources.
- `rumi_read_stack`, `rumi_read_stack_dlpack`, and the C++ `read_stack` entry
  point were removed. The unstable C API remains at version 1 until Rumi 1.0.

### Fixed

- `RumiArray`, returned when `framework=None`, is now exported from the Python
  package as indicated by its representation and read documentation.
- `Metadata.tile` now reports rectangular tiles as `(height, width)`, and
  `Metadata.frames` uses both tile dimensions instead of assuming squares.
- Invalid read selections now return `RUMI_ERR_INVALID` instead of reporting
  an I/O failure.
- Remote range limits count only axes stored as separate frames, so a valid
  cell-frame plan is not rejected for ranges it would never allocate.
- Read-plan dimensions and vector growth use checked, portable arithmetic.
- Remote reads with an external header do not issue a preliminary size or
  existence request. Transport configuration is snapshotted independently for
  every `read`, `read_many`, or source-indexing operation.

## [0.19.0] - 2026-09-01

### Changed

- Updated to GeoZL 0.16.0 (`geozl>=0.16.0,<0.17` for Python writing), adding
  fused planar codecs and faster, lower-memory PFOR decoding. Frames from
  GeoZL 0.14 and 0.15 remain readable.
- GeoZL 0.15 and 0.15.1 also add optional `int32` frame coefficients and accept
  all-zero `quant_linear` domains. RUMI preserves coefficients without
  interpreting them.

## [0.18.0] - 2026-08-29

### Breaking

- RUMI files now start with a 16-byte `RUMI` header instead of a BigTIFF
  header. TIFF readers will no longer open them accidentally. The header size
  and `base_frame_offset` are unchanged.
- The C layout and read APIs now support time axes. Layout strides are keyed by
  axis role, read functions accept time selections, and frame helpers receive
  the time count and step.
- `rumi_read`, `rumi_read_stack`, their DLPack variants, and `rumi.read` no
  longer accept `num_threads`. Configure the process-wide pool with
  `rumi_set_num_threads` or `rumi.set_num_threads` before the first parallel
  read.
- `rumi.read_time` now returns `Time(steps, kind)` instead of a bare list.

### Added

- Time-aware Cubes with shape `(T, B, Y, X)`. Patterns may use `t`,
  `rumi.write` accepts `time=`, `rumi.read` accepts `t=`, and Cube stacks use
  `(N, T, B, Y, X)` by default.
- `RumiHeader.time_count` and `RumiHeader.index_order`.
- `rumi_read_geo` and `rumi.read_geo` for reading the transform, EPSG code, and
  pixel anchor stored in a file.
- Windowed reads for padded sub-byte sample types.
- `rumi.read` accepts the descriptive selectors `time`, `bands`, and `window`.
- `rumi.chunks` builds lazy, tile-aligned read plans for training samples.

### Changed

- `frame_unit` now selects one of ten registered axis layouts. Singleton band
  and time axes are omitted, and the frame index preserves the layout's band
  and time order.
- `rumi.frames` no longer requires a band axis when the input has none.
- Time coordinates cross the C API as POSIX seconds. The core selects the only
  canonical storage scale: days for whole-day coordinates, seconds otherwise.
- Format decisions and validation now live in the core. Bindings only convert
  language-level values, selections, and array views.

### Fixed

- Time trailers now receive full canonical validation, including coordinate
  order, prediction fields, residual padding, storage scale, and allocation
  limits. Fractional seconds are rejected instead of truncated.
- Time selections now report the selected shape. Large trailers use 64-bit
  seeks, huge implicit selections are bounded, and sub-byte stacks decode
  through the NumPy-backed path.
- Frame-range planning now follows physical frame order, removes duplicates,
  and avoids quadratic searches for large band counts.
- Boolean arrays round-trip as the padded `binary` type. Sub-byte padding is
  checked both before compression and after decoding.
- Frame counts, decoded sizes, coordinate arrays, and planned ranges now use
  checked arithmetic before allocation.
- Georeferencing validation now enforces the complete transformation matrix,
  canonical GeoKey entries, and the correct undefined-CRS model. Transforms
  shorter than six coefficients are rejected.
- The writer now removes partial files after any failure and rebuilds the
  returned header from the file it wrote.
- Header indexing now rejects truncated `SampleFormat` values, non-zero unused
  bytes and bits, and other non-canonical encodings.
- `rumi_spec_header` now reports `time_count`; the public C header, binding, and
  loaded library are checked for version drift.
- `FrameTable.attach` now repeats cell metadata across every band and time
  frame. `Frame.band` and `Frame.tile` preserve their specific errors.

## [0.17.0] - 2026-08-24

### Breaking

- RUMI 0.17 establishes a new compatibility baseline. Earlier files are not
  supported.
- The fixed IFD has 13 tags and is 276 bytes. The external header is 32 bytes,
  and `base_frame_offset` is `292 + external`.
- `rumi.frames` takes an axis pattern instead of `unit`:

      rumi.frames(image, "b (row h) (col w) -> row col (b h w)", tile_size=512)

  `RumiHeader.frame_unit` returns an axis order such as `"b h w"` rather than
  `"tile"` or `"cell"`.

### Added

- Frame layouts `b h w`, `h w b`, and `h w`, including inputs whose axes are
  not already ordered as `(B, Y, X)`.
- Core APIs for compiling frame patterns, naming layouts, counting frames, and
  locating each frame's position and decoded shape.
- `TimeCount` and an undefined 28-byte time trailer. Version 0.17 writes one
  unlabelled time step.
- A configurable decoded-frame allocation limit, one GiB by default.

### Changed

- Frame-pattern parsing and frame placement moved from Python into the core.
- Files record the complete frame axis order. Edge frames remain clipped when
  image dimensions are not divisible by the tile size. Specification 0.3.0.

### Fixed

- Frame layouts are validated against their band count, and sub-byte samples
  must have zero in every unused high bit.
- Stacks with incompatible frame layouts are rejected instead of risking an
  oversized scratch read.

## [0.16.0] - 2026-08-18

### Breaking

- RUMI 0.16 establishes a new compatibility baseline. Earlier files are not
  supported.

### Added

- GeoZL's `pfor` lossless terminal and integer `STORE=INDEX` support for
  `quant_sqrt`.

### Changed

- GeoZL 0.14.0 is now required for Python writing
  (`geozl>=0.14.0,<0.15`). Its integer `quant_linear` encoding may change
  compressed bytes, sizes, checksums, and content-addressed keys. Lossless
  frames are unaffected.
- `LOG:...,STORE=INDEX` now rejects integer input instead of ignoring it.

## [0.15.0] - 2026-08-16

### Breaking

- The external header has a canonical 28-byte layout; older headers are
  incompatible.
- `Frame`, `FrameTable`, and `rumi.frames` replace the Python tile API. Files
  now use the `.rumi` extension.
- The C API and shared-library SONAME advance to version 2.

### Added

- Tile and cell layouts, thread controls, stateless byte-range planning,
  Python 3.11 through 3.14 support, and sanitizer/fuzz coverage.

### Changed

- GeoZL 0.13.1 is required for Python writing. Parallel reads share a bounded
  worker pool, and the project is marked beta.

### Fixed

- Forked data-loader workers start with a valid pool, cell frames decode once
  per grid position, and malformed or oversized indexes are rejected earlier.

## [0.14.0] - 2026-08-12

### Added

- Independent C++ and Python format-conformance tests.

### Changed

- The repository and guide were reorganized around the C core and Python
  bindings.

## [0.13.0] - 2026-08-10

### Removed

- GDAL was removed from the runtime and packaging path.

## [0.12.0] - 2026-08-09

### Added

- A native BigTIFF writer, the high-level Python frame/write API,
  version-negotiated DLPack output, and a dtype table shared by C and Python.

### Changed

- Reads use positional I/O and validate payload bounds before allocation.
- Release wheels target Linux x86-64 and macOS arm64.

[Unreleased]: https://github.com/asterisk-labs/rumi/compare/v0.38.1...HEAD
[0.38.1]: https://github.com/asterisk-labs/rumi/compare/v0.38.0...v0.38.1
[0.38.0]: https://github.com/asterisk-labs/rumi/compare/v0.37.0...v0.38.0
[0.37.0]: https://github.com/asterisk-labs/rumi/compare/v0.36.0...v0.37.0
[0.36.0]: https://github.com/asterisk-labs/rumi/compare/v0.35.0...v0.36.0
[0.35.0]: https://github.com/asterisk-labs/rumi/compare/v0.34.0...v0.35.0
[0.34.0]: https://github.com/asterisk-labs/rumi/compare/v0.33.0...v0.34.0
[0.33.0]: https://github.com/asterisk-labs/rumi/compare/v0.32.1...v0.33.0
[0.32.1]: https://github.com/asterisk-labs/rumi/compare/v0.32.0...v0.32.1
[0.32.0]: https://github.com/asterisk-labs/rumi/compare/v0.31.0...v0.32.0
[0.31.0]: https://github.com/asterisk-labs/rumi/compare/v0.30.0...v0.31.0
[0.30.0]: https://github.com/asterisk-labs/rumi/compare/v0.29.0...v0.30.0
[0.29.0]: https://github.com/asterisk-labs/rumi/compare/v0.28.1...v0.29.0
[0.28.1]: https://github.com/asterisk-labs/rumi/compare/v0.28.0...v0.28.1
[0.28.0]: https://github.com/asterisk-labs/rumi/compare/v0.27.1...v0.28.0
[0.27.1]: https://github.com/asterisk-labs/rumi/compare/v0.27.0...v0.27.1
[0.27.0]: https://github.com/asterisk-labs/rumi/compare/v0.27.0-alpha.4...v0.27.0
[0.27.0-alpha.4]: https://github.com/asterisk-labs/rumi/compare/v0.27.0-alpha.3...v0.27.0-alpha.4
[0.27.0-alpha.3]: https://github.com/asterisk-labs/rumi/compare/v0.27.0-alpha.2...v0.27.0-alpha.3
[0.27.0-alpha.2]: https://github.com/asterisk-labs/rumi/compare/v0.27.0-alpha.1...v0.27.0-alpha.2
[0.27.0-alpha.1]: https://github.com/asterisk-labs/rumi/compare/v0.26.1...v0.27.0-alpha.1
[0.26.1]: https://github.com/asterisk-labs/rumi/compare/v0.26.0...v0.26.1
[0.26.0]: https://github.com/asterisk-labs/rumi/compare/v0.25.0...v0.26.0
[0.25.0]: https://github.com/asterisk-labs/rumi/compare/v0.24.1...v0.25.0
[0.24.1]: https://github.com/asterisk-labs/rumi/compare/v0.24.0...v0.24.1
[0.24.0]: https://github.com/asterisk-labs/rumi/compare/v0.23.0...v0.24.0
[0.23.0]: https://github.com/asterisk-labs/rumi/compare/v0.22.0...v0.23.0
[0.22.0]: https://github.com/asterisk-labs/rumi/compare/v0.21.3...v0.22.0
[0.21.3]: https://github.com/asterisk-labs/rumi/compare/v0.21.2...v0.21.3
[0.21.2]: https://github.com/asterisk-labs/rumi/compare/v0.21.1...v0.21.2
[0.21.1]: https://github.com/asterisk-labs/rumi/compare/v0.21.0...v0.21.1
[0.21.0]: https://github.com/asterisk-labs/rumi/compare/v0.20.1...v0.21.0
[0.20.1]: https://github.com/asterisk-labs/rumi/compare/v0.20.0...v0.20.1
[0.20.0]: https://github.com/asterisk-labs/rumi/compare/v0.19.0...v0.20.0
[0.19.0]: https://github.com/asterisk-labs/rumi/compare/v0.18.0...v0.19.0
[0.18.0]: https://github.com/asterisk-labs/rumi/compare/v0.17.0...v0.18.0
[0.17.0]: https://github.com/asterisk-labs/rumi/compare/v0.16.0...v0.17.0
[0.16.0]: https://github.com/asterisk-labs/rumi/compare/v0.15.0...v0.16.0
[0.15.0]: https://github.com/asterisk-labs/rumi/compare/v0.14.0...v0.15.0
[0.14.0]: https://github.com/asterisk-labs/rumi/compare/v0.13.0...v0.14.0
[0.13.0]: https://github.com/asterisk-labs/rumi/compare/v0.12.0...v0.13.0
[0.12.0]: https://github.com/asterisk-labs/rumi/releases/tag/v0.12.0
[Karu 0.2.2]: https://github.com/asterisk-labs/karu/releases/tag/v0.2.2
[Karu 0.4.0]: https://github.com/asterisk-labs/karu/releases/tag/v0.4.0
