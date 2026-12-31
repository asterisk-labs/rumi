# tools/sync_chains.py copies this file from GeoZL. Change it there.

# The numbers of rumi_geozl_kind.
.kinds <- c(
  structure(0:13, names = c(
    "Nodata", "QuantLinear", "QuantLog", "QuantSqrt", "Delta", "Planar", "Med",
    "Average", "WpStatic", "Categorical", "Sparse", "Pfor", "Lanes", "Wavelet")),
  structure(100:118, names = paste0("openzl.", c(
    "Zigzag", "DeltaInt", "DivideBy", "RangePack", "TransposeSplit",
    "TokenizeNumeric", "Float16Deconstruct", "BFloat16Deconstruct",
    "Float32Deconstruct", "Entropy", "Huffman", "Fse", "Zstd", "FieldLz",
    "Bitpack", "Flatpack", "Constant", "Compress", "Store")))
)

.codec <- function(name, ...)
  structure(list(name = name, ...), class = c("rumi_geozl_codec", "geozl_codec"))

# The function that makes a codec.
.maker <- function(name) {
  short <- sub("openzl.", "", name, fixed = TRUE)
  if (short == name) get(name) else openzl[[short]]
}

# `bit64` stores each `integer64` value in a double's bytes.
# It reserves the smallest `integer64` value for `NA`.
.plain <- function(value, name) {
  if (!inherits(value, "integer64"))
    return(value)
  .rumi_call(rumi_r_integer64, value, name)
}

.number <- function(value, name) {
  value <- .plain(value, name)
  if (!is.numeric(value) || length(value) != 1L)
    stop(sprintf("`%s` must be a single number", name), call. = FALSE)
  as.double(value)
}

.whole <- function(value, name, from = 1, to = .Machine$integer.max) {
  value <- .plain(value, name)
  if (!is.numeric(value) || length(value) != 1L || is.na(value) ||
      value < from || value > to || value != floor(value))
    stop(sprintf("`%s` must be a whole number from %.0f to %.0f", name, from,
                 to), call. = FALSE)
  as.double(value)
}

# NA stands for NaN, the hole of a float raster.
.nodata <- function(value) {
  value <- .plain(value, "nodata")
  if (length(value) == 1L && is.na(value)) NaN else .number(value, "nodata")
}

# The fraction that a text such as "1%" stands for.
.percent <- function(text) {
  number <- if (is.character(text) && length(text) == 1L && grepl("%$", text))
    suppressWarnings(as.numeric(sub("%$", "", text)))
  if (is.null(number) || is.na(number))
    stop("`max_error` is a percentage of each sample, such as \"1%\"",
         call. = FALSE)
  number / 100
}

# Where the groups that predict one are in the list. Their bands tell them apart.
.places <- function(some, groups) {
  bands <- lapply(groups, `[[`, "bands")
  places <- vapply(some, function(group) {
    if (!inherits(group, "geozl_group"))
      return(group)
    place <- Position(function(b) identical(b, group$bands), bands)
    if (is.na(place))
      stop("`predicted_by` has a group that is not in the list", call. = FALSE)
    as.double(place)
  }, 0)
  sort(unique(places))
}

# The groups of a satellite, from the table of the C library.
.product <- function(name, rmse) {
  found <- .rumi_call(rumi_r_geozl_product, name, .number(rmse, "rmse"))
  Wavelet(lapply(seq_len(ncol(found)), function(k) {
    g <- found[, k]
    Group(g[1 + seq_len(g[[1L]])] + 1, rmse = g[[11L]],
          predicted_by = which(bitwAnd(g[[10L]], 2^(0:7)) != 0))
  }))
}

