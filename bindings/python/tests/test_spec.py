"""End-to-end conformance checks using an independent file builder."""

import datetime as dt
import struct
import sys
import types

import numpy as np
import pytest
import rumi
from _labels import labels
from rumi import FrameTable
from rumi._dtype import _DTYPES
from rumi._native import _Spec
from rumi._write import header_bytes, write_frames

SHORT, LONG, LONG8, DOUBLE, ASCII = 3, 4, 16, 12, 2
TYPE_SIZE = {ASCII: 1, SHORT: 2, LONG: 4, DOUBLE: 8, LONG8: 8}

TAGS = (256, 257, 258, 277, 322, 323, 324, 325, 339, 34264, 34735,
        65000, 65001)
GEO = (34264, 34735)
FORBIDDEN_GEO = (33550, 33922, 34736, 34737)

IFD_OFFSET = 16
IFD_SIZE = 8 + 20 * len(TAGS) + 8          # 276
BASE_CONSTANT = IFD_OFFSET + IFD_SIZE      # 292

# FILE_MAGIC encodes ASCII "RUMI" as little-endian bytes.
FILE_MAGIC = 0x494D5552

MODEL, RASTER, GEOGRAPHIC, PROJECTED = 1024, 1025, 2048, 3072
TRAILER_MAGIC = 0x4C494154    # "TAIL" on the wire
TRAILER_FIXED = 28            # magic, version and the time fields
UTM18S = 32718
NORTH_UP = (30.0, 0.0, 500000.0, 0.0, -30.0, 8000000.0)
ROTATED = (30.0, 5.0, 500000.0, 5.0, -30.0, 8000000.0)


def derive_base_offset(bands, tiles, geo=True):
    """Compute the base offset directly from the specification."""
    external = ((2 * bands if bands >= 5 else 0)      # 258 BitsPerSample
                + (8 * tiles if tiles >= 2 else 0)    # 324 TileOffsets
                + (4 * tiles if tiles >= 3 else 0)    # 325 TileByteCounts
                + (2 * bands if bands >= 5 else 0)    # 339 SampleFormat
                + 128                                 # 34264
                + 32)                                 # 34735
    return BASE_CONSTANT + external


def make_frame(shape=(2, 40, 70), tile_size=16, dtype=np.uint16):
    """Return payloads with distinct lengths to expose ordering errors."""
    n = int(np.prod(shape[1:]))
    arr = np.arange(shape[0] * n, dtype=dtype).reshape(shape)
    tf = FrameTable.from_array(arr, "b (row h) (col w) -> row col b (h w)", tile_size)
    tf["compressed"] = [bytes([i % 251]) * (7 + 3 * i) for i in range(len(tf))]
    return tf


def read_ifd(path):
    """Return ordered IFD entries and file bytes from an independent parser."""
    blob = open(path, "rb").read() if not isinstance(path, bytes) else path
    magic, version, reserved = struct.unpack_from("<IHH", blob, 0)
    assert (magic, version, reserved) == (FILE_MAGIC, 1, 0)
    assert blob[:4] == b"RUMI"
    (first,) = struct.unpack_from("<Q", blob, 8)

    (count,) = struct.unpack_from("<Q", blob, first)
    entries, pos = {}, first + 8
    for _ in range(count):
        tag, type_, n = struct.unpack_from("<HHQ", blob, pos)
        raw = blob[pos + 12:pos + 20]
        size = TYPE_SIZE[type_] * n
        if size > 8:
            (at,) = struct.unpack_from("<Q", raw)
            payload = blob[at:at + size]
        else:
            at, payload = None, raw[:size]
        entries[tag] = (type_, n, at, payload)
        pos += 20
    (next_ifd,) = struct.unpack_from("<Q", blob, pos)
    return entries, next_ifd, blob


def values(entry, fmt):
    _type, n, _at, payload = entry
    return list(struct.unpack("<" + fmt * n, payload))


def geokeys(path):
    """Return the GeoKey header and an ID-to-value mapping."""
    v = values(read_ifd(path)[0][34735], "H")
    return v[:4], {v[4 + i * 4]: v[7 + i * 4] for i in range(v[3])}


def build_file(entries, tiles, bands=1, pad_before_tiles=0, trailer=None):
    """Build a file from tag values and frame-index-ordered payloads."""
    ordered = sorted(entries.items())
    ifd_size = 8 + 20 * len(ordered) + 8

    packed, external = {}, {}
    cursor = IFD_OFFSET + ifd_size
    for tag, (type_, vals) in ordered:
        fmt = {ASCII: "B", SHORT: "H", LONG: "I", LONG8: "Q",
               DOUBLE: "d"}[type_]
        raw = struct.pack("<" + fmt * len(vals), *vals)
        packed[tag] = raw
        if len(raw) > 8:
            external[tag] = cursor
            cursor += len(raw) + (len(raw) & 1)
    base = cursor + pad_before_tiles

    if 324 in packed:
        at, where = base, []
        for payload in tiles:
            where.append(at)
            at += len(payload)
        # Derive physical offsets in frame-index order.
        packed[324] = struct.pack("<" + "Q" * len(where), *where)

    out = bytearray(struct.pack("<IHHQ", FILE_MAGIC, 1, 0, IFD_OFFSET))
    out += struct.pack("<Q", len(ordered))
    for tag, (type_, vals) in ordered:
        raw = packed[tag]
        field = (struct.pack("<Q", external[tag]) if tag in external
                 else raw.ljust(8, b"\x00"))
        out += struct.pack("<HHQ", tag, type_, len(vals)) + field
    out += struct.pack("<Q", 0)
    for tag, (_type, _vals) in ordered:
        if tag in external:
            raw = packed[tag]
            out += raw + b"\x00" * (len(raw) & 1)
    out += b"\x00" * pad_before_tiles
    for payload in tiles:
        out += payload
    if trailer is None:
        steps = entries[65001][1][0] if 65001 in entries else 1
        trailer = pack_trailer(2, [19723 + i for i in range(steps)],
                               texts=[f"band {b}" for b in range(bands)])
    out += trailer
    return bytes(out)


def spec_entries(width, length, tile, bands, tiles, bits=16, fmt=1,
                 epsg=UTM18S, model=1, transform=NORTH_UP, unit=0, time=1):
    """Return the fixed tag set for a valid file."""
    t = transform
    matrix = [t[0], t[1], 0.0, t[2],
              t[3], t[4], 0.0, t[5],
              0.0, 0.0, 0.0, 0.0,
              0.0, 0.0, 0.0, 1.0]
    directory = [1, 1, 0, 3,
                 MODEL, 0, 1, model,
                 RASTER, 0, 1, 1,
                 (PROJECTED if model == 1 else GEOGRAPHIC), 0, 1, epsg]
    return {
        256: (LONG, [width]), 257: (LONG, [length]),
        258: (SHORT, [bits] * bands), 277: (SHORT, [bands]),
        322: (SHORT, [tile]), 323: (SHORT, [tile]),
        324: (LONG8, [0] * len(tiles)),
        325: (LONG, [len(t) for t in tiles]),
        339: (SHORT, [fmt] * bands),
        34264: (DOUBLE, matrix), 34735: (SHORT, directory),
        65000: (SHORT, [unit]),
        65001: (LONG, [time]),
    }


# Trailer

def read_trailer(path, bands):
    """Split the trailer into its parts, starting where the last frame ends."""
    entries, _next, blob = read_ifd(path)
    at = values(entries[324], "Q")[-1] + values(entries[325], "I")[-1]
    head = struct.unpack_from("<IH", blob, at)
    pos, texts = at + 6, []
    for _ in range(bands):
        (n,) = struct.unpack_from("<H", blob, pos)
        texts.append(blob[pos + 2:pos + 2 + n].decode("utf-8"))
        pos += 2 + n
    fields = struct.unpack_from("<BBqqI", blob, pos)
    return at, head, texts, fields, blob[pos + 22:]


def test_every_file_ends_with_a_trailer(tmp_path):
    """The trailer starts after the last frame, and the file ends with it."""
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf))
    at, head, texts, fields, residuals = read_trailer(path, tf.bands)
    assert open(path, "rb").read()[at:at + 4] == b"TAIL"
    assert head == (TRAILER_MAGIC, 1)
    assert texts == labels(tf)["bands"]
    assert fields == (2, 0, 19723, 0, 86400)      # one instant, in whole days
    assert residuals == b""
    assert at == header_bytes(tf) + sum(len(f) for f in tf["compressed"])


def test_band_texts_are_stored_in_band_order(tmp_path):
    tf = make_frame(shape=(3, 40, 70))
    texts = ["B4, Red, 664.5nm (S2A) / 665nm (S2B)", "R\u00e9flectance, 842 nm",
             "\u6ce2\u6bb5 11"]
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, bands=texts, time=["2024-05-01"])
    assert read_trailer(path, 3)[2] == texts
    assert rumi.info(source=path).bands == texts


