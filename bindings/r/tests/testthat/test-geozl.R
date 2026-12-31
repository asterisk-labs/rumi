library(rumi)

# The rasters tools/make_binding_fixture.py compresses with the GeoZL Python
# package, rebuilt by the same formulas in R's (x, y, band) order.
grid <- function(nx, ny, nb = 1L) {
  expand.grid(x = seq_len(nx) - 1, y = seq_len(ny) - 1, b = seq_len(nb) - 1)
}

counts <- local({
  g <- grid(40, 48, 3)
  array(200 + g$b * 977 + g$y * 31 + g$x * 17 +
          (g$x * 7919 + g$y * 104729 + g$b * 31) %% 97, c(40, 48, 3))
})
reflectance <- local({
  g <- grid(40, 48)
  matrix(((g$y * 131 + g$x * 71) %% 1000) / 4000 + 0.1, 40, 48)
})
holes <- local({
  g <- grid(40, 48)
  x <- reflectance
  x[(g$y * 40 + g$x) %% 97 == 0] <- NaN
  x
})
radiance <- local({
  g <- grid(128, 128)
  matrix(50 + 4000 * (g$x + g$y) / 254 + (g$x * 7919 + g$y * 104729) %% 61,
         128, 128)
})
# Exercises float16 ties, subnormals and NaNs.
half <- local({
  g <- grid(40, 48)
  v <- ifelse(g$y == 0, 2048 + g$x %% 8,
              ifelse(g$y == 1, (g$x - 20) / 3 * 2^-14,
                     ((g$y * 131 + g$x * 71) %% 1000) / 7 - 60))
  v[(g$y * 40 + g$x) %% 89 == 0] <- NaN
  matrix(v, 40, 48)
})
# int64 samples below 2^53, with the most negative int64 as the sentinel.
wide <- local({
  g <- grid(40, 48)
  v <- (g$x * 7919 + g$y * 104729) %% 1000 * 1e12 - 5e14
  v[(g$y * 40 + g$x) %% 83 == 0] <- -2^63
  matrix(v, 40, 48)
})

# The usual chain, after the codecs given.
predicted <- function(..., last = openzl$Zstd())
  rumi_geozl_chain(..., Planar(), openzl$Zigzag(), last)

cases <- list(
  lossless = list(counts, predicted(), "uint16"),
  bands = list(counts, rumi_geozl_chain(
    Delta(axis = 3), Med(), openzl$Zigzag(), openzl$TransposeSplit(),
    openzl$Entropy()), "uint16"),
  linear = list(counts, predicted(QuantLinear(3), last = Pfor()), "uint16"),
  `linear-float` = list(reflectance, predicted(QuantLinear(0.01)), "float32"),
  log = list(reflectance, predicted(QuantLog("1%")), "float32"),
  sqrt = list(radiance, predicted(QuantSqrt(0.5, a = 25, b = 2)), "float32"),
  sentinel = list(counts, predicted(Nodata(200)), "uint16"),
  nan = list(holes, predicted(Nodata()), "float32"),
  half = list(half, predicted(Nodata()), "float16"),
  int64 = list(wide, predicted(Nodata(-2^63)), "int64")
)

test_that("frames match the GeoZL Python package", {
  for (name in names(cases)) {
    case <- cases[[name]]
    expected <- readBin(testthat::test_path("fixtures", paste0("geozl-", name, ".frame")),
                        "raw", n = 1e6)
    expect_identical(rumi_geozl_compress(case[[1]], case[[2]], case[[3]]), expected,
                     label = name)
  }
})

# An (x, y, band) array written to a file and read from it.
read_back <- function(x, pattern, chain, dtype) {
  frames <- rumi_frames(x, pattern, tile_size = 16, dtype = dtype)
  frames$compressed <- lapply(frames$data, rumi_geozl_compress, chain)
  path <- tempfile(fileext = ".rumi")
  on.exit(unlink(path))
  header <- rumi_write(path, frames, bands = paste0("B", seq_len(dim(x)[[3L]])),
                       time = "2026-01-01")
  array(rumi_read(path, header), dim(x))
}

test_that("compressed frames write and read back", {
  bands_together <- "b (row h) (col w) -> row col (b h w)"
  expect_equal(read_back(counts, bands_together, predicted(last = Pfor()), "uint16"),
               counts)
  image <- array(reflectance, c(40, 48, 1))
  back <- read_back(image, "b (row h) (col w) -> row col b (h w)",
                    predicted(QuantLinear(0.01)), "float32")
  expect_lte(max(abs(back - image)), 0.01 + 1e-7)

  # A satellite codec takes all its bands in one frame, and its rmse is that of a
  # band.
  g <- grid(40, 48, 12)
  scene <- array(200 + g$b * 40 + 9 * g$x + 5 * g$y, c(40, 48, 12))
  back <- read_back(scene, bands_together, rumi_geozl_chain(EcL2A(rmse = 20)), "uint16")
  expect_lte(max(apply((back - scene)^2, 3, mean)), 20^2)
})