#' Chain codecs to compress a tile
#'
#' A chain is a list of codecs. [rumi_geozl_compress()] runs a tile through them in
#' the order they are written, and the last one stores it.
#'
#' Neighbouring pixels are alike, so most chains first subtract from each sample
#' a guess made with its neighbours. What is left are small numbers, and the end
#' of the chain stores them in few bits. `geozl_profile()` in the geozl
#' package tries the usual chains on a tile.
#'
#' These codecs read the values of the tile. `Nodata()` goes first, and a
#' quantizer goes first or right after it.
#'
#' * `Nodata(-9999)` keeps the samples with this value apart from the others, and
#'   they come back exactly. `Nodata()` does it with the NaN of a float raster.
#' * `QuantLinear(2)` rounds each sample to within 2 of its value.
#' * `QuantLog("1%")` rounds each sample to within 1% of its value.
#' * `QuantSqrt(1, a = 4, b = 1)` rounds each sample `x` to within
#'   `1 * sqrt(4 + 1 * x)`, the noise of a sensor that counts photons. Without
#'   `a` and `b` every tile gets its own.
#'
#' These make the samples smaller or more alike. They take any order and can
#' repeat.
#'
#' * `Delta()` subtracts the previous sample along `axis`.
#' * `Planar()` subtracts `left + above - above left`. Above is the previous row,
#'   or the previous band with `axis = 3`.
#' * `Med()` subtracts the median of left, above and `left + above - above left`,
#'   as JPEG-LS does.
#' * `Average()` subtracts the mean of left and above.
#' * `WpStatic()` subtracts left plus a weighted sum of four samples above, with
#'   weights fitted to each tile.
#'
#' They leave signed differences, so `openzl$Zigzag()` usually goes after them.
#'
#' These end a chain.
#'
#' * `Categorical()` is for classes and masks of 1 or 2 bytes. It works as
#'   `openzl$FieldLz()` when one value fills almost all of the tile and as
#'   `openzl$Entropy()` otherwise.
#' * `Sparse()` is for tiles where one value fills most of the samples. It stores
#'   the other values and the distances between them.
#' * `Pfor()` packs the samples in as few bits as most of them need, and decodes
#'   fast. The name is short for patched frame of reference.
#' * `Lanes()` is entropy coding that a GPU can decode. Each byte of the sample is
#'   a lane with its own codes. On a CPU it also decodes faster than
#'   `openzl$Entropy()`, for a slightly larger frame.
#' * `Wavelet()` stores a uint16 or int16 satellite image with all its bands and
#'   an error that you choose. It takes a list of `Group()`, each with up to 8
#'   bands that look alike and have pixels of the same size, and a group can
#'   predict the ones after it. It reads the values of the tile, so only `Nodata()`
#'   can go before it. A sample of 0 has no data in uint16, and one of -32768 in
#'   int16. `Nodata(v)` names another value.
#' * `EcL1C(rmse = 20)`, `EcL2A(rmse = 20)`, `EcLandsatL1(rmse = 20)` and
#'   `EcLandsatL2(rmse = 20)` are the `Wavelet()` of the 13 bands of Sentinel-2
#'   L1C, the 12 of Sentinel-2 L2A, the 11 of Landsat 8 and 9 Level 1 and the 8
#'   of their Level 2.
#'
#' A chain also takes codecs of OpenZL, the library under GeoZL. They are in
#' [openzl], such as `openzl$Zigzag()` and `openzl$Entropy()`.
#'
#' @param ... The codecs, in order.
#' @param value The value of the samples without data. `NA` is the same as NaN.
#' @param max_error The largest error of a sample. It is a text such as `"1%"`
#'   in `QuantLog()` and a number in the other two.
#' @param a,b The noise of the sensor, whose variance at a value `x` is
#'   `a + b * x`.
#' @param axis The dimension to look back along. In an array shaped
#'   `(columns, rows, bands)` 1 is the pixel before in the row, 2 is the row above
#'   and 3 is the previous band.
#' @param rmse The largest root mean square error, in units of the samples. It is
#'   measured over many samples of bands that look alike, so a single one can be
#'   further off.
#' @param groups A `Group()` or a list of up to 8. Every band of the tile goes in
#'   one.
#' @param bands The places of the bands of a group in the tile, counted from 1.
#' @param predicted_by The groups that predict this one, or their places in the
#'   list, counted from 1. They go before it, and have at most 16 bands in all.
#' @return `rumi_geozl_chain()` returns a `rumi_geozl_chain`, a list of codecs, and the
#'   others return a codec. Both are plain data and print as the code that builds
#'   them. One chain serves tiles of different shapes and types.
#' @examples
#' chain <- rumi_geozl_chain(Planar(), openzl$Zigzag(), Pfor())
#' chain
#'
#' # Lossy, with each pixel predicted from the previous band.
#' rumi_geozl_chain(QuantLinear(2), Planar(axis = 3), openzl$Zigzag(), Pfor())
#'
#' # The seven bands of a satellite that has no codec of its own.
#' fine <- Group(1:2, rmse = 20)
#' coarse <- Group(3:7, rmse = 20, predicted_by = list(fine))
#' rumi_geozl_chain(Wavelet(list(fine, coarse)))
#' @export
rumi_geozl_chain <- function(...) {
  chain <- structure(unname(list(...)), class = c("rumi_geozl_chain", "geozl_chain"))
  for (codec in chain)
    if (!inherits(codec, "geozl_codec"))
      stop(sprintf("a chain takes codecs, such as Planar(), not a %s",
                   class(codec)[[1L]]), call. = FALSE)
  .rumi_call(rumi_r_geozl_chain_check, .fields(chain))
  chain
}