def test_band_texts_do_not_move_the_frames(tmp_path):
    """Only the trailer grows with the texts; the header and frames stay put."""
    tf = make_frame()
    short, wordy = tmp_path / "short.rumi", tmp_path / "wordy.rumi"
    write_frames(short, tf["compressed"], tf, bands=["a", "b"],
                 time=["2024-05-01"])
    write_frames(wordy, tf["compressed"], tf, bands=["a" * 5000, "b" * 5000],
                 time=["2024-05-01"])
    a, b = short.read_bytes(), wordy.read_bytes()
    at = header_bytes(tf) + sum(len(f) for f in tf["compressed"])
    assert a[:at] == b[:at]
    assert len(b) - len(a) == 2 * 4999
    assert rumi.info(source=short).header == rumi.info(source=wordy).header


@pytest.mark.parametrize("part, at, value, because", [
    ("head", 0, b"TAIM", "no trailer"),                 # magic
    ("head", 4, struct.pack("<H", 3), "version"),       # version
    ("head", 4, struct.pack("<H", 2), "CRS definition"),  # version 2, no CRS
    ("text", 0, b"\xff", "not valid UTF-8"),            # first byte of band 0
    ("text", 0, b"\x00", "NUL"),
    ("text", 8, b"band 0", "same text"),                # band 1 repeats band 0
    ("time", 0, b"\x00", "time_type"),                  # time is never undefined
    ("time", 0, b"\x03", "time_type"),
    ("time", 18, struct.pack("<I", 0), "scale"),        # time_scale
    ("time", 18, struct.pack("<I", 7), "scale"),        # an unregistered scale
    ("time", 1, b"\x41", "time_bits"),                  # time_bits, past what fits
])
def test_a_broken_trailer_is_refused(tmp_path, part, at, value, because):
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf))
    blob = bytearray(open(path, "rb").read())
    trailer = header_bytes(tf) + sum(len(f) for f in tf["compressed"])
    start = {"head": trailer, "text": trailer + 6 + 2,
             "time": trailer + 6 + len(pack_texts(labels(tf)["bands"]))}[part]
    blob[start + at:start + at + len(value)] = value
    bad = tmp_path / "bad.rumi"
    bad.write_bytes(blob)
    with pytest.raises(ValueError, match=because):
        rumi.info(source=bad)


@pytest.mark.parametrize("text, because", [
    (b"", "the 1st band has an empty text"),
    (b"\xc0\xaf", "not valid UTF-8"),                   # an overlong "/"
    (b"\xed\xa0\x80", "not valid UTF-8"),               # a surrogate
    (b"a\x00b", "NUL"),
])
def test_a_band_text_the_spec_forbids_is_refused(tmp_path, text, because):
    tiles = [b"\x01\x02\x03\x04"]
    entries = spec_entries(16, 16, 16, 1, tiles, unit=0, time=1)
    path = tmp_path / "text.rumi"
    path.write_bytes(build_file(entries, tiles,
                                trailer=pack_trailer(2, [19723], texts=[text])))
    with pytest.raises(ValueError, match=because):
        rumi.info(source=path)


def test_a_file_cut_short_of_its_trailer_is_refused(tmp_path):
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf))
    blob = open(path, "rb").read()
    short = tmp_path / "short.rumi"
    short.write_bytes(blob[:-4])
    with pytest.raises(ValueError, match="ends before its time fields"):
        rumi.info(source=short)

    trailer = len(blob) - header_bytes(tf) - sum(len(f) for f in tf["compressed"])
    short.write_bytes(blob[:-(trailer - 10)])
    with pytest.raises(ValueError, match="no room for a trailer"):
        rumi.info(source=short)


def test_bytes_after_the_trailer_are_refused(tmp_path):
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf))
    longer = tmp_path / "longer.rumi"
    longer.write_bytes(open(path, "rb").read() + b"\x00")
    with pytest.raises(ValueError, match="after the time residuals"):
        rumi.info(source=longer)


# Fixed IFD

def test_the_tag_set_is_exactly_the_thirteen(tmp_path):
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf),
                 transform=NORTH_UP, crs=UTM18S)
    assert tuple(sorted(read_ifd(path)[0])) == TAGS


def test_the_tag_set_does_not_depend_on_georeferencing(tmp_path):

    tf = make_frame()
    plain, geo = tmp_path / "plain.rumi", tmp_path / "geo.rumi"
    write_frames(plain, tf["compressed"], tf, **labels(tf))
    write_frames(geo, tf["compressed"], tf, **labels(tf),
                 transform=NORTH_UP, crs=UTM18S)
    assert tuple(sorted(read_ifd(plain)[0])) == TAGS
    assert set(read_ifd(plain)[0]) == set(read_ifd(geo)[0])


def test_tags_are_in_ascending_order(tmp_path):
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf))
    tags = list(read_ifd(path)[0])
    assert tags == sorted(tags)


def test_the_ifd_starts_at_sixteen_and_is_one(tmp_path):
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf))
    _entries, next_ifd, blob = read_ifd(path)
    assert struct.unpack_from("<Q", blob, 8) == (IFD_OFFSET,)
    assert next_ifd == 0


def test_the_ifd_is_always_276_bytes(tmp_path):
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf))
    (count,) = struct.unpack_from("<Q", read_ifd(path)[2], IFD_OFFSET)
    assert count == len(TAGS)
    assert 8 + 20 * count + 8 == IFD_SIZE


# Placement

def test_values_are_inline_when_they_fit(tmp_path):
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf))
    for tag, (type_, n, at, _payload) in read_ifd(path)[0].items():
        assert (at is None) == (TYPE_SIZE[type_] * n <= 8), tag


def test_external_values_are_packed_right_after_the_ifd(tmp_path):
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf))
    entries = read_ifd(path)[0]

    external = [(tag, at, TYPE_SIZE[t] * n)
                for tag, (t, n, at, _) in entries.items() if at is not None]
    external.sort(key=lambda row: row[0])          # ascending tag order
    cursor = IFD_OFFSET + IFD_SIZE
    for _tag, at, size in external:
        assert at == cursor
        cursor += size
    assert cursor == header_bytes(tf)


def test_no_gap_before_frame_data(tmp_path):
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf))
    blob = open(path, "rb").read()
    base = header_bytes(tf)
    payloads = b"".join(tf["compressed"])
    assert blob[base:base + len(payloads)] == payloads
    trailer = TRAILER_FIXED + len(pack_texts(labels(tf)["bands"]))
    assert len(blob) == base + len(payloads) + trailer


# Deriving base_frame_offset

@pytest.mark.parametrize("shape,tile", [
    ((1, 16, 16), 16),        # one tile, both arrays inline
    ((2, 40, 70), 16),
    ((4, 64, 64), 16),        # four bands, BitsPerSample still inline
    ((5, 64, 64), 16),        # five bands, BitsPerSample goes external
    ((13, 512, 512), 256),
    ((64, 256, 256), 256),
])
def test_base_offset_matches_the_derivation(tmp_path, shape, tile):
    tf = make_frame(shape=shape, tile_size=tile)
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf),
                 transform=NORTH_UP, crs=UTM18S)
    want = derive_base_offset(tf.bands, len(tf))
    assert header_bytes(tf) == want
    assert min(values(read_ifd(path)[0][324], "Q")) == want


def test_the_blob_agrees_with_the_derivation(tmp_path):
    tf = make_frame()
    blob = rumi.write(tmp_path / "a.rumi", tf, **labels(tf))
    fields = _Spec(blob).fields
    assert fields.base_frame_offset == derive_base_offset(tf.bands, len(tf))


def test_the_same_shape_gives_the_same_offset(tmp_path):
    """Different payload sizes, same first tile."""
    a = make_frame()
    b = make_frame()
    b["compressed"] = [bytes(1 + i) for i in range(len(b))]
    pa = tmp_path / "a.rumi"
    pb = tmp_path / "b.rumi"
    write_frames(pa, a["compressed"], a, **labels(a))
    write_frames(pb, b["compressed"], b, **labels(b))
    assert min(values(read_ifd(pa)[0][324], "Q")) == \
           min(values(read_ifd(pb)[0][324], "Q"))


def test_georeferencing_does_not_move_the_tile_data(tmp_path):
    tf = make_frame()
    plain, geo = tmp_path / "plain.rumi", tmp_path / "geo.rumi"
    write_frames(plain, tf["compressed"], tf, **labels(tf))
    write_frames(geo, tf["compressed"], tf, **labels(tf),
                 transform=NORTH_UP, crs=UTM18S)
    assert header_bytes(tf) == header_bytes(tf, transform=NORTH_UP, crs=UTM18S)
    assert len(open(plain, "rb").read()) == len(open(geo, "rb").read())


def test_rotation_does_not_move_the_tile_data(tmp_path):
    tf = make_frame()
    up, rot = tmp_path / "up.rumi", tmp_path / "rot.rumi"
    write_frames(up, tf["compressed"], tf, **labels(tf), transform=NORTH_UP, crs=UTM18S)
    write_frames(rot, tf["compressed"], tf, **labels(tf), transform=ROTATED, crs=UTM18S)
    assert min(values(read_ifd(up)[0][324], "Q")) == \
           min(values(read_ifd(rot)[0][324], "Q"))


