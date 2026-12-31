"""rumi.geozl writes the frames the GeoZL package writes, with rumi's codec."""

import inspect
import pickle
from concurrent.futures import ThreadPoolExecutor

import numpy as np
import pytest
import rumi
from _labels import labels
from rumi.geozl import (
    Categorical,
    Lanes,
    Nodata,
    Pfor,
    Planar,
    QuantLinear,
    chain,
    compress,
    openzl,
)

CELL = "b (row h) (col w) -> row col (b h w)"
TILE = "b (row h) (col w) -> row col b (h w)"


def _counts(shape=(3, 48, 40)):
    return np.random.default_rng(7).integers(200, 4000, shape).astype(np.uint16)


def _reflectance():
    rng = np.random.default_rng(8)
    return rng.normal(0.3, 0.05, (48, 40)).astype(np.float32)


def _radiance():
    # QuantSqrt fits its noise curve, so the tile needs a spread of intensities.
    y, x = np.mgrid[0:128, 0:128]
    mean = 50 + 4000 * (x + y) / 254
    noise = np.random.default_rng(9).poisson(mean / 50)
    return (mean + noise).astype(np.float32)


def _holes():
    a = _reflectance()
    a[5, 7] = a[20, 3] = np.nan
    return a


def _half():
    # Exercises float16 ties, subnormals and NaNs.
    y, x = np.indices((48, 40))
    a = np.where(y == 0, 2048 + x % 8,
                 np.where(y == 1, (x - 20) / 3 * 2.0 ** -14,
                          ((y * 131 + x * 71) % 1000) / 7 - 60)).astype(np.float16)
    a[(y * 40 + x) % 89 == 0] = np.nan
    return a


def _wide():
    a = np.random.default_rng(10).integers(-2**62, 2**62, (48, 40), dtype=np.int64)
    a[0, :3] = [2**63 - 1, -2**63 + 1, -2**63]
    a[5::7, 3::5] = -2**63
    return a


def _spectra():
    return (_reflectance() * (1 + 2j)).astype(np.complex64)


def _predicted(m, *first, last=None):
    """Planar, Zigzag and Zstd, or another last codec, after the ones given."""
    return m.chain(*first, m.Planar(), m.openzl.Zigzag(), last or m.openzl.Zstd())


# Every chain comes from the module it is given, rumi.geozl or the geozl package.
CASES = {
    "lossless": (_counts, _predicted),
    "empty": (lambda: _counts((3, 0, 40)), _predicted),
    "previous band": (_counts, lambda m: m.chain(
        m.Delta(axis=0), m.Med(), m.openzl.Zigzag(), m.openzl.TransposeSplit(),
        m.openzl.Entropy())),
    "other predictors": (_counts, lambda m: m.chain(
        m.WpStatic(), m.Average(axis=-1), m.openzl.Zigzag(), m.Lanes())),
    "linear integer": (_counts, lambda m: _predicted(m, m.QuantLinear(3), last=m.Pfor())),
    "linear float": (_reflectance, lambda m: _predicted(m, m.QuantLinear(0.01))),
    "log": (_reflectance, lambda m: _predicted(m, m.QuantLog("1%"))),
    "sqrt": (_radiance, lambda m: _predicted(m, m.QuantSqrt(0.5))),
    "sqrt of a known noise": (_radiance, lambda m: _predicted(m, m.QuantSqrt(0.5, a=25, b=2))),
    "sentinel": (_counts, lambda m: _predicted(m, m.Nodata(200))),
    "lossy sentinel": (_reflectance, lambda m: _predicted(
        m, m.Nodata(-9999.0), m.QuantLinear(0.01))),
    "nan": (_holes, _predicted),
    "nan apart": (_holes, lambda m: _predicted(m, m.Nodata(), m.QuantLinear(0.01))),
    "half": (_half, lambda m: _predicted(m, m.Nodata())),
    "int64 sentinel": (_wide, lambda m: _predicted(m, m.Nodata(-2**63))),
    "bool": (lambda: _counts() > 2000, lambda m: m.chain(m.Categorical())),
    "complex": (_spectra, lambda m: m.chain(
        m.openzl.TransposeSplit(), m.openzl.Zstd(compression_level=9))),
    "satellite": (lambda: _counts((12, 64, 48)), lambda m: m.chain(m.EcL2A(rmse=20))),
    "groups": (_counts, lambda m: m.chain(m.Wavelet([
        m.Group([0, 2], rmse=4), m.Group([1], rmse=0.5, predicted_by=[0])]))),
    "fields of openzl": (_counts, lambda m: m.chain(
        m.openzl.DivideBy(divisor=1), m.openzl.TokenizeNumeric(sort=True), m.openzl.Zstd())),
}


