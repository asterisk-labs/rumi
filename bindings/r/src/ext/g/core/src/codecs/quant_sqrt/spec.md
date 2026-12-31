# quant_sqrt Decoder Specification

Lossy numeric codec, CTID `0x72D783`.

`quant_sqrt` follows a signal-dependent noise model. The encoder promises:

    |x - reconstructed(x)| <= max_error * sqrt(a + b*x)

`max_error` must be positive. `a` must be nonnegative and `b` positive. Supply
`a` and `b` together, or fit them from the tile.

The stream carries grid indices wherever they fit. A sqrt index is not held down
by the sample it came from the way a linear one is: `sqrt(x + offset) / step`
climbs as the bound tightens, so a tight bound on a narrow integer element can
ask for more levels than the element carries. There the reconstruction, which
always fits, is stored instead, on the same grid, so the levels and the bound do
not change with the choice. Floating-point input always carries
indices.

## Inputs

One numeric stream with the element count and width of the original type.

## Codec header

Exactly 18 little-endian bytes:

- Byte 0: original type. Codes 0..3 are u8, u16, u32, and u64; 4..7 are the
  signed types of the same widths; 8..10 are f16, f32, and f64.
- Byte 1: flags. Bit 0 means the source contained no negative finite sample.
  Bit 1 means the stream stores reconstructed values, which only an integer
  frame does. Bit 2 selects binary32 arithmetic when rebuilding f32 indices.
- Bytes 2..9: `step` as IEEE binary64.
- Bytes 10..17: `offset` as IEEE binary64.

A frame is corrupt if the type or flags are unknown, `step` is not positive and
finite, `step * step` is smaller than `DBL_MIN`, `offset` is negative or not
finite, bit 1 is set for a floating-point type, or bit 2 is set for a type
other than f32. An integer frame carries either the index or the
reconstruction; both are legal.

## Grid and decoding

The model is transformed with:

    c      = max_error * sqrt(b)
    offset = a / b
    reconstructed(q) = (q * step)^2 - offset

`step` and `offset` are sufficient to decode a frame; they do not in general
allow `a` and `b` to be recovered.

The encoded stream always has an integer representation:

| Input | Storage | Reconstruction |
| --- | --- | --- |
| integer | index | evaluate `(q * step)^2 - offset`, then round to an integer |
| integer | values | copy the stored value, floored at zero when flag bit 0 is set |
| float | index | evaluate `(q * step)^2 - offset` |

Valid encoder indices are nonnegative. The encoder chooses the nearest level in
the original `x` domain:

    t = (x + offset) / step^2
    q = 0                              when t <= 1/4
    q = floor(1/2 + sqrt(t - 1/4))     otherwise

Index reconstruction uses binary32 arithmetic for f16 always, and for f32 when
flag bit 2 is set; otherwise it uses binary64. The result is clamped to the
output range and to zero when flag bit 0 is set.

## Cutting the step

For integer input, `step = c * (1/2 - share)`. The remaining half of the bound
covers rounding to an integer. `share` reserves room for binary64 rounding.
When the bound is below one, reconstruction must return the original sample.

    share = min(1/4, 6 * DBL_EPSILON * reach)

`reach` is the smaller of `1 / c^2` and the type's largest value plus `offset`.
For a signed type, it is at least `offset`, unless `offset` alone would take the
share past `1/4`. The step depends on the type, so every tile of a product uses the
same grid.

The resolver rejects a grid if its level calculation is unreliable. It also
rejects a tile with negative samples when rounding `offset` could exceed the
bound. For every input type, it rejects a step whose square is below `DBL_MIN`.
The kernels make the same check.

The floating-point index path subtracts the encoding and output-rounding costs
from `c`. Let `u = sqrt(maxAbs + offset)` and
`g(x) = |x| / sqrt(x + offset)`. Binary64 reconstruction uses
`eps * max(g(lo), g(hi)) + 3 * DBL_EPSILON * u` as its charge. For f32, the
resolver may set flag bit 2 and replace the first term with `8 * eps * u`, plus
`2 * eps * (g(lo) + c)` if `lo` is negative. It does so only when that replacement
is at most one quarter of `c`; the second term remains. For f16, which always
rebuilds in binary32, the first term becomes

    eps * (max(g(lo), g(hi)) + c) + 8 * 2^-24 * u

A grid is refused if the remaining step is not positive or the index range
does not fit the stream.

The bound is defined only where `a + b*x` is positive. A tile extending below
`-a/b` is refused. Non-finite samples are outside the guarantee. A chain keeps
NaN in a mask before this codec and refuses an infinity that `Nodata` does not
mark. For floating-point input the guarantee starts at the smallest normal value.
A subnormal has neighbours a flat gap apart, and no charge against a bound that
shrinks with the signal covers that gap. The encoder does not decode and verify
every sample again; the resolver's construction is covered by tests and fuzzers.

## Fitting the noise model

A `QuantSqrt` codec without `a` and `b` fits them from each tile. The estimator
uses 8 by 8 local blocks and a low variance quantile per intensity bin,
following Abramova et al. (2016) and the Poisson-Gaussian model of Foi et al.
(2008).

Fit once per product when possible and give `a` and `b`, because a fit for each
tile changes the grid between tiles. In Python, `geozl.lossy.fit_noise()` pools
several rasters and also reports the number of blocks and bins, the intensity
range, the collinearity and the residual of the fit.

## Output

One numeric stream with the original type and element count.