# Georeferencing

def test_model_transformation_is_always_the_full_matrix(tmp_path):
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf),
                 transform=NORTH_UP, crs=UTM18S)
    assert values(read_ifd(path)[0][34264], "d") == [
        30.0, 0.0, 0.0, 500000.0,
        0.0, -30.0, 0.0, 8000000.0,
        0.0, 0.0, 0.0, 0.0,
        0.0, 0.0, 0.0, 1.0]


def test_rotated_transform(tmp_path):
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf),
                 transform=ROTATED, crs=UTM18S)
    assert values(read_ifd(path)[0][34264], "d") == [
        30.0, 5.0, 0.0, 500000.0,
        5.0, -30.0, 0.0, 8000000.0,
        0.0, 0.0, 0.0, 0.0,
        0.0, 0.0, 0.0, 1.0]


@pytest.mark.parametrize("kwargs", [
    {},
    {"transform": NORTH_UP, "crs": UTM18S},
    {"transform": ROTATED, "crs": 4326},
])
def test_the_forbidden_geo_tags_are_never_written(tmp_path, kwargs):
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf), **kwargs)
    entries = read_ifd(path)[0]
    for tag in FORBIDDEN_GEO:
        assert tag not in entries


def test_the_geokey_directory_is_always_32_bytes(tmp_path):
    tf = make_frame()
    for kwargs in ({}, {"transform": NORTH_UP, "crs": UTM18S},
                   {"transform": NORTH_UP, "crs": 4326}):
        path = tmp_path / "a.rumi"
        write_frames(path, tf["compressed"], tf, **labels(tf), **kwargs)
        type_, n, _at, payload = read_ifd(path)[0][34735]
        assert (type_, n, len(payload)) == (SHORT, 16, 32)


def test_geokeys_projected(tmp_path):
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf),
                 transform=NORTH_UP, crs=UTM18S)
    head, keys = geokeys(path)
    assert head == [1, 1, 0, 3]
    assert keys == {MODEL: 1, RASTER: 1, PROJECTED: UTM18S}


def test_geokeys_geographic(tmp_path):
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf), transform=NORTH_UP, crs=4326)
    assert geokeys(path)[1] == {MODEL: 2, RASTER: 1, GEOGRAPHIC: 4326}


def test_the_kind_is_not_the_code_range(tmp_path):
    """EPSG:4037 is projected despite its numeric neighborhood."""
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf), transform=NORTH_UP, crs=4037)
    assert geokeys(path)[1] == {MODEL: 1, RASTER: 1, PROJECTED: 4037}


# Undefined georeferencing

def test_undefined_georeferencing_writes_the_identity(tmp_path):
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf))
    assert values(read_ifd(path)[0][34264], "d") == [
        1.0, 0.0, 0.0, 0.0,
        0.0, 1.0, 0.0, 0.0,
        0.0, 0.0, 0.0, 0.0,
        0.0, 0.0, 0.0, 1.0]


def test_undefined_georeferencing_writes_zero_keys(tmp_path):
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf))
    head, keys = geokeys(path)
    assert head == [1, 1, 0, 3]
    assert keys == {MODEL: 0, RASTER: 1, GEOGRAPHIC: 0}


def test_raster_type_survives_without_a_crs(tmp_path):
    """PixelIsPoint is true of any raster, CRS or not."""
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf), pixel_is_point=True)
    assert geokeys(path)[1][RASTER] == 2


def test_pixel_is_point_with_a_crs(tmp_path):
    tf = make_frame()
    area, point = tmp_path / "area.rumi", tmp_path / "point.rumi"
    write_frames(area, tf["compressed"], tf, **labels(tf),
                 transform=NORTH_UP, crs=UTM18S)
    write_frames(point, tf["compressed"], tf, **labels(tf),
                 transform=NORTH_UP, crs=UTM18S, pixel_is_point=True)
    assert geokeys(area)[1][RASTER] == 1
    assert geokeys(point)[1][RASTER] == 2


# Writer validation

def test_there_is_no_header_size_parameter(tmp_path):
    tf = make_frame()
    with pytest.raises(TypeError):
        write_frames(tmp_path / "a.rumi", tf["compressed"], tf, **labels(tf),
                     header_size=4096)
    with pytest.raises(TypeError):
        rumi.write(tmp_path / "b.rumi", tf, **labels(tf), header_size=4096)


@pytest.mark.parametrize("size", [1, 8, 17, 24, 100, 65535])
def test_tile_size_accepts_positive_uint16_values(size):
    arr = np.zeros((1, 64, 64), np.uint16)
    assert rumi.frames(arr, "b (row h) (col w) -> row col b (h w)", size).tile_size == size


@pytest.mark.parametrize("bad, because", [
    (0, "tile_size must be at least 1"),
    (-1, "tile_size must not be negative, got -1"),
    (65536, "tile_size must be at most 65535, got 65536"),
])
def test_tile_size_must_fit_its_uint16_field(bad, because):
    arr = np.zeros((1, 64, 64), np.uint16)
    with pytest.raises(ValueError, match=because):
        rumi.frames(arr, "b (row h) (col w) -> row col b (h w)", bad)


def test_a_crs_needs_a_transform(tmp_path):
    tf = make_frame()
    with pytest.raises(ValueError, match="together"):
        write_frames(tmp_path / "a.rumi", tf["compressed"], tf, **labels(tf),
                     crs=UTM18S)


def test_an_unknown_epsg_is_refused(tmp_path):
    tf = make_frame()
    with pytest.raises(ValueError):
        write_frames(tmp_path / "a.rumi", tf["compressed"], tf, **labels(tf),
                     transform=NORTH_UP, crs=999999)


def test_a_crs_that_no_code_names_needs_pyproj(tmp_path, monkeypatch):
    tf = make_frame()
    with pytest.raises(TypeError, match="EPSG"):
        write_frames(tmp_path / "a.rumi", tf["compressed"], tf, **labels(tf),
                     transform=NORTH_UP, crs=1.5)
    monkeypatch.setitem(sys.modules, "pyproj", None)
    for text in ("+proj=utm +zone=18 +south", "ESRI:54009"):
        with pytest.raises(ValueError, match="needs pyproj"):
            write_frames(tmp_path / "a.rumi", tf["compressed"], tf, **labels(tf),
                         transform=NORTH_UP, crs=text)
    assert not (tmp_path / "a.rumi").exists()


def test_projjson_text_needs_no_pyproj(tmp_path, monkeypatch):
    """Without pyproj the text goes in as given, and the core checks it."""
    monkeypatch.setitem(sys.modules, "pyproj", None)
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf), transform=NORTH_UP,
                 crs=SPHERE.decode())
    assert rumi.info(source=path).crs == SPHERE.decode()
    assert geokeys(path)[1] == {MODEL: 2, RASTER: 1, GEOGRAPHIC: USER_DEFINED}
    with pytest.raises(ValueError, match="of type CompoundCRS"):
        write_frames(tmp_path / "b.rumi", tf["compressed"], tf, **labels(tf),
                     transform=NORTH_UP, crs='{"type":"CompoundCRS"}')
    assert not (tmp_path / "b.rumi").exists()


# A CRS with no EPSG code: key 32767 and PROJJSON in a version 2 trailer.

# What pyproj writes for the MODIS grid and its sphere, without $schema.
SINUSOIDAL = (b'{"type":"ProjectedCRS","name":"MODIS Sinusoidal","base_crs":'
              b'{"type":"GeographicCRS","name":"unknown","datum":{"type":"Ge'
              b'odeticReferenceFrame","name":"unknown","ellipsoid":{"name":"'
              b'unknown","radius":6371007.181}},"coordinate_system":{"subtyp'
              b'e":"ellipsoidal","axis":[{"name":"Longitude","abbreviation":'
              b'"lon","direction":"east","unit":"degree"},{"name":"Latitude"'
              b',"abbreviation":"lat","direction":"north","unit":"degree"}]}'
              b'},"conversion":{"name":"unknown","method":{"name":"Sinusoida'
              b'l"},"parameters":[{"name":"Longitude of natural origin","val'
              b'ue":0,"unit":"degree","id":{"authority":"EPSG","code":8802}}'
              b',{"name":"False easting","value":0,"unit":"metre","id":{"aut'
              b'hority":"EPSG","code":8806}},{"name":"False northing","value'
              b'":0,"unit":"metre","id":{"authority":"EPSG","code":8807}}]},'
              b'"coordinate_system":{"subtype":"Cartesian","axis":[{"name":"'
              b'Easting","abbreviation":"E","direction":"east","unit":"metre'
              b'"},{"name":"Northing","abbreviation":"N","direction":"north"'
              b',"unit":"metre"}]}}')