@pytest.mark.parametrize("case", CASES)
def test_frames_match_the_geozl_package(case):
    geozl = pytest.importorskip("geozl")
    make, codecs = CASES[case]
    tile = make()
    assert compress(tile, codecs(rumi.geozl)) == geozl.compress(tile, codecs(geozl))


def test_a_lossless_cube_reads_back_exactly(tmp_path):
    data = _counts()
    table = rumi.frames(data, CELL, tile_size=16)
    lossless = chain(Planar(), openzl.Zigzag(), Pfor())
    for frame in table:
        frame.compressed = compress(frame.data, lossless)
    path = tmp_path / "counts.rumi"
    header = rumi.write(path, table, **labels(table))
    assert np.array_equal(rumi.read(path, header), data)


def test_a_bounded_image_reads_back_within_its_bound(tmp_path):
    data = _reflectance()[None]
    data[0, 0, :4] = -9999.0
    table = rumi.frames(data, TILE, tile_size=16)
    bounded = chain(Nodata(-9999.0), QuantLinear(0.01), Planar(), openzl.Zigzag(),
                    openzl.Zstd())
    for frame in table:
        frame.compressed = compress(frame.data, bounded)
    path = tmp_path / "reflectance.rumi"
    header = rumi.write(path, table, **labels(table))
    back = rumi.read(path, header)
    hole = data == -9999.0
    assert np.array_equal(back[hole], data[hole])
    assert np.abs(back[~hole] - data[~hole]).max() <= 0.01


def test_threads_share_a_chain():
    lossless = chain(Planar(), openzl.Zigzag(), Lanes())
    tiles = [_counts()[:, :rows] for rows in range(1, 49)]
    want = [compress(tile, lossless) for tile in tiles]
    with ThreadPoolExecutor(4) as pool:
        assert list(pool.map(lambda tile: compress(tile, lossless), tiles)) == want


def test_a_chain_prints_the_code_that_builds_it():
    only_rumi = {"rumi": rumi}
    bounded = chain(Nodata(0), QuantLinear(2), Planar(axis=0), openzl.Zigzag(), Pfor())
    assert repr(bounded) == (
        "rumi.geozl.chain(rumi.geozl.Nodata(0), rumi.geozl.QuantLinear(2), "
        "rumi.geozl.Planar(axis=0), rumi.geozl.openzl.Zigzag(), rumi.geozl.Pfor())")
    satellite = chain(rumi.geozl.EcL2A(rmse=20))
    for built in bounded, satellite:
        assert eval(repr(built), only_rumi) == built
        assert pickle.loads(pickle.dumps(built)) == built


def test_the_surface_follows_the_geozl_package():
    geozl = pytest.importorskip("geozl")
    import rumi.geozl as module

    assert module is rumi.geozl
    assert set(module.__all__) < set(geozl.__all__)
    assert module.openzl.__all__ == geozl.openzl.__all__
    assert [codec.__name__ for codec in module._chain.CODECS] == [
        codec.__name__ for codec in geozl._chain.CODECS]
    assert tuple(inspect.signature(module.compress).parameters) == ("tile", "chain")


def _zstd(m):
    return m.chain(m.openzl.Zstd())


