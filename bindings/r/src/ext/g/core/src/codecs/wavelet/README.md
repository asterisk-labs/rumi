# The wavelet codec

A lossy codec for all the bands of a satellite image at once. You give it the
bands in groups, and for each group an error in the units of its pixels. The
root mean square error of every tile that comes back, over all its bands
together, is at most that. A pixel of 0 has no data, here it is called a hole,
and it always comes back as 0. In int16 a hole has the lowest value, or the one
of a `Nodata` before the codec when no pixel is below it. The encoder counts every
pixel from there, so inside the codec a hole is 0 too. When some pixel is below
it, `Nodata` keeps those holes in a mask of its own.

This page is the map of the folder. [`spec.md`](spec.md) is the contract, with
every byte that the codec writes and every operation that turns them into
pixels.

## What happens to an image

The input is a tensor, a stack of planes of 16 bits with one band in each. A
band with large pixels comes repeated until it fills its plane. The encoder
finds how many values a pixel fills along a side, its `repeat`, 1 to 6, and
codes each pixel once. The planes of a group have pixels of the same size and are
coded together. A group is cut in tiles of up to 512 x 512 pixels, and each tile
goes through six steps.

1. Shift the bands until their clouds match, when that pays. Every band sees a
   high cloud from another angle, so it stands somewhere else in each one.
2. Predict the tile from the bands of groups that are already coded, and go on
   with what the prediction missed.
3. Mix the bands with a matrix. Bands look alike, so the first of the components
   that come out holds most of the tile and the last ones are almost empty.
4. Run a wavelet over every component. It leaves a version of half the size and
   three subbands with the detail, and halves the small version again, up to
   seven times. In a tile with several kinds of ground, every cell of 16 x 16
   pixels has a class. A class has two matrices more, one for the finest detail
   and one for the two depths after it.
5. Divide by a step and round, which gives the levels. Nearly all that is lost
   is lost here. The encoder looks for the step whose error is just under the
   asked one.
6. Write the levels with an entropy coder. The levels around one that are
   already written say how large it should be, and an expected level takes few
   bits.

The decoder goes back in the same way, and adds small filters after the wavelet
that take away part of the rounding. Every sum is of whole numbers, so all
machines give the same pixels. The encoder runs the same code in two places.
`encode/trial.c` measures the error of a tile with it. And a coded tile is
decoded as soon as it is written, because the next group is predicted from the
pixels that the decoder will have and not from the original ones.

The codec knows no satellite, it takes groups from its caller. `Wavelet` of a
chain takes them as a list, and [`products.c`](../../api/products.c) has those of
four products under a name, `EcL1C`, `EcL2A`, `EcLandsatL1` and `EcLandsatL2`. The
bands that see the ground take all of their `rmse`, the cirrus and thermal ones a
part.

| Product | Group | Predicted by | Error |
| --- | --- | --- | --- |
| Sentinel-2, `EcL1C` and `EcL2A` | B02 B03 B04 B08, 10 m | nothing | 1 |
| | B05 B06 B07 B8A B11 B12, 20 m | the four of 10 m | 1 |
| | B01 B09, 60 m | the ten above | 1 |
| | B10, 60 m, only in `EcL1C` | nothing | 0.2 |
| Landsat Level-1, `EcLandsatL1` | B8, 15 m | nothing | 1 |
| | B1 to B7, 30 m | B8 | 1 |
| | B9 | nothing | 0.2 |
| | B10 B11 | nothing | 0.78 |
| Landsat Level-2, `EcLandsatL2` | SR_B1 to SR_B7 | nothing | 1 |
| | ST_B10 | nothing | 0.806 |

Another product is one more row of that file. Look for `EcL1C` to find the tests
and the pages that name the products.

## The way of a tile

```
 written by encode/                         read by decode/

 pixels                                     pixels
   |  source.c, fill.c  fill the holes        ^  mask.c             find the holes
   |  align.c           shift the bands       |  mix.c, clouds.c    shift them back
   |  source.c          minus the prediction  |  predict.c, mix.c   plus the prediction
   v  mix.c, trial.c    bands to components   |  mix.c              components to bands
 components                                 components
   |  wave.c            wavelet               ^  wave.c, filter.c   inverse, and filters
   |  mix.c, trial.c    matrix of the class   |  dequant.c          matrix of the class
   v  trellis.c         choose the levels     |  dequant.c          levels by the step
 levels                                     levels
   |  levels.c          entropy coder         ^  levels.c, context.c
   v  mask.c, tile_header.c                   |  mask.c, tile_header.c
 bytes  ----------------------------------->  bytes
```

## Where to begin

Read the decoder first. It is the smaller half, and it defines the format.

1. `layout.h` and `layout.c`, how the groups sit in the tensor and where each
   tile begins in the payload.