SPHERE = (b'{"type":"GeographicCRS","name":"MODIS Sphere","datum":{"type'
          b'":"GeodeticReferenceFrame","name":"unknown","ellipsoid":{"na'
          b'me":"unknown","radius":6371007.181}},"coordinate_system":{"s'
          b'ubtype":"ellipsoidal","axis":[{"name":"Longitude","abbreviat'
          b'ion":"lon","direction":"east","unit":"degree"},{"name":"Lati'
          b'tude","abbreviation":"lat","direction":"north","unit":"degre'
          b'e"}]}}')
USER_DEFINED = 32767


def defined_file(path, crs=SINUSOIDAL, epsg=USER_DEFINED, model=1,
                 version=None):
    """Build a one-tile file whose trailer may define its CRS."""
    tiles = [b"\x01\x02\x03\x04"]
    entries = spec_entries(16, 16, 16, 1, tiles, epsg=epsg, model=model)
    trailer = pack_trailer(2, [19723], crs=crs, version=version)
    path.write_bytes(build_file(entries, tiles, trailer=trailer))
    return path


@pytest.mark.parametrize("model, crs", [(1, SINUSOIDAL), (2, SPHERE)])
def test_a_crs_definition_is_read_from_the_trailer(tmp_path, model, crs):
    metadata = rumi.info(source=defined_file(tmp_path / "a.rumi", crs=crs,
                                             model=model))
    assert metadata.crs == crs.decode()
    assert metadata.transform == NORTH_UP


def test_a_crs_definition_does_not_move_the_frames(tmp_path):
    tiles = [b"\x01\x02\x03\x04"]
    coded = tmp_path / "coded.rumi"
    coded.write_bytes(build_file(spec_entries(16, 16, 16, 1, tiles), tiles,
                                 trailer=pack_trailer(2, [19723])))
    defined = defined_file(tmp_path / "defined.rumi")
    assert rumi.info(source=defined).header == rumi.info(source=coded).header
    assert defined.stat().st_size == coded.stat().st_size + 2 + len(SINUSOIDAL)


def test_a_definition_without_a_name_is_shown(tmp_path):
    crs = b'{"type":"ProjectedCRS","coordinate_system":{"axis":[{},{}]}}'
    metadata = rumi.info(source=defined_file(tmp_path / "a.rumi", crs=crs))
    assert metadata.crs == crs.decode()
    assert "unnamed (PROJJSON)" in repr(metadata)


def test_a_definition_python_cannot_load_is_shown(tmp_path):
    crs = (b'{"type":"ProjectedCRS","name":"big","x":' + b"1" * 4301
           + b',"coordinate_system":{"axis":[{},{}]}}')
    metadata = rumi.info(source=defined_file(tmp_path / "a.rumi", crs=crs))
    assert metadata.crs == crs.decode()
    assert "unnamed (PROJJSON)" in repr(metadata)


@pytest.mark.parametrize("kwargs, because", [
    ({"crs": None}, "trailer has no CRS definition"),
    ({"epsg": UTM18S}, "do not name the user-defined CRS"),
    ({"crs": b""}, "CRS definition is empty"),
    ({"crs": b'PROJCRS["MODIS Sinusoidal"]'}, "not a PROJJSON object"),
    ({"crs": b' {"type":"ProjectedCRS"}'}, "not a PROJJSON object"),
    ({"crs": b'{"name":"a\x00b"}'}, "NUL"),
    ({"crs": b'{"name":"\xc0\xaf"}'}, "not valid UTF-8"),
    ({"crs": b"{oops}"}, "not valid JSON"),
    ({"crs": b'{"type":"ProjectedCRS",}'}, "not valid JSON"),
    ({"crs": b'{"name":"\\u0000"}'}, "u0000 escape"),
    ({"crs": b'{"name":"\\udc00"}'}, "unpaired surrogate"),
    ({"crs": b'{"a":' + b"[" * 40 + b"]" * 40 + b"}"}, "deeper than 32"),
    ({"crs": b'{"type":"CompoundCRS"}'}, "of type CompoundCRS"),
    ({"crs": b'{"type":"GeographicCRS","coordinate_system":{"axis":[{},{},{}]}}'},
     "has 3 axes"),
    ({"model": 2}, "GTModelType 2 is geographic, but the CRS definition is "
                   "projected"),
    ({"crs": SPHERE}, "GTModelType 1 is projected, but the CRS definition is "
                      "geographic"),
    ({"version": 1}, "extra bytes after the time residuals"),
])
def test_a_crs_definition_the_spec_forbids_is_refused(tmp_path, kwargs, because):
    with pytest.raises(ValueError, match=because):
        rumi.info(source=defined_file(tmp_path / "bad.rumi", **kwargs))


# Reader validation uses files from the independent builder above.

@pytest.fixture
def valid_file(tmp_path):
    tiles = [bytes([i % 251]) * (7 + 3 * i) for i in range(2 * 3 * 5)]
    entries = spec_entries(70, 40, 16, 2, tiles)
    path = tmp_path / "made.rumi"
    path.write_bytes(build_file(entries, tiles, bands=2))
    return path, entries, tiles


def test_the_independent_writer_is_accepted(valid_file):
    """Confirm that the independent builder produces a valid baseline file."""
    path, _entries, _tiles = valid_file
    metadata = rumi.info(source=path)
    assert metadata.shape == (2, 40, 70)
    assert _Spec(metadata.header).fields.base_frame_offset == derive_base_offset(2, 30)
    assert metadata.bands == ["band 0", "band 1"]
    assert metadata.time == [dt.date(2024, 1, 1)]


def _rejects(tmp_path, entries, tiles, match, bands=2, pad=0):
    path = tmp_path / "bad.rumi"
    path.write_bytes(build_file(entries, tiles, bands=bands,
                                pad_before_tiles=pad))
    with pytest.raises((ValueError, IOError), match=match):
        rumi.info(source=path)


def test_an_extra_tag_is_rejected(tmp_path, valid_file):
    _p, entries, tiles = valid_file
    entries = dict(entries)
    entries[305] = (ASCII, [])          # Software, harmless and still forbidden
    entries[305] = (SHORT, [1])
    _rejects(tmp_path, entries, tiles, "tag")


def test_tags_with_the_wrong_tiff_type_are_rejected(tmp_path, valid_file):
    _path, entries, tiles = valid_file
    entries = dict(entries)
    entries[256] = (SHORT, [70])
    _rejects(tmp_path, entries, tiles, "type")


def test_tags_out_of_rising_order_are_rejected(tmp_path, valid_file):
    _path, entries, tiles = valid_file
    blob = bytearray(build_file(entries, tiles, bands=2))
    first = IFD_OFFSET + 8
    a = bytes(blob[first:first + 20])
    blob[first:first + 20] = blob[first + 20:first + 40]
    blob[first + 20:first + 40] = a
    path = tmp_path / "bad-order.rumi"
    path.write_bytes(blob)
    with pytest.raises(ValueError, match="order"):
        rumi.info(source=path)


def test_external_values_out_of_place_are_rejected(tmp_path, valid_file):
    _path, entries, tiles = valid_file
    blob = bytearray(build_file(entries, tiles, bands=2))
    transform_entry = IFD_OFFSET + 8 + TAGS.index(34264) * 20
    (at,) = struct.unpack_from("<Q", blob, transform_entry + 12)
    struct.pack_into("<Q", blob, transform_entry + 12, at + 8)
    path = tmp_path / "bad-placement.rumi"
    path.write_bytes(blob)
    with pytest.raises(ValueError, match="expected"):
        rumi.info(source=path)


def test_a_missing_geo_tag_is_rejected(tmp_path, valid_file):
    _p, entries, tiles = valid_file
    for tag in GEO:
        trimmed = {k: v for k, v in entries.items() if k != tag}
        _rejects(tmp_path, trimmed, tiles, "tag")


@pytest.mark.parametrize("tag,type_,vals", [
    (33550, DOUBLE, [30.0, 30.0, 0.0]),
    (33922, DOUBLE, [0.0] * 6),
    (34736, DOUBLE, [1.0]),
    (34737, ASCII, [65, 0]),
])
def test_a_forbidden_geo_tag_is_rejected(tmp_path, valid_file, tag, type_, vals):
    _p, entries, tiles = valid_file
    entries = dict(entries)
    entries[tag] = (type_, vals)
    _rejects(tmp_path, entries, tiles, "tag")


def test_a_gap_before_the_tile_data_is_rejected(tmp_path, valid_file):
    _p, entries, tiles = valid_file
    _rejects(tmp_path, entries, tiles, "padding", pad=512)


def test_an_unaligned_tile_size_is_accepted(tmp_path):
    tiles = [b"x" * 8] * 4
    entries = spec_entries(40, 40, 20, 1, tiles)
    path = tmp_path / "unaligned.rumi"
    path.write_bytes(build_file(entries, tiles, bands=1))
    assert rumi.info(source=path).tile == (20, 20)