test_that("a frame compresses as the dtype rumi_frames() gave it", {
  frames <- rumi_frames(counts, "b (row h) (col w) -> row col (b h w)",
                        tile_size = 16, dtype = "uint16")
  tile <- frames$data[[1]]
  expected <- rumi_geozl_compress(array(tile, dim(tile)), predicted(), "uint16")
  expect_identical(rumi_geozl_compress(tile, predicted()), expected)
  expect_identical(rumi_geozl_compress(tile, predicted(), "UInt16"), expected)
  expect_error(rumi_geozl_compress(tile, predicted(), "int32"),
               "not the one rumi_frames\\(\\) gave this frame")
})

test_that("a tile is a vector or an array of any of R's types", {
  chain <- predicted()
  bytes <- writeBin(as.integer(counts), raw(), size = 2, endian = "little")
  expected <- rumi_geozl_compress(counts, chain, "uint16")
  integers <- array(as.integer(counts), dim(counts))
  expect_identical(rumi_geozl_compress(integers, chain, "INT2U"), expected)
  expect_identical(rumi_geozl_compress(array(bytes, c(2, dim(counts))), chain, "uint16"),
                   expected)
  row <- rumi_geozl_chain(Delta(), openzl$Zigzag(), Pfor())
  expect_identical(rumi_geozl_compress(bytes, row, "uint16"),
                   rumi_geozl_compress(as.vector(counts), row, "uint16"))
  expect_type(rumi_geozl_compress(matrix(TRUE, 4, 4), chain), "raw")
  expect_type(rumi_geozl_compress(matrix(raw(), 8, 0), chain), "raw")
  # NA takes the value of Nodata, or NaN in a float tile.
  expect_identical(
    rumi_geozl_compress(matrix(c(1, NA, 3, 4), 2), predicted(Nodata(-1)), "int16"),
    rumi_geozl_compress(matrix(c(1, -1, 3, 4), 2), predicted(Nodata(-1)), "int16"))
  expect_identical(rumi_geozl_compress(matrix(c(1, NA, 3, 4), 2), chain, "float32"),
                   rumi_geozl_compress(matrix(c(1, NaN, 3, 4), 2), chain, "float32"))
})

test_that("a bit64 integer64 keeps every digit", {
  # 2^53 + 1, that no double holds, and -2.
  bytes <- as.raw(c(1, 0, 0, 0, 0, 0, 0x20, 0, 0xfe, rep(0xff, 7)))
  x <- structure(readBin(bytes, "double", 2, endian = "little"), class = "integer64")
  chain <- rumi_geozl_chain(openzl$Zstd())
  expected <- rumi_geozl_compress(bytes, chain, "int64")
  expect_identical(rumi_geozl_compress(x, chain), expected)
  frames <- rumi_frames(structure(x, dim = c(2L, 1L, 1L)),
                        "b (row h) (col w) -> row col b (h w)")
  expect_identical(frames$dtype, "int64")
  expect_identical(rumi_geozl_compress(frames$data[[1]], chain), expected)
})

test_that("Nodata accepts exact integer64 values", {
  int64 <- function(...) structure(readBin(as.raw(c(...)), "double", endian = "little"),
                                   class = "integer64")
  expect_identical(Nodata(int64(0x0f, 0x27, 0, 0, 0, 0, 0, 0)), Nodata(9999))
  # The bytes of -9999 are a NaN.
  expect_identical(Nodata(int64(0xf1, 0xd8, rep(0xff, 6))), Nodata(-9999))
  expect_identical(Nodata(int64(rep(0, 7), 0x80)), Nodata())
  # 2^53 + 1 and the largest one.
  expect_error(Nodata(int64(1, 0, 0, 0, 0, 0, 0x20, 0)), "more digits than a double")
  expect_error(Nodata(int64(rep(0xff, 7), 0x7f)), "more digits than a double")
})

test_that("a chain is plain data and prints as the code that builds it", {
  chain <- rumi_geozl_chain(Nodata(NA), Planar(axis = 2), openzl$Zigzag(), Pfor())
  expect_identical(chain, rumi_geozl_chain(Nodata(), Planar(), openzl$Zigzag(), Pfor()))
  expect_output(print(chain),
                "rumi_geozl_chain(Nodata(), Planar(), openzl$Zigzag(), Pfor())", fixed = TRUE)
  expect_identical(eval(parse(text = format(chain))), chain)
  saved <- unserialize(serialize(chain, NULL))
  expect_identical(rumi_geozl_compress(holes, saved), rumi_geozl_compress(holes, chain))

  first <- Group(c(2, 3, 4, 8), rmse = 20)
  second <- Group(c(5, 6, 7, 9, 11, 12), rmse = 20, predicted_by = first)
  third <- Group(c(1, 10), rmse = 20, predicted_by = c(first, second))
  expect_identical(EcL2A(rmse = 20), Wavelet(list(first, second, third)))
})

# The condition an expression raises, or NULL.
refusal <- function(expr) tryCatch({
  expr
  NULL
}, error = identity)