2. `decode_wavelet_kernel.c`, all the tiles in order, then the zeros of the
   holes. `decode_wavelet_binding.c` only connects it to OpenZL.
3. `decode/tile.h`, everything a tile says of itself, and what reads it.
4. `decode/tile.c`, a tile from bytes to pixels as a short list of steps.
5. `decode/tile_header.c`, and `decode/matrix.c` for the matrices it sends.
6. `decode/levels.h`, `levels.c` and `context.c`, the entropy decoder.
7. `decode/synth.h` and `synth.c`, which runs `dequant.c`, `wave.c` and
   `filter.c`.
8. `decode/predict.c`, then `mix.c` with `clouds.h`, then `mask.c`.

A program that only wants what the headers say calls `wavelet_layout_read`,
`wavelet_find_tiles`, `wavelet_tile_area` and `wv_tile_header_read`, in this
order. An empty tile and one kept as it came have no header of their own.

The files named `*_vec.h` have loops of the `.c` file beside them, with vector
instructions and the same results. Skip them at first. `vec.h` explains their
names, and `vec_x86.h` and `vec_neon.h` have the instructions behind each one.
`decode/tables.h` holds what was fitted to images, and
`tools/wavelet_tables/train.py` writes it.

The encoder starts in `encode_wavelet_kernel.c`, and `encode/encoder.h` lists its
files in the order in which a tile meets them. `encode/tile.c` looks for the
step of each tile, with the structs of `trial.h`. `encode/source.c` fills,
shifts and predicts it, with what `align.c` and `predict.c` choose.
`encode/trial.c` does the rest for one step and one choice of matrices, and
measures the error. `encode/log_cost.c` estimates the bits of a choice without
coding it.

On a GPU, begin with `gpu/wavelet_codec.c`, which lists what happens to a batch
of frames and hands every step to the device. `gpu/wavelet_capture.c` stops
OpenZL at the codec, and `gpu/wavelet_frame.c` reads the tile headers there and
copies the strips. `gpu/wavelet_plan.c` then decides which tiles run together.
The kernels are one program, `gpu/wavelet.slang`, with the steps of the decoder.
`wavelet_unpack.slang` goes from the payload to levels, `wavelet_synth.slang`
from there to components and `wavelet_bands.slang` to the tensor. Before them it
includes `wavelet_wave.slang`, how the threads of a wave share what they have,
and `wavelet_tile.slang`, the fields of a tile. `wavelet_hip.h` has the functions
that only an AMD card needs.

## Words and prefixes

| Word | Meaning |
| --- | --- |
| grid | how the pixels of a group sit in the tensor |
| reference, `ref` | a band of an earlier group that predicts, its pixels have to fit evenly in those of the tile |
| depth | how many times the wavelet halved, 0 is the full size. The subbands of a depth have half its rows and columns |
| level, scale | a quantized coefficient, and a code for how large those of a subband are |
| context | what the neighbours say about the size of a level, 0 to 63 |
| octet | eight levels of the even or of the odd columns of a row, which have a flag when all of them may be 0 |
| quantizer | which magnitudes a level may have, the even ones or 0 and the odd ones, as the state of the trellis says |
| class, activity | which matrix a cell uses, and which filter taps a sample uses |
| block, strip | 64 x 64 pixels with the height of the clouds at its center, and 128 columns with a payload of their own |
| lane | one of several things that go together, such as the rANS states of a strip, up to 32 that take turns, or the threads of a wave on the GPU |
| source, variant, trial | in the encoder, the tile as it came, with one choice of shift and prediction, and coded with some matrices and a step |

Names begin with `wavelet_` for the tensor, `wv_` for a tile, `wve_` in the
encoder and `wvt_` for fitted tables. A function without a prefix is only used
in its own file.

## Making a change

`spec.md` says every step of the decoder once. The code has most of them three
times, in the `.c` file, in the `_vec.h` beside it and in Slang, so a change goes
to all of them. The shift of the clouds is in `encode/align_move.h` too, with
floats, and `tools/wavelet_tables/train.py` has the contexts and their raw bits.

`make test-c` runs `test/test_wavelet.c`, which codes small tensors with plain C
and with each vector path and compares them, and then damages frames.
`GEOZL_SIMD=scalar` keeps any program on plain C. When two paths differ, compare
what every step leaves, which are the levels and contexts of `wv_levels_read`,
the samples after each depth of `wv_synth`, the prediction, and the bands after
`wv_mix` and after `wv_unalign`. `wv_render` does these two at once and rounds to
pixels.

After a change in `decode/` run `make test-san` and
`make fuzz FUZZ_TARGETS=wavelet_plan` too. The frames in
`bindings/python/test/golden` must keep their pixels. A change that gives others
is a mistake or a new format, and
[`compatibility.md`](../../../../docs/compatibility.md) says what a new format
needs.