def test_rectangular_tile_metadata_uses_height_width_order(tmp_path):
    tiles = [b"x" * 8] * 6
    entries = spec_entries(40, 30, 20, 1, tiles)
    entries[323] = (SHORT, [10])
    path = tmp_path / "rectangular.rumi"
    path.write_bytes(build_file(entries, tiles, bands=1))

    metadata = rumi.info(source=path)
    assert metadata.tile == (10, 20)
    assert metadata.frames == 6


def test_an_overflowing_tile_frame_count_is_rejected(tmp_path):
    entries = spec_entries(0xFFFFFFFF, 0xFFFFFFFF, 16, 256, [])
    _rejects(tmp_path, entries, [], "overflows", bands=256)


def test_an_undefined_crs_file_is_accepted(tmp_path):
    """GTModelTypeGeoKey zero represents a valid undefined CRS."""
    tiles = [bytes([i % 251]) * (7 + i) for i in range(4)]
    entries = spec_entries(32, 32, 16, 1, tiles, model=0, epsg=0,
                           transform=(1.0, 0.0, 0.0, 0.0, 1.0, 0.0))
    path = tmp_path / "nogeo.rumi"
    path.write_bytes(build_file(entries, tiles, bands=1))
    assert rumi.info(source=path).shape == (1, 32, 32)


# Round trip

def test_blob_from_file_matches_blob_from_write(tmp_path):
    tf = make_frame()
    path = tmp_path / "a.rumi"
    blob = rumi.write(path, tf, **labels(tf), transform=NORTH_UP, crs=UTM18S)
    assert rumi.info(source=path).header == blob


def test_pixels_survive_the_round_trip(tmp_path):
    geozl = pytest.importorskip("geozl")
    rng = np.random.default_rng(0)
    data = rng.integers(0, 3000, (3, 100, 130)).astype(np.uint16)
    tf = rumi.frames(data, "b (row h) (col w) -> row col b (h w)", 32)
    graphs = {}
    for t in tf:
        g = graphs.setdefault(t.data.shape,
                              geozl.graph(t.data, "planar>zigzag>entropy"))
        t.compressed = geozl.compress(t.data, graph=g)
    path = tmp_path / "a.rumi"
    header = rumi.write(path, tf, **labels(tf), transform=NORTH_UP, crs=UTM18S)
    assert np.array_equal(rumi.read(path, header), data)
    assert _Spec(header).fields.base_frame_offset == \
           derive_base_offset(3, len(tf))


# Regression cases for validation failures.

def round_half_up(a, b):
    """The slope the specification mandates, in Python's floor division."""
    return (2 * a + b) // (2 * b)


def pack_texts(texts):
    """Each band text after its uint16 byte length, in band order."""
    raw = [text.encode() if isinstance(text, str) else text for text in texts]
    return b"".join(struct.pack("<H", len(r)) + r for r in raw)


def pack_trailer(kind, coords, texts=("band 0",), scale=86400, epoch=None,
                 step=None, bits=None, zigzagged=None, spare=0, crs=None,
                 version=None):
    """Build a canonical trailer while allowing one field to be overridden."""
    c = list(coords)
    e = c[0] if epoch is None else epoch
    if step is None:
        step = 0 if len(c) < 2 else round_half_up(c[-1] - c[0], len(c) - 1)
    zz = zigzagged
    if zz is None:
        res = [c[i] - (e + i * step) for i in range(len(c))]
        zz = [2 * x if x >= 0 else -2 * x - 1 for x in res]
    width = (max(zz).bit_length() if bits is None else bits)
    packed = bytearray((len(c) * width + 7) // 8)
    for i, v in enumerate(zz):
        for j in range(width):
            if v >> j & 1:
                packed[(i * width + j) // 8] |= 1 << ((i * width + j) % 8)
    if spare and packed:
        packed[-1] |= spare
    if version is None:
        version = 1 if crs is None else 2
    tail = b"" if crs is None else struct.pack("<H", len(crs)) + crs
    return (struct.pack("<IH", TRAILER_MAGIC, version) + pack_texts(texts)
            + struct.pack("<BBqqI", kind, width, e, step, scale) + bytes(packed)
            + tail)


def dated_file(path, trailer, steps, **kw):
    """Build a one-cell file with the supplied trailer."""
    # Unit 1 stores the time axis inside a single cell frame.
    tiles = [b"\x01\x02\x03\x04"]
    entries = spec_entries(16, 16, 16, 1, tiles, unit=1, time=steps, **kw)
    path.write_bytes(build_file(entries, tiles, trailer=trailer))
    return path


def test_a_sample_format_wider_than_a_byte_is_refused(tmp_path):
    """Validate SampleFormat before narrowing it to the header's uint8 field."""
    tiles = [b"\x01\x02\x03\x04"]
    entries = spec_entries(16, 16, 16, 1, tiles, unit=0, time=1)
    entries[339] = (SHORT, [257])
    path = tmp_path / "sf.rumi"
    path.write_bytes(build_file(entries, tiles))
    with pytest.raises(ValueError, match="sample_format=257"):
        rumi.info(source=path)


@pytest.mark.parametrize("fmt,bits", [
    (1, 2), (1, 4), (2, 2), (2, 4), (5, 32), (5, 64),
    (104, 6), (105, 6), (106, 4),
])
def test_reserved_sample_encodings_are_refused(tmp_path, fmt, bits):
    tiles = [b"\x01\x02\x03\x04"]
    entries = spec_entries(16, 16, 16, 1, tiles, bits=bits, fmt=fmt,
                           unit=0, time=1)
    path = tmp_path / f"reserved-{fmt}-{bits}.rumi"
    path.write_bytes(build_file(entries, tiles))
    with pytest.raises(ValueError):
        rumi.info(source=path)


def test_an_undefined_crs_needs_the_geographic_key(tmp_path):
    """Undefined CRS uses GeographicTypeGeoKey 2048 with value zero."""
    tiles = [b"\x01\x02\x03\x04"]
    # Start from valid undefined georeferencing and alter only the key ID.
    entries = spec_entries(16, 16, 16, 1, tiles, unit=0, time=1, model=0,
                           epsg=0, transform=(1.0, 0.0, 0.0, 0.0, 1.0, 0.0))
    directory = list(entries[34735][1])
    directory[12] = PROJECTED
    entries[34735] = (SHORT, directory)
    path = tmp_path / "gk.rumi"
    path.write_bytes(build_file(entries, tiles))
    with pytest.raises(ValueError, match="key 2048"):
        rumi.info(source=path)


def test_more_coordinates_than_the_reader_will_hold_are_refused(tmp_path):
    """Resource limits bound a zero-width residual axis before allocation."""
    huge = 400_000_000
    trailer = (struct.pack("<IH", TRAILER_MAGIC, 1) + pack_texts(["band 0"])
               + struct.pack("<BBqqI", 2, 0, 0, 1, 86400))
    path = dated_file(tmp_path / "big.rumi", trailer, huge)
    with pytest.raises(ValueError, match="this reader will allocate"):
        rumi.info(source=path)


@pytest.mark.parametrize("because, kw", [
    ("time_epoch",  {"epoch": 19000}),                  # not the first coordinate
    ("time_step",   {"step": 40}),                      # not the slope implied
    ("time_bits",   {"bits": 12}),                      # wider than needed
])
def test_a_trailer_that_is_not_canonical_is_refused(tmp_path, because, kw):
    """Reject non-canonical encodings of otherwise valid coordinates."""
    coords = [19723, 19754, 19782, 19813]
    path = dated_file(tmp_path / "canon.rumi",
                      pack_trailer(2, coords, **kw), len(coords))
    with pytest.raises(ValueError, match=because):
        rumi.info(source=path)


@pytest.mark.parametrize("kind, coords, because", [
    (2, [19723, 19700, 19800], "goes backwards"),        # instants go back
    (1, [19723, 19723, 19800, 19850], "covers nothing"),  # a step with no width
    (1, [19723, 19800, 19750, 19820], "steps that overlap"),
])
def test_steps_out_of_order_are_refused(tmp_path, kind, coords, because):
    steps = len(coords) if kind == 2 else len(coords) // 2
    path = dated_file(tmp_path / "order.rumi",
                      pack_trailer(kind, coords), steps)
    with pytest.raises(ValueError, match=because):
        rumi.info(source=path)


@pytest.mark.parametrize("kind, coords", [
    (2, [19723, 3_000_000]),                          # an instant past 9999
    (2, [-800_000, 19723]),                           # an instant before year 1
    (1, [19723, 19754, 19782, 3_000_000]),            # an interval that ends past 9999
])
def test_a_time_python_cannot_hold_is_named_by_its_step(tmp_path, kind, coords):
    """Another writer may store a day Python's datetime has no value for."""
    steps = len(coords) if kind == 2 else len(coords) // 2
    path = dated_file(tmp_path / "far.rumi", pack_trailer(kind, coords), steps)
    nth = "1st" if coords[0] < 0 else "2nd"
    with pytest.raises(rumi.RumiError,
                       match=f"^the {nth} time step falls outside the years 1 to 9999$") as raised:
        rumi.info(source=path)
    # The same kind as R's rumi_error_format and Julia's RumiError(:format).
    assert raised.value.kind == "format"
    assert isinstance(raised.value, ValueError)


def test_a_canonical_trailer_built_from_the_spec_is_accepted(tmp_path):
    """Accept the canonical baseline used by the preceding rejection cases."""
    coords = [19723, 19754, 19782, 19813]
    path = dated_file(tmp_path / "ok.rumi", pack_trailer(2, coords), len(coords))
    assert rumi.info(source=path).time_count == 4
    assert rumi.info(source=path).time == [
        __import__("datetime").date(1970, 1, 1)
        + __import__("datetime").timedelta(days=d) for d in coords]


def test_padding_left_in_the_last_residual_byte_is_refused(tmp_path):
    """Unused bits in the final residual byte must be zero."""
    coords = [19723, 19754, 19782]
    good = pack_trailer(2, coords)
    assert len(good) == TRAILER_FIXED + len(pack_texts(["band 0"])) + 1
    path = dated_file(tmp_path / "pad.rumi",
                      pack_trailer(2, coords, spare=0xC0), len(coords))
    with pytest.raises(ValueError, match="unused bits"):
        rumi.info(source=path)
    ok = dated_file(tmp_path / "nopad.rumi", good, len(coords))
    assert rumi.info(source=ok).time_count == 3


def blob(width, length, tile, bands=1, steps=1, unit=0, count_min=1, bits=16):
    """Build an external header directly from field values."""
    return struct.pack("<IHIIIHHHBBBIB", 0x45564F4C, 1, width, length, steps,
                       tile, tile, bands, bits, 1, unit, count_min, 0)


def test_a_window_wider_than_the_reader_will_hold_is_refused():
    """Reject range plans that exceed the configured resource limit."""
    from rumi._ffi import ffi, lib
    from rumi._native import _Spec
    spec = _Spec(blob(60000, 60000, 1))
    out = ffi.new("rumi_range**")
    count = ffi.new("size_t*")
    rc = lib.rumi_plan_ranges(spec.handle, ffi.NULL, 0, ffi.NULL, 0,
                              0, 60000, 0, 60000, out, count)
    assert rc == lib.RUMI_ERR_INVALID
    assert "this reader will allocate" in ffi.string(lib.rumi_last_error()).decode()


def test_a_window_the_reader_can_hold_is_still_planned():
    """Resource limits do not reject plans that fit within the limit."""
    from rumi._ffi import ffi, lib
    from rumi._native import _Spec
    spec = _Spec(blob(64, 64, 16))
    out = ffi.new("rumi_range**")
    count = ffi.new("size_t*")
    assert lib.rumi_plan_ranges(spec.handle, ffi.NULL, 0, ffi.NULL, 0,
                                0, 64, 0, 64, out, count) == lib.RUMI_OK
    assert count[0] == 16          # 4 x 4 tiles, one band, one step
    lib.rumi_free(out[0])


def test_many_bands_do_not_make_planning_quadratic():
    """Range planning scales linearly with the number of returned frames."""
    import time

    from rumi._ffi import ffi, lib
    from rumi._native import _Spec
    spec = _Spec(blob(16, 272, 32, bands=63745))
    out = ffi.new("rumi_range**")
    count = ffi.new("size_t*")
    start = time.perf_counter()
    rc = lib.rumi_plan_ranges(spec.handle, ffi.NULL, 0, ffi.NULL, 0,
                              0, 272, 0, 16, out, count)
    elapsed = time.perf_counter() - start
    assert rc == lib.RUMI_OK
    assert count[0] == 9 * 63745       # 9 grid positions, one frame per band
    lib.rumi_free(out[0])
    # Leave ample margin for slower CI hosts.
    assert elapsed < 2.0, f"planning took {elapsed:.1f}s"


# The rumi file header is distinct from TIFF and BigTIFF signatures.

def test_the_file_header_is_rumis_own(tmp_path):
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf))
    head = open(path, "rb").read(16)

    assert head[:4] == b"RUMI" == bytes.fromhex("52554d49")
    magic, version, reserved = struct.unpack_from("<IHH", head, 0)
    assert (magic, version, reserved) == (FILE_MAGIC, 1, 0)
    assert struct.unpack_from("<Q", head, 8)[0] == IFD_OFFSET
    # It contains neither a TIFF byte-order mark nor a TIFF version.
    assert head[:2] not in (b"II", b"MM")
    assert struct.unpack_from("<H", head, 2)[0] not in (42, 43)


