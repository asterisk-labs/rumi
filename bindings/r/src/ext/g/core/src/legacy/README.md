# Retired codecs

This folder reads frames of codecs that GeoZL no longer writes. GeoZL 1.0
deletes it and stops reading those frames, so compress their tiles again before
moving to 1.0.

| Codec | CTid | Written by |
| --- | --- | --- |
| `planar_zigzag` | `0x72D70F` | GeoZL 0.16.0 to 0.38.0, in every `planar>zigzag>...` recipe except the ones ending in `pfor` and `lanes` |
| `med_zigzag` | `0x72D711` | GeoZL 0.18.0 to 0.38.0, in every `med>zigzag>...` recipe |

Each one joined a predictor and Zigzag in a single codec. A recipe was the text
that named a graph in those releases. The chains of these recipes now store the
predictor and `openzl.Zigzag()` as two codecs, and the low-level C nodes and Python
classes that wrote these are gone.

## Find the frames

A frame of a retired codec decodes to the right samples and gives a warning. In
Python, turn the warning into an error to see which frames give it.

```python
import warnings

import geozl

with warnings.catch_warnings():
    warnings.simplefilter("error", FutureWarning)
    for name, frame in frames.items():
        try:
            geozl.decompress(frame)
        except FutureWarning:
            print(name)
```

R, Julia and JavaScript show the warning once per session. A program that calls
the C library, or that decodes with an OpenZL context of its own, gets it from
`geozl_legacy_notice` after each decode.

## Compress a tile again

A lossless tile comes back exactly, so compress what you read. Use the dtype and
shape you keep for it, because the frame does not carry them. Any lossless chain
that takes that dtype will do, such as the first one of `geozl.profile(tile)`.

```python
tile = geozl.decompress(frame).view(dtype).reshape(shape)
frame = geozl.compress(tile, chain)
```

Compress a lossy tile from its source data with the same bound, because a
second bound over what you read can add error to the first. Without the source,
compress what you read with a lossless chain. That adds none and may take more
space.

Read the new frame back before you delete the old one.

## Retire another codec

When a release wrote the codec, delete its encoder and move its decoder here.
Register it in `legacy.c`, where it calls `geozl_legacy_mark`, add its CTid to
`GEOZL_CTID_RETIRED` and mark its golden frames with `"legacy": true`. A codec
that no release wrote is deleted instead.

GeoZL 1.0 also deletes `geozl_legacy_notice` with its callers,
`geozl_register_legacy`, `bindings/python/geozl/lossless/_legacy.py`, the golden
frames marked as legacy and the slots of these codecs in
`fuzz/binding_fuzzer.c`.
