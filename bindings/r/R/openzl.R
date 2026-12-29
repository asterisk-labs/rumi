# tools/sync_chains.py copies this file from GeoZL. Change it there.

.level <- function(value) {
  if (is.null(value))
    return(NULL)
  level <- .whole(value, "compression_level", -.Machine$integer.max)
  if (level != 0) level
}

#' The codecs of OpenZL that fit in a chain
#'
#' GeoZL is built on OpenZL, and a [rumi_geozl_chain()] takes these codecs of it too.
#' They have the names of OpenZL's Python package.
#'
#' These make the samples smaller or more alike. They take any order and can
#' repeat.
#'
#' * `openzl$Zigzag()` stores the signed differences of a predictor as small
#'   unsigned numbers. 0, -1, 1, -2 and 2 become 0, 1, 2, 3 and 4. A chain
#'   without it works too, but small negative differences look like large numbers
#'   there, and the frame is usually larger.
#' * `openzl$DeltaInt()` subtracts the previous sample, with the tile as a
#'   single row. [Delta()] starts again in every row and can take another
#'   dimension.
#' * `openzl$DivideBy()` divides every sample by `divisor`, which has to divide
#'   them all. Without one it takes the greatest that divides every sample of
#'   the tile. It reads signed samples as unsigned numbers, so it refuses
#'   negative multiples of `divisor` unless that is a power of two.
#' * `openzl$RangePack()` subtracts the smallest sample and keeps the bytes that
#'   the largest one needs.
#' * `openzl$TransposeSplit()` puts the first byte of every sample together,
#'   then the second, and so on. It does not swap the dimensions of the tile.
#' * `openzl$TokenizeNumeric()` replaces each value by its position in a table
#'   of the tile's values. It suits tiles with few distinct ones. `sort = TRUE`
#'   sorts the table, so close values have nearby positions for a predictor
#'   after it.
#' * `openzl$Float16Deconstruct()` takes the exponent of each float16 apart from
#'   its sign and its fraction. The chain goes on with the exponents, and OpenZL
#'   compresses the rest. `openzl$BFloat16Deconstruct()` and
#'   `openzl$Float32Deconstruct()` do it for bfloat16 and float32.
#'
#' These end a chain.
#'
#' * `openzl$Entropy()` gives short codes to the frequent samples, of 1 or 2
#'   bytes. OpenZL chooses `openzl$Huffman()` or `openzl$Fse()` for each tile.
#'   Wider samples need `openzl$TransposeSplit()` before it.
#' * `openzl$Huffman()` uses Huffman codes, for samples of 1 or 2 bytes.
#' * `openzl$Fse()` uses finite state entropy codes, one for each byte.
#' * `openzl$Zstd()` is Zstandard. Samples of 2 bytes or more usually do better
#'   with `openzl$TransposeSplit()` before it. A higher `compression_level` takes
#'   longer to write a smaller frame.
#' * `openzl$FieldLz()` is an LZ that looks for repeated samples, not bytes. Its
#'   `compression_level` is as in `openzl$Zstd()`.
#' * `openzl$Bitpack()` takes as many bits for every sample as the largest one
#'   needs.
#' * `openzl$Flatpack()` is for few different bytes, each stored as its position
#'   in a table.
#' * `openzl$Constant()` is for samples that are all the same, which are stored
#'   once.
#' * `openzl$Compress()` uses the codecs that OpenZL chooses for each tile.
#' * `openzl$Store()` keeps the samples as they are.
#'
#' @format A list of functions. Each one returns a codec for [rumi_geozl_chain()].
#' @examples
#' rumi_geozl_chain(Planar(), openzl$Zigzag(), openzl$Entropy())
#'
#' rumi_geozl_chain(openzl$TransposeSplit(), openzl$Zstd(compression_level = 19))
#' @docType data
#' @keywords datasets
#' @export
openzl <- list(
  Zigzag = function() .codec("openzl.Zigzag"),
  DeltaInt = function() .codec("openzl.DeltaInt"),
  DivideBy = function(divisor = NULL) {
    # A double holds every whole number up to this one.
    if (!is.null(divisor))
      divisor <- .whole(divisor, "divisor", to = 2^53)
    .codec("openzl.DivideBy", divisor = divisor)
  },
  RangePack = function() .codec("openzl.RangePack"),
  TransposeSplit = function() .codec("openzl.TransposeSplit"),
  TokenizeNumeric = function(sort = FALSE) {
    if (!isTRUE(sort) && !isFALSE(sort))
      stop("`sort` must be TRUE or FALSE", call. = FALSE)
    .codec("openzl.TokenizeNumeric", sort = sort)
  },
  Float16Deconstruct = function() .codec("openzl.Float16Deconstruct"),
  BFloat16Deconstruct = function() .codec("openzl.BFloat16Deconstruct"),
  Float32Deconstruct = function() .codec("openzl.Float32Deconstruct"),
  Entropy = function() .codec("openzl.Entropy"),
  Huffman = function() .codec("openzl.Huffman"),
  Fse = function() .codec("openzl.Fse"),
  Zstd = function(compression_level = NULL)
    .codec("openzl.Zstd", compression_level = .level(compression_level)),
  FieldLz = function(compression_level = NULL)
    .codec("openzl.FieldLz", compression_level = .level(compression_level)),
  Bitpack = function() .codec("openzl.Bitpack"),
  Flatpack = function() .codec("openzl.Flatpack"),
  Constant = function() .codec("openzl.Constant"),
  Compress = function() .codec("openzl.Compress"),
  Store = function() .codec("openzl.Store")
)