@pytest.mark.parametrize("at, value, because", [
    (0, b"II+\x00", "not a rumi file"),        # BigTIFF signature
    (0, b"RUMJ", "not a rumi file"),           # invalid rumi magic
    (4, struct.pack("<H", 2), "file version"),
    (6, struct.pack("<H", 1), "reserved"),
    (8, struct.pack("<Q", 24), "IFD at byte"),
])
def test_a_foreign_file_header_is_refused(tmp_path, at, value, because):
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf))
    blob = bytearray(open(path, "rb").read())
    blob[at:at + len(value)] = value
    bad = tmp_path / "bad.rumi"
    bad.write_bytes(blob)
    with pytest.raises(ValueError, match=because):
        rumi.info(source=bad)


def test_an_inline_value_leaves_no_room_for_a_second_spelling(tmp_path):
    """Unused bytes in an inline IFD value must be zero."""
    tf = make_frame()
    path = tmp_path / "a.rumi"
    write_frames(path, tf["compressed"], tf, **labels(tf))
    blob = open(path, "rb").read()
    (first,) = struct.unpack_from("<Q", blob, 8)
    (count,) = struct.unpack_from("<Q", blob, first)
    at_256 = None
    for i in range(count):
        pos = first + 8 + 20 * i
        tag, type_, n = struct.unpack_from("<HHQ", blob, pos)
        size = TYPE_SIZE[type_] * n
        if size <= 8:
            assert blob[pos + 12 + size:pos + 20] == b"\x00" * (8 - size), tag
        if tag == 256:
            at_256 = pos + 12 + size       # tag 256 is a LONG, 4 of 8 bytes
    assert at_256 is not None

    dirty = bytearray(blob)
    dirty[at_256] = 0xAB
    bad = tmp_path / "bad.rumi"
    bad.write_bytes(dirty)
    with pytest.raises(ValueError, match="inline bytes"):
        rumi.info(source=bad)


def test_the_blob_a_writer_returns_is_the_one_the_file_yields(tmp_path):
    """The writer returns the header rebuilt from the finalized file."""
    for kw in ({}, {"transform": NORTH_UP, "crs": UTM18S},
               {"time": [("2024-08-01", "2024-09-01")]}):
        tf = make_frame()
        path = tmp_path / "a.rumi"
        written = write_frames(path, tf["compressed"], tf, **{**labels(tf), **kw})
        assert written == rumi.info(source=path).header


# Derived frame sizes must reject uint64 multiplication overflow.

def test_a_frame_size_that_wraps_uint64_is_refused():
    """Reject a decoded frame size whose factors multiply to 2**64."""
    from rumi._native import _Spec
    raw = struct.pack("<IHIIIHHHBBBIB", 0x45564F4C, 1, 65535, 65535, 32768,
                      32768, 32768, 32768, 128, 6, 3, 1, 0)
    assert 32768 * 32768 * 16 * 32768 * 32768 == 2 ** 64
    with pytest.raises(ValueError, match="overflow"):
        _Spec(raw)


def test_more_steps_than_a_read_can_name_are_refused():
    """Require an explicit selection when time_count exceeds int indexing."""
    from rumi._ffi import ffi, lib
    from rumi._native import _Spec
    # Keep frame allocation small while time_count exceeds the int index range.
    spec = _Spec(blob(1, 1, 1, steps=1 << 30, unit=1, bits=8))
    out = ffi.new("rumi_range**")
    count = ffi.new("size_t*")
    rc = lib.rumi_plan_ranges(spec.handle, ffi.NULL, 0, ffi.NULL, 0,
                              0, 1, 0, 1, out, count)
    assert rc == lib.RUMI_ERR_INVALID
    assert "pass the steps you want" in ffi.string(lib.rumi_last_error()).decode()
    # Explicitly selecting a representable step remains valid.
    one = ffi.new("int[]", [1])
    assert lib.rumi_plan_ranges(spec.handle, one, 1, ffi.NULL, 0,
                                0, 1, 0, 1, out, count) == lib.RUMI_OK
    lib.rumi_free(out[0])


