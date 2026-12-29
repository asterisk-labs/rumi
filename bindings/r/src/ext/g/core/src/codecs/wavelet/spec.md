# wavelet Codec Specification

Lossy codec for the bands of a satellite image, CTid `0x72D784`. It takes a
tensor of uint16 or int16 planes in groups that the caller names, and keeps the
root mean square error of every tile of a group under a number that the caller
gives. The pixels of a group may be larger than those of another one, repeated to
fill the tensor, and a group may be predicted from the ones before it.

This page is for somebody who writes another reader. [`README.md`](README.md)
tells what the steps are for.

A value of 0 has no data. It comes back as 0 and no other value does. When the
sample without data is another one, as in int16, the codec header names it. The
values are then how far the samples are over that one, so they are uint16 too and
0 still has no data. This page is about the values, and the last step of
[decoding a tensor](#decoding-a-tensor) turns them into samples.

## Numbers

The reader works in integers and every reader gives the same values. In this
text `>>` rounds down, also for negative numbers, `/` between integers drops the
fraction, and `S(...)` is a sum. A number in 2^-14 is an integer that counts
units of 2^-14. Products and their sums need 64 bits. What a step leaves is an
integer of 32 bits, and so are sums and differences of samples alone. They wrap,
which only a damaged frame can notice.

The fitted numbers live in [`decode/tables.h`](decode/tables.h), which is part
of this specification. Names that begin with `wvt_` are tables of that file.
[`tools/wavelet_tables`](../../../../tools/wavelet_tables/train.py) fitted them
to Sentinel-2 and Landsat images.

## Words and symbols

| Word | Meaning |
| --- | --- |
| value | an element of the tensor |
| pixel | an element of a group, which fills `repeat` by `repeat` values |
| band | a plane of the group of a tile. A tile has `N`, 1 to 8 |
| reference | a plane of an earlier group that predicts the tile. It has `M`, 0 to 16 |
| component | a sum of bands, which is what is coded. A tile has `R`, 1 to `N` |
| depth | how often the wavelet has halved both sides, 0 is the full size. A tile has `L`, 1 to 7 |
| subband | subband 0 is the low band, the image at the smallest size. HL, LH and HH follow for every depth from `L - 1` to 0, so subband `s` has depth `L - (s + 2) / 3`. HL has the detail along the rows, LH the one down the columns and HH both |
| level | a quantized coefficient |
| scale | a code for how large the levels of a subband are, two an octave. 0 is a subband without any |
| context | what the neighbours say about the size of a level, 0 to 63 |
| class | which matrix a cell of 16 by 16 pixels uses. A tile has `K`, 1 to 8 |
| activity | how much the samples around one change, 0 to 7. It chooses the taps of a filter |
| sample | an integer of the last steps, `2^down` of them are one pixel unit |
| strip | 128 columns with a payload of their own |
| block | 64 by 64 pixels with the height of the clouds at its center |
| hole | a pixel without data |

`Y` and `X` are the rows and columns of a tile in pixels, and `PY` and `PX` the
same up to a multiple of 64. `si` is the step index of the quantizer, whose step
is `2^(si / 1024 - 3)` pixel units.

## Inputs

One numeric stream of 2-byte elements, plane after plane, row after row. An
empty stream has no codec header and an empty payload.

## Codec header

Little endian, at most 118 bytes.

| Bytes | Field |
| --- | --- |
| 1 | planes of the tensor, 1 to 64 |
| 4 | rows, 1 to 2^20 |
| 4 | columns, 1 to 2^20 |
| 1 | groups, 1 to 8 |

Every group follows in the order of decoding.

| Bytes | Field |
| --- | --- |
| 1 | planes of the group `n`, 1 to 8 |
| `n` | which planes of the tensor they are |
| 1 | low half `repeat`, 1 to 6. High half `offset` of the rows |
| 1 | low half `offset` of the columns, then two bits of `anchor` of the rows and two of the columns |
| 1 | bit `k` is 1 when group `k` predicts this one |
| 1 | side of its tiles, in units of 64 pixels, 1 to 8 |

After the groups the header ends, or it has these two fields.

| Bytes | Field |
| --- | --- |
| 2 | `nodata`, the bits of the sample without data |
| 2 | `last`, how far the largest sample of the type is over that one |

Without them `nodata` is 0 and `last` is 65535, which is uint16 with 0 for no
data. A header that has them with those two numbers is corrupt, so every frame
has one header. A reader takes any other pair. In int16 with -9999 for no data,
`nodata` is `0xD8F1` and `last` is 32767 + 9999. They do not say whether the
samples have a sign. No frame of GeoZL keeps the type of its samples, and the
caller has to know it.

Every plane is in one group, `offset` is less than `repeat`, and `anchor` is at
most 2. Only earlier groups predict, so the bits of the group itself and of
later ones are 0. When group `k` has its bit and `repeat` here is a multiple of
the `repeat` there, all its planes are references. Otherwise it gives none,
although the bit is 1. A group has at most 16 references. The header is corrupt
if any of this fails or if bytes are missing or left.

A pixel fills `repeat` by `repeat` values. Pixel `k` starts at value
`max(k * repeat - offset, 0)` of its axis, so `offset` is how many values are
cut from the first one, and an axis of `size` values has
`(size + offset + repeat - 1) / repeat` pixels. `anchor` says where the center
of a pixel is, 0 in its middle, 1 at its first value and 2 at its last one. In
halves of a value the center of the first pixel is `C`, which is `repeat - 1`, 0
or `2 * repeat - 2` for the three, less `2 * offset`.

## Payload

Little endian too. For every group, a `uint32` for each of its tiles, row by
row, and then the tiles in the same order. The low 31 bits are the size of the
tile in bytes. The high bit says that the pixels come as they are, as `uint16`,
plane after plane, and then the size is exactly theirs. A word of 0 is a tile
without data, all of it 0. The payload is corrupt if the sizes do not fill it.
Few bytes may ask for a very large tensor, so a reader counts the words before
it takes memory.

A coded tile has a header, the bytes of a mask and the levels.

## Decoding a tensor

1. Decode the groups in order. Every pixel goes to all the values that it fills.
   A hole keeps the pixel that the tile gives it, because it predicts later
   groups.
2. Set to 0 the values of the holes that the masks name.
3. Turn every value `v` into the sample `min(v, last) + nodata`, modulo 2^16. The
   minimum keeps an error at the top of int16 from wrapping to its lowest value.

A tile goes from levels to coefficients and by the wavelet to components, the
band matrix makes bands of them, the prediction is added, the bands are shifted
back, and the result is rounded to pixels.

A reader that wants only some groups also decodes the ones that predict them,
and the ones that predict those. The values of the others are 0 before the last
step, so their samples have no data.

The GPU reader gives the same values while the samples stay under 2^25, because
it sums in 32 bits or in floats. It leaves three kinds of frame to the CPU, those
whose header has `nodata` and `last`, those with more than 65 535 tiles and those
with a tile where `down` is over 0 and `hi` over `2^24 >> down`, two numbers that
the next sections define. GeoZL writes the last kind only for an error under one
pixel unit in very bright tiles, for example 0.5 where a pixel is over 32 768.

The last rule keeps the samples of every band under 2^24. It does not look at
the components, which mix up to 8 bands and can be almost three times as large.
They pass 2^25 only in the brightest tiles that it lets through, and no such tile
of GeoZL's encoder gave other pixels in our tests. A crafted frame can hold levels
that no image gives and go far beyond, and then a GPU may give other values.

## Tile header

One rANS stream, a state `x` of 32 bits over 16-bit little endian words. It
begins with two words, the low one first. The frequencies of a symbol add up to
2^16, and each of its values has a range as long as its frequency, in order. The
value that was written is the one whose range holds `slot = x & 65535`. With its
frequency `f` and `low`, where its range begins,
`x = f * (x >> 16) + slot - low`, and if that is under 2^16,
`x = x << 16 | word`. After the last field the state is 2^16.

- `bits(n)` reads `n` bits as one symbol, `slot >> (16 - n)`. More than 16 come
  16 at a time, the low ones first.
- A symbol with the counts `c` for `n` values has the frequencies
  `1 + c * (65536 - n) / (sum of the counts)`. What is left goes to the largest
  count, the first one if they tie.
- A uniform symbol has equal counts, and takes nothing when it has one value.
- A vector of numbers begins with `t = bits(6)`, which gives a context `c`,
  `2 * t + 1` for `t` under 32 and `61 + 2 * (t & 1)` from there on. Every
  number has a symbol of 16 values, with row `256 + c` of `wvt_freq` times 16
  for its frequencies. Value 15 is open. It goes on with `z` zeros up to a one,
  at most 20 and then without the one, and `v = bits(z)`, and stands for
  `15 + 2^z + v - 1`. Under it go `low(c)` raw bits, plus `(t - 30) / 2` for `t`
  from 32 on, where `low(c) = c < 41 ? 0 : (c - 37) >> 2`. A sign bit follows a
  number that is not 0, 1 for a minus. Magnitudes stop at 2^24.
- A grid has numbers under a limit `k`, row by row. The one at the left and the
  one above, 8 outside, choose one of the sets of counts. A set begins at
  `8 / k` for every number, plus 8 for each of these two neighbours that is that
  number, and what is read adds 8 to its own count there.

The fields come in this order.

| Field | Coding |
| --- | --- |
| aligned | `bits(1)`, 1 when the bands were shifted |
| window | `bits(2)`, only when `M > 0`. 0 to 3 mean no prediction and windows of 1, 3 and 5 pixels a side |
| depths `L` | the most depths less a symbol that always has the seven counts 70, 1, 1, 1, 1, 1, 1 |
| step index `si` | `bits(14)` |
| mask size | `bits(1)`, and when it is 1, `k = bits(5)` and `2^k + bits(k)` bytes. Else there are no holes |
| limits `lo`, `hi` | `bits(1)`, and when it is 1, 16 bits each. Else 1 and 65535 |
| shift | when aligned |
| prediction | when there is a window |
| means | a vector of `N`, at most 2^18 |
| matrices | |
| filters | |
| scales | |

The most depths begin at 0 and grow by one while they are under 7, `PY >> most`
and `PX >> most` are both even, and the smaller of the two is over 2. `L` is at
least 1. `lo` is at least 1 and at most `hi`. The mask fits in what the header
leaves of the tile.

**Shift.** A vector with two numbers for every band, how many rows and how many
columns it was shifted, at most 1023. The shift times the height of a cloud is
in 1/256 pixel. Then `bits(1)`, where 1 means that all the heights are 4, and 0
is followed by a grid of the heights under 8, one for every block.

**Prediction.** The weights are in 2^-9. For every reference comes a vector of
`N`, with the weight that the center of its window has for each band. With a
window `w` over 1, `s = bits(3)` follows, and then for every band, and in it for
every reference, a vector with the other `w * w - 1` weights of the window, row
by row without the center, to be multiplied by 2^s. The magnitudes of all the
weights of a band add up to at most 32767.

**Matrices.** The components `R`, a uniform symbol of `N` values plus 1. The
classes `K`, a symbol of counts 8, 1, 1, 6, 1, 1, 1, 3 plus 1. `bits(1)` says if
there are class matrices, which need `R = N`. Then the rotations of the band
matrix `G`, with `R` rows, and those of `2 * K` class matrices, with `N` rows,
first all the classes for depths 1 and 2 and then all of them for depth 0. With
`K` over 1, a grid of numbers under `K` gives the class of every cell.

A matrix of `n` rows and `N` columns has `min(n, N - 1)` precisions. The first
one is a uniform symbol of 11 values. The others have count 16 for the value
before, 12 for one less, 6 for two less and for one more, and 1 for the rest. A
value `v` over 0 means that the row has angles of `v + 1` bits, and 0 that it
has none. Then one vector with the `N - 1 - k` angles of every row `k` that has
bits, at most `2^bits`, in units of `2^-bits` quarter turns. Without any there
is no vector.

The matrix begins as the identity in 2^-24. For `k` from `n - 1` to 0 and `j`
from `k + 1` to `N - 1`, with an angle that is not 0, columns `k` and `j`, which
hold `p` and `q` in a row, become `p * c - q * t` and `p * t + q * c`, plus 2^23
and `>> 24`, where `c` and `t` are the cosine and the sine. The first `n` rows
are `(m + 512) >> 10`, in 2^-14. For an angle `a` in 2^-11 quarter turns the
sine is `(s * a + 2^22) >> 23` in 64 bits, with `s = 3912` first and then
`s = T - (s * a^2 >> 22)` for `T` = 247311, 11025434, 321727694, 5476435575,
44390314771, 107944301636. The cosine of `a` is the sine of `2048 - |a|`.

**Filters.** Depth `d` under 3 has filters when `d < L` and both `PY >> d` and
`PX >> d` are at least 32. For depths 2, 1 and 0, every component has a symbol,
0 without a filter. At depths 1 and 2 a 1 is the filter of `wvt_filter`. At
depth 0 a 1 is a filter with one set of taps, and a 2 one with a set for each of
the eight activities. The counts begin again at every depth, at 3 and 3, or at
6, 1 and 1 at depth 0, and the count of a symbol grows by 2 when it is read. If
a component has a filter at depth 0, `cross = bits(2)` follows, how many other
components these filters look at. Then for every component and every set of its
taps come `bits(1)` and, when it is 1, a vector of `24 + 3 * cross` taps, at
most 127. The others are 0.

**Scales.** For every component, a symbol of row 7 of `wvt_scale`, where 0 means
that all its scales are 0. `last` is the closest component before it that had
another symbol there. Then, for every subband `s`, a symbol of row 0 without
`last`, of row 1 when `last` has 0 there, and else of row `2 + min(d, 4)`, with
`d` the depth of the subband and `L` for the low band. Symbol 0 is a scale of 0
and symbol 15 is followed by the scale in `bits(6)`. Any other symbol `v` moves
a guess, up by `v / 2` when it is even and down by `v / 2` when it is odd, so 1
keeps it, and the result is held in 1 to 63.

The guess is what `last` has at `s`. When subband `s - 1` has scales that are
not 0 here, `u`, and in `last`, `w`, it is that plus `3 * (u - w) / 4`, held in
1 to 63. If `last` has 0 at `s` or there is none, the guess is `u`, or 30 when
that is 0 or `s` is 0.

A component has levels when any of its scales is not 0. The header is corrupt if
a limit fails, if words are missing, if the state does not end at 2^16, or if
`cross` is over 0 and not under the number of components with levels. The mask
follows.

## Mask

The mask has a bit for every pixel and band, 1 for a hole. It goes line by line.
The first byte is 0 when lines are rows and 1 when they are columns, and nothing
else. The rest is a binary arithmetic coder. `range` begins at 2^32 - 1 and
`code` with four bytes, the first one highest, and the bytes after the end
are 0. The share of a one is
`f = max((16 * n1 + 6) * 2^16 / (16 * (n0 + n1) + 12), 1)`, from how often its
context had a zero, `n0`, and a one, `n1`, both 0 at the beginning. With
`low = (range >> 16) * f`, the bit is 1 when `code < low`, and then
`range = low`. Else both lose `low`. While `range` is under 2^24, `range` goes
up by 8 bits and `code` too, with the next byte below. The count of the bit
grows by one, and when the two add up to more than 65535 each becomes
`(count + 1) / 2`.

First comes the common plane, with the holes that every band of the tile has.
Then for every band a bit says if it has more than those. These bits share two
counts of their own. If it has more, its plane follows with new counts, where
the common holes take no bit.

A context is made of seven pixels around pixel `x` of the line, 0 outside, of
the distance to a predicted edge, 0 to 4, and of what the band before has there,
0 to 2. Each combination has its own counts. The seven are these.

- In the line, `x - 1` and `x - 2`.
- In the line above, `x - 1`, `x`, `x + 1` and `x + 2`.
- Two lines above, `x`.

For `x = 0` the first pixel of the line above stands for both pixels at `x - 1`,
the one in the line and the one above.

An edge is an `x` over 0 that is not common and differs from the pixel at its
left. When the line above has more than 8 edges, none is predicted. Else each of
them is, from the `n` lines right above, as many as go on without a gap with the
same number of edges, at most 48. If line `y - i` has the edge at `x_i` and
`d = n * S(i^2) - S(i)^2`, the least squares line puts it at
`(2 * (S(x_i) * S(i^2) - S(i) * S(i * x_i)) + d) / (2 * d)`, held in 0 to the
length, or at `x_1` with one line. The pixels from two before it to one after it
have the distances 4, 3, 2 and 1, but only from two after the largest edge that
was predicted before it in the line. All others have 0.

The band before is the last one of the tile whose plane was read here, without
the common holes. It gives 2 when the pixel is a hole in it, 1 when one of its
four neighbours is, and else 0. Common holes count as 0 for the contexts and the
edges of a plane.

## Levels

The components are coded in strips of 128 columns that know nothing of each
other. A strip has `128 >> (d + 1)` columns of a subband of depth `d`, and as
many of the low band as of the largest depth. In a tile whose `PX` is no
multiple of 128 the last strip is half as wide.

First there is a `uint32` for every strip, its size in the low 30 bits and its
lanes in the high two, which mean 1, 4, 16 and 32. The payloads follow. Each
begins with a `uint32` state for every lane, 16-bit words follow forward, and
raw bits go backward from the end, the lowest bit of the last byte first. The
first bit of a raw number is its lowest one.

A symbol works as in the header, but its frequencies add up to 2^12, so
`slot = x & 4095` and `x = f * (x >> 12) + slot - low`. At the end every state
is 2^16, and the words and the raw bytes together fill the payload. Bits of the
last raw byte that nothing asked for may have any value. The tile is corrupt if
this fails, also when a payload has no room for its states, or if the payloads
do not fill the tile.

A strip has its components in order, each with its subbands in order. A subband
with a scale of 0 takes nothing and its levels are 0. In a row all the even
columns come first, counted from the left edge of the strip, and then all the
odd ones, which know both levels beside them. Every half goes in octets, eight
levels each and the last one with what is left.

### Contexts

The context of a level says how large it should be. It comes from a sum of the
magnitudes of other levels times weights, which stays in units of 2^-14.
Magnitudes count up to 1023 and are 0 outside the strip. Row `g` of `wvt_weight`
has the weights in 2^-20. It is 0 for the low band and else
`1 + 3 * o + min(d, 2)`, with `o` 0, 1, 2 for HL, LH, HH.

`scaled(w, h)` is `w * 2^(h / 2)` in 2^-14, and exactly `(v + 2^(s - 1)) >> s`,
with `v = w * 32768`, or `w * 46341` for an odd `h`, and `s = 21 - (h >> 1)`. If
`s` is not over 0 it is `v << -s`. It stops at 4000000.

These weights are for a level at row `y` and column `x` of its subband. The
parent is the same subband one depth further. The largest depth has none, the
low band does not count as one. The subband before is HL for LH and LH for HH,
and the one before that is HL for HH.

| Weight | Of the magnitudes |
| --- | --- |
| 2 | of the parent at `(y >> 1, x >> 1)` |
| 3 | left, right, above and below that one |
| 4 | two of these four again, above for an even `y` and below for an odd one, left for an even `x` and right for an odd one |
| 5, 6, 7, 8 | of the component before, in the same subband, at `(y, x)`, at `(y, x - 1)` and `(y, x + 1)`, at `(y - 1, x)` and `(y + 1, x)`, and at the four corners |
| 9, 10 | two components before, at `(y, x)`, and at its four neighbours |
| 11, 12, 13 | of the subband before in this component and depth, as 5, 6 and 7 |
| 14, 15, 16 | of the subband before that one, the same |
| 17, 18, 19, 20 | of this subband for even columns, at `(y - 1, x)`, at `(y - 1, x - 1)` and `(y - 1, x + 1)`, at `(y - 2, x)`, and at `(y - 1, x - 2)` and `(y - 1, x + 2)` |
| 24 to 27 | the same as 17 to 20 for odd columns |
| 28 | of this subband for odd columns, at `(y, x - 1)` and `(y, x + 1)` |

Weights 2 to 16 count as `min(scaled(w, scale - its scale), 65535)`, where the
second scale is that of the subband with the magnitudes, and as 0 when that
is 0. Weights 17 to 20 and 24 to 28 count as `min((w + 32) >> 6, 65535)`. The
other five are numbers of their own.

1. `v` is `1 + scaled(w0, 0) + scaled(w1, scale - 34)` plus the magnitudes with
   weights 2 to 16, at most 2^22 - 1.
2. In odd columns `v` becomes `g * v >> 10`, with
   `g = min((w21 + 512) >> 10, 1023)`, plus
   `scaled(w22, 0) + scaled(w23, scale - 34)`.
3. The magnitudes with the weights of this subband are added, and the size of
   the level is that, at most 2^24 - 1.

The context of a size `v` is 0 under 32 and else
`4 * (e - 5) + (v >> (e - 2) & 3)`, at most 63, where `2^e` is its highest bit.

### Magnitudes

When the sizes of an octet add up to less than 4915 it has a flag, 0 with the
frequency that `wvt_flag` has for the context of the sum, and then all its
levels are 0. The flags of half a row come first, then the symbols of the levels
in the other octets. In half a row the flags, the symbols and the signs are each
counted from 0, and number `i` uses lane `i` modulo the lanes.

A level has a trellis state, which begins at 0 for every column and subband and
goes down the rows, also through levels that a flag made 0. The row of
`wvt_freq` for its symbol is its context, plus 64 when the state is odd, plus
128 behind a flag. The raw bits of half a row come after its symbols, level by
level. Symbol 15 goes on with `z` zeros up to a one, at most 24 and then without
the one, and with `z` bits `v`, and stands for `15 + 2^z + v - 1`. Under it go
`c < 41 ? 0 : (c - 41) >> 2` low bits for the context `c`. The result `w` stops
at 16384. The magnitude is `2 * w`, or `2 * w - 1` when the state is odd and `w`
is not 0, and at most 32767. The next state is `state >> 1`, xor 18 when the
state is odd, and xor 4 when `w` is.

### Signs

After the magnitudes of a row come the signs of its even columns and then of the
odd ones, for the levels that are not 0. Each has a guess, the sign of a sum of
levels held in -16 to 16 with the weights of `wvt_sign[min(d, 3)][o]`. The sum
wraps at 16 bits, and 0 guesses a plus.

| Weight | Of the levels |
| --- | --- |
| 0 to 4 | of the component before, in the same subband, at `(y, x)`, `(y, x - 1)`, `(y, x + 1)`, `(y - 1, x)` and `(y + 1, x)` |
| 5 to 9, 10 to 14 | the same two and three components before |
| 15, 16, 17, 18 | of this subband at `(y - 1, x)`, `(y - 1, x - 1)`, `(y - 1, x + 1)` and `(y - 2, x)` |
| 19, 20 | of this subband for odd columns, at `(y, x - 1)` and `(y, x + 1)` |

The sign has a symbol, 0 when the guess is right. The frequency of that is
`wvt_right[min(a * b >> 16, 31)]`, where `a = min(4 * |sum|, 65535)` and
`b = min(magnitude, 64) * 512 * wvt_inverse[context] >> 16`.

A subband may bring its own weights. With `e = (scale - 34) >> 1` and `n` levels
in the strip, it has a raw bit before its first row when `n * 2^e`, rounded
down, is at least 256. When the bit is 1, every weight whose component has
levels here gets a difference, and also the six of its own. It has `z` zeros up
to a one, at most 6, and takes one bit after them in any case. Then `z` bits `v`
follow, and three more, `low`, for `t = (2^z + v - 1) * 8 + low`. It means
`t / 2`, or `-(t / 2) - 1` when `t` is odd. Weights are held in -127 to 127.

### Low band

The same octets, flags and raw bits, without a trellis. The symbols use row
`256 + c` of `wvt_freq`, with or without a flag, and have `low(c)` low bits, as
in a vector of the header. Magnitudes stop at 2^28. After both halves of a row
comes a raw sign for each one that is not 0, in the order of the columns. What
was read are differences, and those are the magnitudes that the contexts see.
When the component has all its rows, every level is its difference plus
`left + above - above left`, with 0 outside the strip. The tile is corrupt if
one goes over 2^28.

## Levels to samples

A pixel unit is `2^down` samples, `down = 12 - (si >> 10)`, which goes from 12
to -3. What this leaves of the step is `p`, from 1 to 2 in 2^-30. It is 2^30 at
first, and `p = (p * r + 2^29) >> 30` for the bits 9 to 0 of `si` that are 1,
with `r` = 1518500250, 1276901417, 1170923762, 1121280436, 1097253708,
1085434106, 1079572136, 1076653033, 1075196443, 1074468888.

A level of magnitude `v` becomes `(64 * v + offset) * m`, with its sign, plus
`2^(shift - 1)` and `>> shift`. The offset is
`wvt_offset[quantizer][context / 4][i]`, with `i` 0 for 1 and 2, 1 for 3 and 4,
and 2 for the rest, and the quantizer is the lowest bit of its state. `m` is
`(p * c + 2^46) >> 47`.

| Depth | `c`, `shift` for HL and LH | for HH |
| --- | --- | --- |
| 0 | 1505079753, 12 | 1756504917, 12 |
| 1 | 1751575628, 13 | 1282872973, 12 |
| 2 | 1609910762, 14 | 1090348064, 13 |
| 3 | 1599639584, 15 | 2138218518, 15 |
| 4 | 1611011906, 16 | 1081581452, 15 |
| 5 | 1615296534, 17 | 1086576135, 16 |
| 6 | 1616474778, 18 | 1087965664, 17 |

A level of the low band becomes `(v * m + 2^(19 + L)) >> (20 + L)`, with
`m = (p * c + 2^29) >> 30` and `c` for 1 to 7 depths 644821725, 597880157,
594262683, 598359517, 599899194, 600322152, 600430417.

With class matrices, at depths under 3, the components at every point of a
subband are turned by the matrix `Q` of its cell, which is
`(y >> (3 - d), x >> (3 - d))` for point `(y, x)` at depth `d`. Component `j` is
the sum of `Q[i][j]` times component `i`, plus 2^13 and `>> 14`.

### Wavelet

From the largest depth to depth 0, the low band and three subbands become the
next low band, and the one of depth 0 is the component. It goes down the columns
first, the low band with LH and HL with HH, and then along the rows, the first
result as `low` and the second as `high`. Even and odd samples `2p` and `2p + 1`
are these sums plus 2^14 and `>> 15`.

    even = S(i = 0..8) l[8 - i] low[p + i - 4] + S(i = 0..4) h[4 - i] high[p + i - 2]
    odd  = S(i = 0..8) l[i] low[p + i - 4]     - S(i = 0..4) h[i] high[p + i - 2]

| Depth | `l` | `h` |
| --- | --- | --- |
| 0 | 133, -876, 1390, -3478, 28383, 8507, -1080, -213, 2 | 1904, -6574, 24510, 2966, -27 |
| others | 40, -411, 1245, -4383, 30245, 6484, -257, -208, 13 | 1177, -5085, 24682, 3875, -375 |

Outside the borders the samples are mirrored with the border repeated, and the
high ones change sign at every reflection.

### Filters

A filter goes over what the wavelet makes at depths 2, 1 and 0. It reads the
samples with `s` = 1, 2 and 3 bits less, rounded, and mirrored outside without
repeating the border. The components that a filter looks at are taken before any
filter.

The taps go in pairs. One is this many rows down and columns to the right,
`(0, 1)`, `(0, 2)`, `(0, 3)`, `(1, 0)`, `(2, 0)`, `(3, 0)`, `(1, 1)`, `(1, -1)`,
`(1, 2)`, `(1, -2)`, `(2, 1)`, `(2, -1)`, and the other one is at the opposite
side. `a` and `b` are the differences of the two to the middle. Both are held in
-32768 to 32767, and `a + b` too. Tap `i` multiplies `a + b`, and tap `12 + i`
multiplies `a` and `b` held in `-tau` to `tau`. Three more taps for each of the
`cross` components multiply the second differences along the row, along the
column and along both diagonals together, each held in -32768 to 32767. These
components are the first ones with levels that are not the component itself. The
sample gets the sum plus `128 >> s`, `>> (8 - s)`.

Depths 1 and 2 have a set of taps for every activity, too,
`wvt_filter[depth - 1][min(component, 2)]`. The activity of a sample is how many
of seven limits are not over a sum over the 5 by 5 samples around it, of
`min((|second difference| + 1) >> 1, 1310)` along the row and along the column.
`tau` and the limits are `(p * c + 2^45) >> 46`, with these `c`.

| Depth | `tau` | Limits |
| --- | --- | --- |
| 0 | 1048576 | 7699183, 19920874, 39321600, 70118332, 119005097, 196608000, 319794929 |
| 1 | 1084898 | 7965881, 20610929, 40683692, 72547216, 123127408, 203418458, 330872556 |
| 2 | 988272 | 7256397, 18775210, 37060184, 66085773, 112161022, 185300922, 301403276 |

## Samples to pixels

Band `b` is the sum of `G[c][b]` times component `c`, plus 2^13 and `>> 14`,
plus `mean << (7 + max(4 - (si >> 10), 0))`, plus the prediction times `2^down`,
or rounded when `down` is negative. Then the bands are shifted back. The pixel
is the result, rounded and `>> down`, or `<< -down`, and held in `lo` to `hi`.

### Shift

It undoes what the encoder did to match the clouds of the bands, first down the
columns and then along the rows. For a band with a shift `d` along an axis and a
largest height `top` in the tile, neither 0, there are
`k = max((|d| * top + 103) / 104, 1)` passes with
`s = (|d| * 512 / k + 1) >> 1`, with the sign of `d`. A pass goes from the
sample before the last to the second one,
`x[p] += (a * (x[p - 1] - x[p + 1]) + 2^14) >> 15`, so `x[p + 1]` already has
its new value. The first and the last sample stay.

`a` comes from the height `v` at `p`. `w = 2 * t(v, s)`, `u = t(w, w)` and
`a = u - w - t(u, w) + t(u, u)`, with `t(a, b) = (a * b + 2^14) >> 15`. Heights
stand at the centers of their blocks with lines between them, constant outside.
At pixel `i` the line is at `q = 2 * i - 63` of 128 for each block, held in the
centers. `v` adds the products of both lines, which are in 2^-14, at `p` and at
`p + 1`, held in the tile, and takes `>> 3`, so it is in 2^-12. The first and
last twelve samples fade, `v = (v * f + 2^14) >> 15`, with `f` from the border
0, 645, 2427, 5120, 8495, 12326, 16384, 20442, 24273, 27648, 30341, 32123.

### Prediction

The references go group by group, each with its planes in order. On the grid of
the tile, a reference is a triangle filter of its pixels, mirrored outside with
the border repeated, as often as it takes. `r` is `repeat` here divided by the
one of its group `k`. The center of the first pixel of the tile, in halves of
the pixels of the reference, is `floor((C - C_k) / repeat_k) + 2 * r * start`,
with `C` and `C_k` as in the codec header and `start` the first row or column of
the tile, and every pixel moves it by `2 * r`. Pixel `i` of the reference has
the weight `2 * r - |2 * i - center|` when it is over 0. The value is the sum of
the pixels times their weights in both axes, plus `2 * r^4`, `/ (4 * r^4)`.

The prediction of a band is the sum of its weights times the window of these
values around the pixel in every reference, plus 2^8 and `>> 9`. A window at the
border of the tile takes values from beyond it. The padding has no prediction of
its own. Below the last row of the tile it repeats the one of that row, and
right of the last column the one of that column.

## Output

One numeric stream with all the values of the tensor, 2 bytes each.