# An expected refusal and its text. The promise runs inside refusal().
case <- function(expr, message) list(refusal(expr), message)

# The texts are the geozl R package's, with Rumi's names for the calls.
test_that("a bad argument is a plain error without a call", {
  frame <- function(x, ..., dtype = NULL)
    rumi_geozl_compress(x, rumi_geozl_chain(..., openzl$Zstd()), dtype)
  cases <- list(
    case(rumi_geozl_chain(), "the chain has no codecs"),
    case(rumi_geozl_chain("planar>zigzag>zstd"),
         "a chain takes codecs, such as Planar(), not a character"),
    case(rumi_geozl_chain(Pfor(), openzl$Zstd()),
         "Pfor ends a chain, and nothing goes after it"),
    case(EcL2A("20"), "`rmse` must be a single number"),
    case(rumi_geozl_compress(counts, "planar>zigzag>zstd"),
         "`chain` must come from rumi_geozl_chain()"),
    case(frame(counts, dtype = 16L), "`dtype` must be a single string"),
    case(frame(1:9, Planar()),
         paste("GeoZL compress failed: Planar works along an axis that a tile of 1",
               "axis does not have. Reshape the tile or change the axis (ZL error code 30)")),
    case(frame(counts, Nodata(), dtype = "uint16"),
         "a uint16 tile has no NaN, so nodata needs a value"),
    case(frame(counts, Nodata(70000), dtype = "uint16"), "nodata 70000 does not fit uint16"),
    case(frame(counts, Nodata(0.5), dtype = "int16"), "nodata 0.5 does not fit int16"),
    case(frame(counts, Nodata(1e39), dtype = "float32"),
         sprintf("nodata %.17g does not fit float32", 1e39)),
    case(frame(half, Nodata(0), dtype = "float16"),
         "a half float carries no sentinel, NaN still works on one"),
    case(frame(c(TRUE, FALSE), Nodata(1)), "Nodata does not take samples of dtype bool"),
    case(frame(as.raw(1:4), QuantLinear(1), dtype = "bfloat16"),
         "QuantLinear does not take samples of dtype bfloat16"),
    case(frame(as.raw(1:32), dtype = "complex128"),
         paste("dtype complex128 is 16 bytes per element, an OpenZL numeric stream is",
               "1, 2, 4 or 8")),
    case(frame(as.raw(0:2), dtype = "bool"), "a bool tile holds a byte other than 0 or 1"),
    case(frame(c(1, 70000), dtype = "uint16"), "value 70000 at position 2 does not fit uint16"),
    case(frame(c(1, 2.5), dtype = "int32"), "value 2.5 at position 2 does not fit int32"),
    case(frame(c(1, 1e39), dtype = "float32"),
         sprintf("value %.17g at position 2 is outside the float32 range", 1e39)),
    case(frame(c(1, 65520), dtype = "float16"),
         "value 65520 at position 2 is outside the float16 range"),
    case(frame(c(1, NA), dtype = "int16"),
         paste("`x` has NA at position 2, which int16 cannot hold. Put Nodata(value) in",
               "the chain")),
    case(frame(c(TRUE, NA)), "`x` has NA at position 2, which bool cannot hold"),
    case(frame(as.raw(1:3), dtype = "uint16"),
         "a raw vector of uint16 samples needs a length divisible by 2"),
    case(frame(matrix(as.raw(1:12), 3), dtype = "uint16"),
         paste("a raw array of uint16 needs 2 as its first dimension, the bytes of a",
               "sample")),
    case(frame(c(1i, 2i)),
         "`x` must be a double, integer, logical or raw vector, not complex")
  )
  for (case in cases) {
    e <- case[[1]]
    expect_s3_class(e, "simpleError")
    expect_false(inherits(e, "rumi_error"), label = case[[2]])
    expect_identical(conditionMessage(e), case[[2]])
    expect_null(conditionCall(e), label = case[[2]])
  }
  expect_error(frame(counts, dtype = "uint12"), paste0(
    "^unknown dtype \"uint12\"; use one of uint8, .*, or terra's \\(\"INT2U\"\\) ",
    "or GDAL's \\(\"UInt16\"\\) names$"))
  expect_error(frame(c(1, Inf), QuantLinear(1)), "has an infinity")
})

test_that("the ends of each type compress", {
  chain <- rumi_geozl_chain(openzl$Zstd())
  # -3.4028235e+38 rounds to the lowest float32.
  for (case in list(list(c(65504, -65504), "float16"), list(-3.4028235e+38, "float32"),
                    list(c(-2^63, 0), "int64"), list(2^64 - 2048, "uint64")))
    expect_type(rumi_geozl_compress(case[[1]], chain, case[[2]]), "raw")
  expect_error(rumi_geozl_compress(2^63, chain, "int64"), "does not fit int64")
  expect_error(rumi_geozl_compress(2^64, chain, "uint64"), "does not fit uint64")
  expect_error(rumi_geozl_compress(-1, chain, "uint64"), "does not fit uint64")
})