@pytest.mark.parametrize("because, mutate", [
    ("element 8", lambda e: e.__setitem__(
        34264, (DOUBLE, [*e[34264][1][:8], 7.0, *e[34264][1][9:]]))),
    ("element 2", lambda e: e.__setitem__(
        34264, (DOUBLE, [*e[34264][1][:2], 7.0, *e[34264][1][3:]]))),
    ("element 15", lambda e: e.__setitem__(
        34264, (DOUBLE, [*e[34264][1][:15], 2.0]))),
    ("key_id, 0, 1, value", lambda e: e.__setitem__(
        34735, (SHORT, [*e[34735][1][:5], 9, *e[34735][1][6:]]))),
    ("key_id, 0, 1, value", lambda e: e.__setitem__(
        34735, (SHORT, [*e[34735][1][:6], 4, *e[34735][1][7:]]))),
])
def test_georeferencing_fields_have_one_legal_shape(tmp_path, because, mutate):
    """Reject non-canonical fixed entries in either georeferencing tag."""
    tiles = [b"\x01\x02\x03\x04"]
    entries = spec_entries(16, 16, 16, 1, tiles, unit=0, time=1)
    mutate(entries)
    path = tmp_path / "geo.rumi"
    path.write_bytes(build_file(entries, tiles))
    with pytest.raises(ValueError, match=because):
        rumi.info(source=path)


def test_a_decoded_bool_frame_contains_only_zero_or_one(tmp_path):
    """The one-bit file encoding still occupies one decoded byte."""
    geozl = pytest.importorskip("geozl")
    for bad in (None, 0, 37):
        buf = np.ones((16, 16), np.uint8)
        if bad is not None:
            buf.flat[bad] = 0x03
        payload = geozl.compress(buf, graph=geozl.graph(buf, "planar>zigzag>zstd"))
        entries = spec_entries(16, 16, 16, 1, [payload], bits=1, fmt=1,
                               unit=0, time=1)
        path = tmp_path / f"{bad}.rumi"
        path.write_bytes(build_file(entries, [payload]))
        header = rumi.info(source=path).header
        if bad is None:
            assert np.unique(rumi.read(path, header)) == [True]
        else:
            with pytest.raises(OSError, match=f"byte {bad} of a decoded bool "
                                              "frame is neither 0 nor 1"):
                rumi.read(path, header)


