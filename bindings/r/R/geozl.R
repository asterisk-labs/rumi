# Accept terra and GDAL names for the same storage types.
.aliases <- c(
  INT1U = "uint8", INT2U = "uint16", INT4U = "uint32", INT8U = "uint64",
  INT1S = "int8", INT2S = "int16", INT4S = "int32", INT8S = "int64",
  FLT4S = "float32", FLT8S = "float64",
  Byte = "uint8", UInt16 = "uint16", UInt32 = "uint32", UInt64 = "uint64",
  Int8 = "int8", Int16 = "int16", Int32 = "int32", Int64 = "int64",
  Float16 = "float16", Float32 = "float32", Float64 = "float64"
)

.canonical <- function(name) {
  if (name %in% names(.aliases)) .aliases[[name]] else name
}

# The storage type of a tile. It is the dtype given, or the one R's own type
# implies. A frame from rumi_frames() names the type it is written as, so it
# compresses as that type and refuses another.
.geozl_dtype <- function(dtype, x) {
  framed <- attr(x, "rumi_dtype", exact = TRUE)
  given <- if (is.null(dtype)) framed else dtype
  if (is.null(given))
    given <- switch(typeof(x),
      raw = "uint8", logical = "bool", integer = "int32",
      double = if (inherits(x, "integer64")) "int64" else "float64",
      stop(sprintf("`x` must be a double, integer, logical or raw vector, not %s",
                   typeof(x)), call. = FALSE))
  if (!is.character(given) || length(given) != 1L || is.na(given))
    stop("`dtype` must be a single string", call. = FALSE)
  name <- .canonical(given)
  sizes <- .rumi_call(rumi_r_dtype_sizes)
  if (!name %in% names(sizes))
    stop(sprintf(paste0("unknown dtype \"%s\"; use one of %s, or terra's ",
                        "(\"INT2U\") or GDAL's (\"UInt16\") names"),
                 given, paste(names(sizes), collapse = ", ")),
         call. = FALSE)
  if (!is.null(framed) && !identical(name, .canonical(framed)))
    stop("`dtype` is not the one rumi_frames() gave this frame", call. = FALSE)
  list(name = name, itemsize = sizes[[name]])
}

# A tile as C takes it, its samples as bytes and the dimensions that they fill.
.tile <- function(x, dt, chain) {
  # Only Nodata has a value. When it is NaN, NA and NaN stay as they are.
  nodata <- chain[[1L]]$value
  bytes <- .rumi_call(rumi_r_geozl_pack, x, dt$name,
                      if (!isTRUE(is.nan(nodata))) nodata)
  # Not dim(), which a class can define as it likes and C would believe.
  dims <- attr(x, "dim", exact = TRUE)
  if (length(dims) < 2L) {
    dims <- length(bytes) / dt$itemsize
  } else if (is.raw(x) && dt$itemsize > 1L) {
    if (dims[[1L]] != dt$itemsize)
      stop(sprintf(paste("a raw array of %s needs %d as its first dimension,",
                         "the bytes of a sample"), dt$name, dt$itemsize),
           call. = FALSE)
    dims <- dims[-1L]
  }
  list(bytes = bytes, dims = as.double(dims))
}

#' Compress a tile
#'
#' This is the GeoZL linked into Rumi. It writes the same bytes as the geozl
#' package, which also has `geozl_profile()` and `geozl_decompress()`.
#'
#' The first dimension of `x` runs along a row, as in the frames of
#' [rumi_frames()]. A vector without dimensions is a single row, so it has no row
#' above for [Planar()].
#'
#' Samples are converted to `dtype` first. Integer types refuse values that are
#' not whole or do not fit, and float types round to nearest. `NA` and `NaN` are
#' stored as the value of the [Nodata()] in the chain. Without one a float type
#' stores them as NaN, and an integer type refuses them.
#'
#' A quantizer cuts its grid for each tile. It keeps NaN as NaN, and refuses an
#' infinity that [Nodata()] does not mark.
#'
#' A bad argument stops with a plain error, and so does a tile that the chain
#' cannot take. Any other refusal signals a `rumi_error_<kind>` condition. Every
#' error has a `NULL` call.
#'
#' @param x Tile samples, a double, integer, logical, bit64 `integer64` or raw
#'   vector or array. A raw one holds native samples of `dtype` already. When a
#'   sample has more than one byte they are its first dimension, as in
#'   `c(2, columns, rows)` for uint16.
#' @param chain A chain from [rumi_geozl_chain()].
#' @param dtype Storage type, as [rumi_frames()] takes it. terra's `"INT2U"` and
#'   GDAL's `"UInt16"` names are accepted too. A frame from [rumi_frames()] has
#'   its own dtype and refuses another. For the rest it defaults to `"int32"`
#'   for integer, `"float64"` for double, `"int64"` for bit64 `integer64`,
#'   `"uint8"` for raw and `"bool"` for logical input.
#' @return The frame, as a raw vector, ready for a `compressed` entry of
#'   [rumi_frames()].
#' @examples
#' tile <- outer(1:64, 1:64, function(x, y) 1000 + 3 * x + 2 * y)
#' chain <- rumi_geozl_chain(Planar(), openzl$Zigzag(), Pfor())
#' frame <- rumi_geozl_compress(tile, chain, "uint16")
#' @export
rumi_geozl_compress <- function(x, chain, dtype = NULL) {
  if (!inherits(chain, "geozl_chain"))
    stop("`chain` must come from rumi_geozl_chain()", call. = FALSE)
  dt <- .geozl_dtype(dtype, x)
  tile <- .tile(x, dt, chain)
  .rumi_call(rumi_r_geozl_compress, tile$bytes, tile$dims, dt$name,
             .fields(chain))
}