#' @rdname rumi_geozl_chain
#' @export
Nodata <- function(value = NaN) .codec("Nodata", value = .nodata(value))

#' @rdname rumi_geozl_chain
#' @export
QuantLinear <- function(max_error)
  .codec("QuantLinear", max_error = .number(max_error, "max_error"))

#' @rdname rumi_geozl_chain
#' @export
QuantLog <- function(max_error) {
  .percent(max_error)
  .codec("QuantLog", max_error = max_error)
}

#' @rdname rumi_geozl_chain
#' @export
QuantSqrt <- function(max_error, a = NULL, b = NULL) {
  max_error <- .number(max_error, "max_error")
  if (is.null(a) != is.null(b))
    stop("QuantSqrt takes both `a` and `b`, or neither", call. = FALSE)
  if (!is.null(b)) {
    a <- .number(a, "a")
    b <- .number(b, "b")
    # C fits the noise when both are 0.
    if (identical(b, 0))
      stop("`b` must be a positive number", call. = FALSE)
  }
  .codec("QuantSqrt", max_error = max_error, a = a, b = b)
}

#' @rdname rumi_geozl_chain
#' @export
Delta <- function(axis = 1) .codec("Delta", axis = .whole(axis, "axis"))

#' @rdname rumi_geozl_chain
#' @export
Planar <- function(axis = 2) .codec("Planar", axis = .whole(axis, "axis"))

#' @rdname rumi_geozl_chain
#' @export
Med <- function(axis = 2) .codec("Med", axis = .whole(axis, "axis"))

#' @rdname rumi_geozl_chain
#' @export
Average <- function(axis = 2) .codec("Average", axis = .whole(axis, "axis"))

#' @rdname rumi_geozl_chain
#' @export
WpStatic <- function(axis = 2) .codec("WpStatic", axis = .whole(axis, "axis"))

#' @rdname rumi_geozl_chain
#' @export
Categorical <- function() .codec("Categorical")

#' @rdname rumi_geozl_chain
#' @export
Sparse <- function() .codec("Sparse")

#' @rdname rumi_geozl_chain
#' @export
Pfor <- function() .codec("Pfor")

#' @rdname rumi_geozl_chain
#' @export
Lanes <- function() .codec("Lanes")

#' @rdname rumi_geozl_chain
#' @export
Group <- function(bands, rmse, predicted_by = NULL) {
  if (length(bands) > 8L)
    stop(sprintf("a group takes 1 to 8 bands, not %d", length(bands)),
         call. = FALSE)
  if (inherits(predicted_by, "geozl_group"))
    predicted_by <- list(predicted_by)
  structure(list(
    bands = vapply(bands, .whole, 0, "bands", to = 64),
    rmse = .number(rmse, "rmse"),
    predicted_by = lapply(predicted_by, function(group)
      if (inherits(group, "geozl_group")) group else
        .whole(group, "predicted_by", to = 8))
  ), class = c("rumi_geozl_group", "geozl_group"))
}