@pytest.mark.parametrize("dtype", list(_DTYPES.values()), ids=lambda dtype: dtype.name)
def test_every_registered_dtype_reaches_torch_exactly(tmp_path, dtype):
    """The registry is the intersection of Rumi storage, DLPack, and Torch."""
    geozl = pytest.importorskip("geozl")
    torch = pytest.importorskip("torch")
    raw = np.zeros((1, 16 * dtype.itemsize // dtype.component_size),
                   dtype=f"u{dtype.component_size}")
    payload = geozl.compress(raw, graph=geozl.graph(raw, "id>zstd"))
    entries = spec_entries(4, 4, 4, 1, [payload], bits=dtype.bits,
                           fmt=dtype.sample_format, unit=0, time=1)
    path = tmp_path / f"{dtype.name}.rumi"
    path.write_bytes(build_file(entries, [payload]))
    header = rumi.info(source=path).header

    result = rumi.read(path, header, framework="torch")
    assert result.dtype == getattr(torch, dtype.name)
    assert result.shape == (1, 4, 4)
    assert result.numel() == 16

    if dtype.numpy_dtype is None:
        with pytest.raises(TypeError, match="NumPy cannot represent"):
            rumi.read(path, header)
    else:
        assert rumi.read(path, header).dtype.type is dtype.numpy_dtype


_NON_NUMPY_DTYPES = [dtype for dtype in _DTYPES.values()
                     if dtype.numpy_dtype is None]


def make_dtype_file(tmp_path, dtype, name=None):
    """Build a dtype fixture from its file encoding, without a NumPy shim."""
    geozl = pytest.importorskip("geozl")
    rng = np.random.default_rng(7)
    raw = rng.integers(0, 256, 16 * dtype.itemsize, dtype=np.uint8)
    components = raw.view(f"u{dtype.component_size}").reshape(1, -1)
    payload = geozl.compress(
        components, graph=geozl.graph(components, "id>zstd"))
    entries = spec_entries(4, 4, 4, 1, [payload], bits=dtype.bits,
                           fmt=dtype.sample_format, unit=0, time=1)
    path = tmp_path / f"{name or dtype.name}.rumi"
    path.write_bytes(build_file(entries, [payload]))
    return path, rumi.info(source=path).header, raw


@pytest.fixture(params=_NON_NUMPY_DTYPES, ids=lambda dtype: dtype.name)
def non_numpy_file(request, tmp_path):
    dtype = request.param
    path, header, raw = make_dtype_file(tmp_path, dtype)
    return path, header, dtype, raw


def test_numpy_refuses_an_unsupported_dtype_before_opening_the_source(
        non_numpy_file):
    _path, header, dtype, _raw = non_numpy_file
    with pytest.raises(
            TypeError, match=rf"NumPy cannot represent rumi dtype {dtype.name}"):
        rumi.read("does-not-exist.rumi", header)


def test_numpy_checks_every_batch_dtype_before_opening_sources(
        tmp_path, non_numpy_file):
    _path, non_numpy_header, non_numpy_dtype, _raw = non_numpy_file
    ordinary = _DTYPES[3]
    _ordinary_path, ordinary_header, _raw = make_dtype_file(
        tmp_path, ordinary, "ordinary")
    with pytest.raises(
            TypeError, match=rf"NumPy cannot represent.*{non_numpy_dtype.name}"):
        rumi.read_many(
            ["missing-one.rumi", "missing-two.rumi"],
            [ordinary_header, non_numpy_header],
            windows=[(0, 0, 4, 4), (0, 0, 4, 4)],
        )


def test_a_non_numpy_dlpack_result_survives_a_numpy_refusal(non_numpy_file):
    torch = pytest.importorskip("torch")
    path, header, dtype, raw = non_numpy_file
    result = rumi.read(path, header, framework="dlpack")
    with pytest.raises(TypeError, match="NumPy cannot represent"):
        result.numpy()
    tensor = result.torch()
    assert tensor.dtype == getattr(torch, dtype.name)
    assert np.array_equal(tensor.view(torch.uint8).numpy().reshape(-1), raw)


def test_a_non_numpy_dtype_reaches_torch_byte_for_byte(non_numpy_file):
    torch = pytest.importorskip("torch")
    path, header, dtype, raw = non_numpy_file
    tensor = rumi.read(path, header, framework="torch")
    assert tensor.dtype == getattr(torch, dtype.name)
    assert np.array_equal(tensor.view(torch.uint8).numpy().reshape(-1), raw)


def test_jax_receives_the_dlpack_producer(tmp_path, monkeypatch):
    dtype = _DTYPES[3]
    path, header, _raw = make_dtype_file(tmp_path, dtype, "jax-producer")

    def consume(value):
        assert isinstance(value, rumi.RumiArray)
        return types.SimpleNamespace(dtype=types.SimpleNamespace(name="uint16"))

    fake = types.SimpleNamespace(
        config=types.SimpleNamespace(x64_enabled=False),
        dlpack=types.SimpleNamespace(from_dlpack=consume),
    )
    monkeypatch.setitem(sys.modules, "jax", fake)
    result = rumi.read(path, header, framework="jax")
    assert result.dtype.name == "uint16"


def test_tensorflow_receives_a_legacy_capsule(tmp_path, monkeypatch):
    dtype = _DTYPES[3]
    path, header, _raw = make_dtype_file(tmp_path, dtype, "tensorflow-capsule")

    def consume(value):
        assert type(value).__name__ == "PyCapsule"
        return types.SimpleNamespace(dtype=types.SimpleNamespace(name="uint16"))

    fake = types.SimpleNamespace(experimental=types.SimpleNamespace(
        dlpack=types.SimpleNamespace(from_dlpack=consume)))
    monkeypatch.setitem(sys.modules, "tensorflow", fake)
    result = rumi.read(path, header, framework="tensorflow")
    assert result.dtype.name == "uint16"


@pytest.mark.parametrize("framework,dtype_name", [
    ("jax", "complex32"),
    ("tensorflow", "float8_e4m3fn"),
])
def test_framework_dtype_refusal_precedes_source_opening(
        tmp_path, monkeypatch, framework, dtype_name):
    dtype = next(value for value in _DTYPES.values()
                 if value.name == dtype_name)
    _path, header, _raw = make_dtype_file(tmp_path, dtype, framework)
    if framework == "jax":
        fake = types.SimpleNamespace(
            config=types.SimpleNamespace(x64_enabled=False))
    else:
        fake = types.SimpleNamespace()
    monkeypatch.setitem(sys.modules, framework, fake)
    with pytest.raises(TypeError, match=rf"cannot represent.*{dtype_name}"):
        rumi.read("does-not-exist.rumi", header, framework=framework)


def test_jax_x64_is_an_explicit_requirement(tmp_path, monkeypatch):
    dtype = _DTYPES[7]
    _path, header, _raw = make_dtype_file(tmp_path, dtype, "jax-x64")
    fake = types.SimpleNamespace(
        config=types.SimpleNamespace(x64_enabled=False))
    monkeypatch.setitem(sys.modules, "jax", fake)
    with pytest.raises(TypeError, match="jax_enable_x64 is disabled"):
        rumi.read("does-not-exist.rumi", header, framework="jax")


_JAX_INTEGRATION_DTYPES = [
    dtype for dtype in _DTYPES.values()
    if dtype.name in {
        "uint8", "uint16", "uint32", "int8", "int16", "int32",
        "uint64", "int64", "float16", "float32", "float64", "complex64",
        "complex128", "bfloat16", "bool",
    }
]
_TENSORFLOW_INTEGRATION_DTYPES = [
    dtype for dtype in _DTYPES.values()
    if dtype.name in {
        "uint8", "uint16", "uint32", "uint64", "int8", "int16", "int32",
        "int64", "float16", "float32", "float64", "complex64", "complex128",
        "bfloat16", "bool",
    }
]


def make_zero_dtype_file(tmp_path, dtype, name):
    geozl = pytest.importorskip("geozl")
    raw = np.zeros((1, 16 * dtype.itemsize // dtype.component_size),
                   dtype=f"u{dtype.component_size}")
    payload = geozl.compress(raw, graph=geozl.graph(raw, "id>zstd"))
    entries = spec_entries(4, 4, 4, 1, [payload], bits=dtype.bits,
                           fmt=dtype.sample_format, unit=0, time=1)
    path = tmp_path / f"{name}-{dtype.name}.rumi"
    path.write_bytes(build_file(entries, [payload]))
    return path, rumi.info(source=path).header


@pytest.mark.parametrize("dtype", _JAX_INTEGRATION_DTYPES,
                         ids=lambda dtype: dtype.name)
def test_jax_integration(tmp_path, dtype):
    jax = pytest.importorskip("jax")
    if dtype.name in {"uint64", "int64", "float64", "complex128"} \
            and not jax.config.x64_enabled:
        pytest.skip("JAX x64 is disabled")
    path, header = make_zero_dtype_file(tmp_path, dtype, "jax")
    result = rumi.read(path, header, framework="jax")
    assert isinstance(result, jax.Array)
    assert result.dtype.name == dtype.name


@pytest.mark.parametrize("dtype", _TENSORFLOW_INTEGRATION_DTYPES,
                         ids=lambda dtype: dtype.name)
def test_tensorflow_integration(tmp_path, dtype):
    tf = pytest.importorskip("tensorflow")
    path, header = make_zero_dtype_file(tmp_path, dtype, "tensorflow")
    result = rumi.read(path, header, framework="tensorflow")
    assert isinstance(result, tf.Tensor)
    assert result.dtype.name == dtype.name


def test_a_rejected_capsule_keeps_the_consumer_error(tmp_path):
    uint16 = next(dtype for dtype in _DTYPES.values() if dtype.name == "uint16")
    path, header, _raw = make_dtype_file(tmp_path, uint16)
    result = rumi.read(path, header, framework="dlpack")
    result._tensor.dl_tensor.dtype.code = 255  # invalid DLPack dtype
    with pytest.raises((BufferError, RuntimeError, TypeError, ValueError)):
        np.from_dlpack(result)


@pytest.mark.parametrize("dtype, component", [(np.complex128, np.float64),
                                              (np.complex64, np.float32)])
@pytest.mark.parametrize("pattern", ["b (row h) (col w) -> row col b (h w)",
                                     "b (row h) (col w) -> row col (b h w)"])
def test_a_complex_frame_may_decode_as_its_components(tmp_path, dtype, component,
                                                      pattern):
    """OpenZL numeric elements stop at 8 bytes, below a complex128 sample."""
    geozl = pytest.importorskip("geozl")
    rng = np.random.default_rng(8)
    data = (rng.normal(size=(2, 40, 50))
            + 1j * rng.normal(size=(2, 40, 50))).astype(dtype)
    tf = rumi.frames(data, pattern, 16)
    for t in tf:
        parts = t.data.view(component)
        t.compressed = geozl.compress(parts, graph=geozl.graph(parts, "planar>zigzag>zstd"))
    path = tmp_path / "complex.rumi"
    header = rumi.write(path, tf, **labels(tf))

    assert np.array_equal(rumi.read(path, header), data)
    assert np.array_equal(rumi.read(path, header, bands=[1], window=(5, 7, 30, 30)),
                          data[[1], 5:35, 7:37])
    batch = rumi.read_many([path, path], [header, header],
                           windows=[(0, 0, 16, 16), (20, 30, 16, 16)])
    assert np.array_equal(batch[1], data[:, 20:36, 30:46])


@pytest.mark.parametrize("dtype, view, widths", [(np.complex128, np.float32, "16 or 8"),
                                                 (np.complex128, np.uint8, "16 or 8"),
                                                 (np.uint16, np.uint8, "2")])
def test_a_frame_of_another_width_is_refused(tmp_path, dtype, view, widths):
    """Only the sample width, or a complex component width, decodes."""
    geozl = pytest.importorskip("geozl")
    data = np.arange(2 * 16 * 16).astype(dtype).reshape(2, 16, 16)
    tf = rumi.frames(data, "b (row h) (col w) -> row col (b h w)", 16)
    for t in tf:
        raw = t.data.view(view)
        t.compressed = geozl.compress(raw, graph=geozl.graph(raw, "id>zstd"))
    path = tmp_path / "wide.rumi"
    header = rumi.write(path, tf, **labels(tf))
    with pytest.raises(OSError, match=f"expected numeric width {widths}, size"):
        rumi.read(path, header)


def test_an_undefined_crs_carries_the_matrix_the_spec_fixes(tmp_path):
    """Undefined CRS requires the fixed transformation matrix."""
    tiles = [b"\x01\x02\x03\x04"]
    entries = spec_entries(16, 16, 16, 1, tiles, unit=0, time=1, model=0,
                           epsg=0, transform=(1.0, 0.0, 0.0, 0.0, 1.0, 0.0))
    path = tmp_path / "none.rumi"
    path.write_bytes(build_file(entries, tiles))
    assert rumi.info(source=path).frames == 1

    entries[34264] = (DOUBLE, [30.0, *entries[34264][1][1:]])
    bad = tmp_path / "none-but-placed.rumi"
    bad.write_bytes(build_file(entries, tiles))
    with pytest.raises(ValueError, match="undefined CRS carries"):
        rumi.info(source=bad)


def test_a_bool_window_reads_like_any_other(tmp_path):
    geozl = pytest.importorskip("geozl")
    src = (np.arange(32 * 32, dtype=np.uint8) & 1).reshape(32, 32)
    payloads = [geozl.compress(t, graph=geozl.graph(t, "planar>zigzag>zstd"))
                for t in (np.ascontiguousarray(src[r * 16:(r + 1) * 16,
                                                   c * 16:(c + 1) * 16])
                          for r in range(2) for c in range(2))]
    entries = spec_entries(32, 32, 16, 1, payloads, bits=1, fmt=1, unit=0, time=1)
    path = tmp_path / "bool.rumi"
    path.write_bytes(build_file(entries, payloads))
    header = rumi.info(source=path).header

    assert np.array_equal(np.asarray(rumi.read(path, header))[0], src)
    for y, x in (((0, 16), (16, 32)), ((8, 24), (4, 28)), ((13, 31), (2, 30))):
        got = np.asarray(rumi.read(
            path, header,
            window=(y[0], x[0], y[1] - y[0], x[1] - x[0])))
        assert np.array_equal(got[0], src[y[0]:y[1], x[0]:x[1]]), (y, x)


def test_a_file_hands_back_the_georeferencing_it_was_given(tmp_path):
    """Read georeferencing from the IFD after a writer round trip."""
    for kw, want in (
        ({"transform": NORTH_UP, "crs": UTM18S},
         (NORTH_UP, UTM18S, False)),
        ({"transform": ROTATED, "crs": UTM18S, "pixel_is_point": True},
         (ROTATED, UTM18S, True)),
        ({}, (None, None, False)),
    ):
        tf = make_frame()
        path = tmp_path / "geo.rumi"
        write_frames(path, tf["compressed"], tf, **labels(tf), **kw)
        got = rumi.info(source=path)
        assert got.crs == want[1]
        assert got.pixel_is_point == want[2]
        assert got.transform == want[0]


def test_a_bool_batch_reads_through_dlpack(tmp_path):
    geozl = pytest.importorskip("geozl")
    paths, headers, want = [], [], []
    for i in range(3):
        buf = np.full((16, 16), i % 2, np.uint8)
        payload = geozl.compress(buf, graph=geozl.graph(buf, "planar>zigzag>zstd"))
        entries = spec_entries(16, 16, 16, 1, [payload], bits=1, fmt=1,
                               unit=0, time=1)
        path = tmp_path / f"bool{i}.rumi"
        path.write_bytes(build_file(entries, [payload]))
        paths.append(path)
        headers.append(rumi.info(source=path).header)
        want.append(buf)

    got = np.asarray(rumi.read_many(
        paths, headers, windows=[(0, 0, 16, 16)] * len(paths)))
    assert np.array_equal(got[:, 0], np.stack(want))
    picked = np.asarray(rumi.read_many(
        [paths[2], paths[0]], [headers[2], headers[0]],
        windows=[(0, 0, 16, 16)] * 2))
    assert np.array_equal(picked[:, 0], np.stack([want[2], want[0]]))