# What both packages refuse with the same words.
REFUSALS = {
    "no codecs": lambda m: m.chain(),
    "the codecs in a list": lambda m: m.chain([m.Planar(), m.Pfor()]),
    "the class of a codec": lambda m: m.chain(m.Planar, m.Pfor()),
    "no codec that stores": lambda m: m.chain(m.Planar()),
    "a codec after the last": lambda m: m.chain(m.Pfor(), m.openzl.Zstd()),
    "groups without a band": lambda m: m.chain(m.Wavelet([m.Group([1], rmse=1)])),
    "a list of lists": lambda m: m.Wavelet([[0, 1]]),
    "swapped bytes": lambda m: m.compress(_counts().astype(">u2"), _zstd(m)),
    "object samples": lambda m: m.compress(np.array([[1, 2]], dtype=object), _zstd(m)),
    "16-byte samples": lambda m: m.compress(_counts().astype(np.complex128), _zstd(m)),
    "sentinel on bool": lambda m: m.compress(_counts() > 0, _predicted(m, m.Nodata(0))),
    "bound on complex": lambda m: m.compress(_spectra(), _predicted(m, m.QuantLinear(1))),
    "NaN of an integer": lambda m: m.compress(_counts(), _predicted(m, m.Nodata())),
    "fractional sentinel": lambda m: m.compress(_counts(), _predicted(m, m.Nodata(0.5))),
    "sentinel past uint16": lambda m: m.compress(_counts(), _predicted(m, m.Nodata(65536))),
    "sentinel past float32": lambda m: m.compress(_holes(), _predicted(m, m.Nodata(1e39))),
    "half float sentinel": lambda m: m.compress(_half(), _predicted(m, m.Nodata(0))),
    "infinite sample": lambda m: m.compress(
        np.full((4, 4), np.inf, np.float32), _predicted(m, m.QuantLinear(1))),
    "no row above": lambda m: m.compress(_counts().ravel(), _predicted(m)),
    "no such axis": lambda m: m.compress(
        _counts()[0], m.chain(m.Delta(axis=0), m.Delta(axis=-3), m.openzl.Zstd())),
    "bands of another satellite": lambda m: m.compress(_counts(), m.chain(m.EcL2A(rmse=1))),
    "samples too wide": lambda m: m.compress(_wide(), m.chain(m.Categorical())),
}


@pytest.mark.parametrize("case", REFUSALS)
def test_it_refuses_what_geozl_refuses(case):
    geozl = pytest.importorskip("geozl")
    with pytest.raises((TypeError, ValueError)) as theirs:
        REFUSALS[case](geozl)
    with pytest.raises((TypeError, ValueError)) as ours:
        REFUSALS[case](rumi.geozl)
    assert type(ours.value) in (TypeError, ValueError)
    assert isinstance(theirs.value, type(ours.value))
    words = str(ours.value).replace("rumi.geozl", "geozl")
    assert words.replace("GeoZL compress failed", "geozl.compress failed") == str(theirs.value)


@pytest.mark.parametrize("other", [None, "planar>zigzag>zstd", (Planar(), Pfor()), Pfor()])
def test_compress_takes_a_chain_and_nothing_else(other):
    with pytest.raises(TypeError, match=r"^chain must come from rumi\.geozl\.chain, got "):
        compress(_counts(), other)


def test_masked_samples_are_refused():
    tile = np.ma.masked_less(_counts(), 1000)
    with pytest.raises(ValueError, match=r"has masked samples.* put Nodata\(value\) in the "
                                         r"chain$"):
        compress(tile, chain(openzl.Zstd()))
    assert compress(tile.filled(0), chain(Nodata(0), openzl.Zstd()))


def test_an_unaligned_tile_is_compressed():
    tile = _counts()
    odd = np.frombuffer(b"x" + tile.tobytes(), tile.dtype, offset=1).reshape(tile.shape)
    assert not odd.flags.aligned
    lossless = chain(Planar(), openzl.Zigzag(), Pfor())
    assert compress(odd, lossless) == compress(tile, lossless)


def test_a_bool_tile_holds_only_zero_and_one():
    flags = np.frombuffer(bytes([0, 1, 1, 0] * 4), dtype=bool).reshape(4, 4)
    assert compress(flags, chain(Categorical()))
    twos = np.frombuffer(bytes([0, 1, 2, 0] * 4), dtype=bool).reshape(4, 4)
    with pytest.raises(ValueError, match="^a bool tile holds a byte other than 0 or 1$"):
        compress(twos, chain(Categorical()))