# c() would mix the fields of the groups in one list.
#' @export
c.rumi_geozl_group <- function(...) list(...)

#' @rdname rumi_geozl_chain
#' @export
Wavelet <- function(groups) {
  if (inherits(groups, "geozl_group"))
    groups <- list(groups)
  if (!is.list(groups) || !all(vapply(groups, inherits, NA, "geozl_group")))
    stop("Wavelet takes a list of groups, such as list(Group(1, rmse = 20))",
         call. = FALSE)
  .codec("Wavelet", groups = lapply(groups, function(group) {
    group$predicted_by <- .places(group$predicted_by, groups)
    group
  }))
}

#' @rdname rumi_geozl_chain
#' @export
EcL1C <- function(rmse) .product("EcL1C", rmse)

#' @rdname rumi_geozl_chain
#' @export
EcL2A <- function(rmse) .product("EcL2A", rmse)

#' @rdname rumi_geozl_chain
#' @export
EcLandsatL1 <- function(rmse) .product("EcLandsatL1", rmse)

#' @rdname rumi_geozl_chain
#' @export
EcLandsatL2 <- function(rmse) .product("EcLandsatL2", rmse)

# An argument as code. A number gets the digits that it needs to read back the
# same.
.argument <- function(value) {
  if (is.list(value))
    return(sprintf("list(%s)", paste(vapply(value, format, ""), collapse = ", ")))
  if (length(value) != 1L)
    return(sprintf("c(%s)", paste(vapply(value, .argument, ""), collapse = ", ")))
  if (is.character(value))
    return(dQuote(value, FALSE))
  if (is.logical(value))
    return(format(value))
  for (digits in 15:17) {
    text <- format(value, digits = digits)
    if (identical(as.numeric(text), value))
      break
  }
  text
}

#' @export
format.rumi_geozl_codec <- function(x, ...) {
  defaults <- formals(.maker(x$name))
  args <- character()
  for (name in names(x)[-1L]) {
    if (identical(x[[name]], defaults[[name]]))
      next
    text <- .argument(x[[name]])
    # The first argument of these goes without its name.
    if (!name %in% c("value", "max_error", "groups"))
      text <- paste(name, "=", text)
    args <- c(args, text)
  }
  sprintf("%s(%s)", sub("openzl.", "openzl$", x$name, fixed = TRUE),
          paste(args, collapse = ", "))
}

#' @export
format.rumi_geozl_group <- function(x, ...) {
  others <- if (length(x$predicted_by))
    paste(", predicted_by =", .argument(x$predicted_by))
  sprintf("Group(%s, rmse = %s%s)", .argument(x$bands), .argument(x$rmse),
          if (is.null(others)) "" else others)
}

#' @export
print.rumi_geozl_codec <- function(x, ...) {
  cat(format(x), "\n", sep = "")
  invisible(x)
}

#' @export
format.rumi_geozl_chain <- function(x, ...)
  sprintf("rumi_geozl_chain(%s)", paste(vapply(x, format, ""), collapse = ", "))

#' @export
print.rumi_geozl_chain <- print.rumi_geozl_codec

#' @export
print.rumi_geozl_group <- print.rumi_geozl_codec

# The numbers of each rumi_geozl_codec, and those of the groups of
# Wavelet after them. The value of Nodata goes as a number, because its bits
# depend on the dtype.
.fields <- function(codecs) lapply(codecs, function(codec) {
  # $a would find axis.
  field <- function(name) if (is.null(codec[[name]])) 0 else codec[[name]]
  error <- field("max_error")
  if (is.character(error))
    error <- .percent(error)
  c(.kinds[[codec$name]], -field("axis"), error, field("a"), field("b"),
    field("value"), field("divisor"), field("compression_level"), field("sort"),
    unlist(lapply(codec[["groups"]], function(group)
      c(length(group$bands), c(group$bands, rep(1, 8))[1:8] - 1,
        sum(2^(group$predicted_by - 1)), group$rmse))))
})
