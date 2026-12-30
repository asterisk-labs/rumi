"""Check that CFFI declarations match the public C ABI."""

import ast
import re
from pathlib import Path

import pytest

_ROOT = Path(__file__).resolve().parents[3]
_HEADER = _ROOT / "core" / "include" / "rumi" / "rumi.h"
_DTYPES = _HEADER.with_name("rumi_dtypes.def")
_FFI_SOURCE = _ROOT / "bindings" / "python" / "rumi" / "_ffi.py"

if not _HEADER.exists():
    pytest.skip("no C header next to the package", allow_module_level=True)

# A declaration, not a definition. Return types may end in one or more stars
# and may be placed on the line before the function name.
_DECL = re.compile(
    r"([A-Za-z_][\w \t\n]*?)\s*((?:\*\s*)*)(\w+)\s*\(([^;{)]*)\)\s*;",
    re.MULTILINE,
)
_DROP = re.compile(r"\b(RUMI_API|restrict|__restrict|const|static|inline)\b")
_NOT_A_TYPE = {"return", "if", "while", "for", "switch", "sizeof", "typedef"}
_TYPEDEF_BLOCK = re.compile(
    r"typedef\s+(enum|struct)\s*(?:\w+)?\s*\{(.*?)\}\s*(\w+)\s*;",
    re.DOTALL,
)

# Public signatures covered by the ABI compatibility check. Update this list
# only for an intentional API change.
_PUBLIC_API = r"""
int rumi_api_version(void);
const char* rumi_version_string(void);
int rumi_openzl_format_version(void);
const char* rumi_last_error(void);
void rumi_clear_error(void);
void rumi_free(void* ptr);
rumi_status rumi_set_num_threads(int n);
rumi_status rumi_get_num_threads(int* out);
rumi_status rumi_set_checksum_verification(int on);
rumi_status rumi_get_checksum_verification(int* out);
size_t rumi_dtype_info_size(void);
size_t rumi_dtype_registry(const rumi_dtype_info** out);
rumi_status rumi_compile_layout(const char* pattern, int64_t n, int64_t t,
                                int64_t b, int64_t y, int64_t x,
                                rumi_layout* out);
rumi_status rumi_spec_parse(const unsigned char* blob, size_t blob_size,
                            rumi_spec** out);
void rumi_spec_destroy(rumi_spec* spec);
rumi_status rumi_spec_header(const rumi_spec* spec, rumi_header* out);
rumi_status rumi_source_file(const char* path, rumi_source** out);
rumi_status rumi_source_memory(const void* data, size_t size,
                               rumi_source** out);
void rumi_source_free(rumi_source* src);
rumi_status rumi_info(rumi_source* source, const unsigned char* header,
                      size_t header_size, rumi_metadata* out);
void rumi_metadata_free(rumi_metadata* metadata);
rumi_status rumi_plan_ranges(const rumi_spec* spec, const int* times,
                             size_t n_times, const int* bands,
                             size_t n_bands, int y_off, int y_size, int x_off,
                             int x_size, rumi_range** out, size_t* out_count);
rumi_status rumi_read(rumi_source* src, const rumi_spec* spec,
                      const int* times, size_t n_times,
                      const int* bands, size_t n_bands, int y_off, int y_size,
                      int x_off, int x_size, const char* pattern,
                      void* dst, size_t dst_size);
typedef struct rumi_gpu rumi_gpu;
int rumi_gpu_available(int device_type);
rumi_status rumi_gpu_create(int device_type, int device, size_t threads,
                            size_t max_decoded_bytes, rumi_gpu** out);
rumi_status rumi_gpu_create_sycl(const void* queue, size_t threads,
                                 size_t max_decoded_bytes, rumi_gpu** out);
void rumi_gpu_destroy(rumi_gpu* gpu);
rumi_status rumi_gpu_synchronize(rumi_gpu* gpu);
rumi_status rumi_gpu_current_device(int device_type, int* out);
rumi_status rumi_read_gpu(rumi_gpu* gpu, rumi_source* src,
                          const rumi_spec* spec,
                          const int* times, size_t n_times,
                          const int* bands, size_t n_bands,
                          int y_off, int y_size, int x_off, int x_size,
                          const char* pattern, void* dst, size_t dst_size,
                          void* stream, int decode_backend);
rumi_status rumi_read_gpu_dlpack(rumi_gpu* gpu, rumi_source* src,
                                 const rumi_spec* spec,
                                 const int* times, size_t n_times,
                                 const int* bands, size_t n_bands,
                                 int y_off, int y_size, int x_off, int x_size,
                                 const char* pattern, int decode_backend,
                                 DLManagedTensorVersioned** out);
rumi_status rumi_read_dlpack(rumi_source* src, const rumi_spec* spec,
                             const int* times, size_t n_times,
                             const int* bands, size_t n_bands, int y_off,
                             int y_size, int x_off, int x_size,
                             const char* pattern,
                             DLManagedTensorVersioned** out);
rumi_status rumi_read_many(const rumi_read_item* items, size_t n_items,
                           const int* times, size_t n_times,
                           const int* bands, size_t n_bands,
                           int y_size, int x_size, const char* pattern,
                           void* dst, size_t dst_size);
rumi_status rumi_read_many_gpu(rumi_gpu* gpu,
                               const rumi_read_item* items, size_t n_items,
                               const int* times, size_t n_times,
                               const int* bands, size_t n_bands,
                               int y_size, int x_size, const char* pattern,
                               void* dst, size_t dst_size, void* stream,
                               int decode_backend);
rumi_status rumi_read_many_gpu_dlpack(rumi_gpu* gpu,
                                      const rumi_read_item* items,
                                      size_t n_items,
                                      const int* times, size_t n_times,
                                      const int* bands, size_t n_bands,
                                      int y_size, int x_size,
                                      const char* pattern, int decode_backend,
                                      DLManagedTensorVersioned** out);
rumi_status rumi_read_many_dlpack(const rumi_read_item* items, size_t n_items,
                                  const int* times, size_t n_times,
                                  const int* bands, size_t n_bands,
                                  int y_size, int x_size, const char* pattern,
                                  DLManagedTensorVersioned** out);
rumi_status rumi_read_layout(const rumi_spec* spec,
                             const int* times, size_t n_times,
                             const int* bands, size_t n_bands,
                             int y_off, int y_size, int x_off, int x_size,
                             const char* pattern, rumi_layout* out,
                             size_t* out_bytes);
rumi_status rumi_read_many_layout(const rumi_read_item* items, size_t n_items,
                                  const int* times, size_t n_times,
                                  const int* bands, size_t n_bands,
                                  int y_size, int x_size, const char* pattern,
                                  rumi_layout* out, size_t* out_bytes);
void rumi_dlpack_free(DLManagedTensorVersioned* t);
rumi_status rumi_dlpack_wait(DLManagedTensorVersioned* t, void* stream);
DLManagedTensor* rumi_dlpack_legacy(DLManagedTensorVersioned* t);
void rumi_dlpack_legacy_free(DLManagedTensor* t);
void rumi_dlpack_capsule_api(rumi_capsule_is_valid_fn is_valid,
                             rumi_capsule_pointer_fn pointer);
void rumi_dlpack_capsule_destructor(void* capsule);
rumi_status rumi_geozl_chain_check(const rumi_geozl_codec* chain,
                                   size_t length);
rumi_status rumi_geozl_product(const char* name, double rmse,
                               rumi_geozl_codec* out);
rumi_status rumi_geozl_compress(const rumi_geozl_codec* chain, size_t length,
                                rumi_dtype dtype, const size_t* shape,
                                size_t ndim, const void* tile,
                                unsigned char** out_frame, size_t* out_size);
rumi_status rumi_write(const char* path, const rumi_write_desc* desc,
                       const unsigned char* const* frames,
                       const size_t* sizes, size_t frame_count,
                       unsigned char** out_blob, size_t* out_size);
rumi_status rumi_write_base_offset(const rumi_write_desc* desc, uint64_t* out);
rumi_status rumi_frame_start(uint32_t samples_per_pixel, uint64_t frame_count,
                             uint64_t* out);
const char* rumi_axis_name(uint8_t axis);
rumi_status rumi_check_samples(const void* data, size_t n_bytes,
                               rumi_dtype dtype);
rumi_status rumi_geokeys(uint32_t epsg, int pixel_is_point,
                         unsigned char** out_dir, size_t* out_dir_size,
                         unsigned char** out_dbl, size_t* out_dbl_size,
                         unsigned char** out_ascii, size_t* out_ascii_size);
uint16_t rumi_epsg_model(uint32_t epsg);
"""

_PUBLIC_TYPES = r"""
typedef enum {
    RUMI_OK = 0, RUMI_ERR_INVALID = 1, RUMI_ERR_IO = 2,
    RUMI_ERR_PARSE = 3, RUMI_ERR_FORMAT = 4, RUMI_ERR_DECODE = 5,
    RUMI_ERR_OOM = 6, RUMI_ERR_UNSUPPORTED = 7, RUMI_ERR_STATE = 8,
    RUMI_ERR_INTERNAL = 99
} rumi_status;
typedef struct {
    uint8_t code; uint8_t sample_format; uint8_t bits; uint8_t storage_bytes;
    uint8_t component_bytes; uint8_t dl_code; uint8_t dl_bits;
    uint16_t dl_lanes; const char* name; const char* numpy;
} rumi_dtype_info;
typedef struct {
    uint32_t image_width; uint32_t image_length; uint32_t time_count;
    uint16_t tile_width;
    uint16_t tile_length; uint16_t samples_per_pixel; uint8_t bits_per_sample;
    uint8_t sample_format; uint8_t frame_unit; uint32_t tiles_across;
    uint32_t tiles_down; uint64_t base_frame_offset; rumi_dtype dtype;
} rumi_header;
typedef struct {
    rumi_header fields; unsigned char* blob; size_t blob_size;
    int has_source; double transform[6]; uint32_t epsg;
    int pixel_is_point; char** band_texts; size_t band_text_count;
    uint8_t time_type; int64_t* time; size_t time_coords;
    char* crs_projjson;
} rumi_metadata;
typedef struct {
    int64_t shape[5]; int ndim; int64_t stride[5]; int native;
} rumi_layout;
typedef struct { uint64_t offset; uint64_t length; } rumi_range;
typedef struct {
    rumi_source* source; const rumi_spec* spec; int y_off; int x_off;
} rumi_read_item;
typedef enum {
    RUMI_GEOZL_NODATA = 0, RUMI_GEOZL_QUANT_LINEAR = 1,
    RUMI_GEOZL_QUANT_LOG = 2, RUMI_GEOZL_QUANT_SQRT = 3,
    RUMI_GEOZL_DELTA = 4, RUMI_GEOZL_PLANAR = 5, RUMI_GEOZL_MED = 6,
    RUMI_GEOZL_AVERAGE = 7, RUMI_GEOZL_WP_STATIC = 8,
    RUMI_GEOZL_CATEGORICAL = 9, RUMI_GEOZL_SPARSE = 10, RUMI_GEOZL_PFOR = 11,
    RUMI_GEOZL_LANES = 12, RUMI_GEOZL_WAVELET = 13, RUMI_OPENZL_ZIGZAG = 100,
    RUMI_OPENZL_DELTA_INT = 101, RUMI_OPENZL_DIVIDE_BY = 102,
    RUMI_OPENZL_RANGE_PACK = 103, RUMI_OPENZL_TRANSPOSE_SPLIT = 104,
    RUMI_OPENZL_TOKENIZE_NUMERIC = 105, RUMI_OPENZL_FLOAT16_DECONSTRUCT = 106,
    RUMI_OPENZL_BFLOAT16_DECONSTRUCT = 107,
    RUMI_OPENZL_FLOAT32_DECONSTRUCT = 108, RUMI_OPENZL_ENTROPY = 109,
    RUMI_OPENZL_HUFFMAN = 110, RUMI_OPENZL_FSE = 111, RUMI_OPENZL_ZSTD = 112,
    RUMI_OPENZL_FIELD_LZ = 113, RUMI_OPENZL_BITPACK = 114,
    RUMI_OPENZL_FLATPACK = 115, RUMI_OPENZL_CONSTANT = 116,
    RUMI_OPENZL_COMPRESS = 117, RUMI_OPENZL_STORE = 118
} rumi_geozl_kind;
typedef struct {
    unsigned char numPlanes; unsigned char planes[8];
    unsigned char predictedBy; double rmse;
} rumi_geozl_group;
typedef struct {
    int kind; int axis; double error; double a; double b; uint64_t nodata;
    uint64_t divisor; int level; int sort; size_t numGroups;
    rumi_geozl_group groups[8];
} rumi_geozl_codec;
typedef struct {
    uint32_t image_width; uint32_t image_length; uint32_t time_count;
    uint16_t tile_size;
    uint16_t samples_per_pixel; rumi_dtype dtype; const double* transform;
    uint32_t epsg; int pixel_is_point; uint8_t frame_unit;
    const char* const* band_texts; uint64_t band_text_count;
    uint8_t time_type; const int64_t* time; uint64_t time_coords;
    const char* crs_projjson;
} rumi_write_desc;
"""

_DTYPE_CODES = {
    "UNKNOWN": 0,
    "UINT8": 1, "INT8": 2, "UINT16": 3, "INT16": 4,
    "UINT32": 5, "INT32": 6, "UINT64": 7, "INT64": 8,
    "FLOAT16": 9, "FLOAT32": 10, "FLOAT64": 11,
    "COMPLEX32": 14, "COMPLEX64": 15, "COMPLEX128": 16,
    "FLOAT8_E4M3FN": 17, "FLOAT8_E5M2": 18, "BFLOAT16": 19,
    "BOOL": 24, "FLOAT8_E8M0FNU": 25,
    "FLOAT8_E4M3FNUZ": 29, "FLOAT8_E5M2FNUZ": 30,
}
_RESERVED_DTYPE_CODES = {12, 13, 20, 21, 22, 23, 26, 27, 28}


def _strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.DOTALL)
    text = re.sub(r"//[^\n]*", " ", text)
    # A multiline return-type regex must not absorb #define tokens that happen
    # to precede a declaration.
    kept = []
    skipping_directive = False
    for line in text.splitlines():
        if skipping_directive or line.lstrip().startswith("#"):
            skipping_directive = line.rstrip().endswith("\\")
            continue
        kept.append(line)
    return "\n".join(kept)


def _tokens(text: str) -> list[str]:
    """Make stars separate tokens so `void *x` and `void* x` agree."""
    return re.sub(r"\*", " * ", _DROP.sub(" ", text)).split()


def _params(text: str) -> tuple[str, ...]:
    text = re.sub(r"\b(\w+)\s*\[[^\]]*\]", r"* \1", text)
    out = []
    for part in text.split(","):
        tokens = _tokens(part)
        if not tokens or tokens == ["void"]:
            continue
        if len(tokens) > 1 and re.fullmatch(r"\w+", tokens[-1]):
            tokens = tokens[:-1]
        out.append(" ".join(tokens))
    return tuple(out)


def _declarations(text: str) -> dict[str, tuple[str, tuple[str, ...]]]:
    found = {}
    for return_type, stars, name, params in _DECL.findall(_strip_comments(text)):
        tokens = _tokens(return_type) + _tokens(stars)
        if not tokens or tokens[0] in _NOT_A_TYPE:
            continue
        found[name] = (" ".join(tokens), _params(params))
    return found


def _typedef_blocks(text: str) -> dict[str, tuple[str, str]]:
    found = {}
    for kind, body, name in _TYPEDEF_BLOCK.findall(_strip_comments(text)):
        normalized = re.sub(r"([*;{},\[\]=])", r" \1 ", _DROP.sub(" ", body))
        found[name] = (kind, " ".join(normalized.split()))
    return found


def _cdef_text() -> str:
    tree = ast.parse(_FFI_SOURCE.read_text())
    for node in tree.body:
        if isinstance(node, ast.Assign):
            if any(isinstance(target, ast.Name) and target.id == "_CDEF"
                   for target in node.targets):
                value = ast.literal_eval(node.value)
                assert isinstance(value, str)
                return value
    raise AssertionError("_ffi.py has no literal _CDEF assignment")


@pytest.fixture(scope="module")
def c_declarations():
    return _declarations(_HEADER.read_text())


@pytest.fixture(scope="module")
def cdef_declarations():
    return _declarations(_cdef_text())


def test_the_cdef_is_not_empty(cdef_declarations, c_declarations):
    assert len(cdef_declarations) >= 20
    assert len(c_declarations) > len(cdef_declarations)


def test_every_declared_symbol_exists_in_the_header(cdef_declarations,
                                                    c_declarations):
    missing = sorted(set(cdef_declarations) - set(c_declarations))
    assert not missing, f"declared in _ffi.py but not rumi.h: {missing}"


def test_every_cdef_signature_matches_the_header(cdef_declarations,
                                                 c_declarations):
    drift = []
    for name, signature in sorted(cdef_declarations.items()):
        current = c_declarations.get(name)
        if current is not None and signature != current:
            drift.append(f"{name}\n    C  {current}\n    py {signature}")
    assert not drift, "cdef drifted from rumi.h:\n" + "\n".join(drift)


def test_cdef_public_types_match_the_header():
    selected = set(_typedef_blocks(_PUBLIC_TYPES))
    header_types = _typedef_blocks(_HEADER.read_text())
    cdef_types = _typedef_blocks(_cdef_text())
    drift = [
        f"{name}: C {header_types.get(name)}, py {cdef_types.get(name)}"
        for name in sorted(selected)
        if header_types.get(name) != cdef_types.get(name)
    ]
    assert not drift, "cdef type layouts drifted from rumi.h:\n" + "\n".join(drift)


def test_public_c_api_matches_the_recorded_signatures(c_declarations):
    baseline = _declarations(_PUBLIC_API)
    assert len(baseline) == 54
    drift = []
    for name, signature in baseline.items():
        current = c_declarations.get(name)
        if current != signature:
            drift.append(f"{name}: expected {signature}, found {current}")
    assert not drift, "public C API changed:\n" + "\n".join(drift)


def test_public_c_types_match_the_recorded_layouts():
    baseline = _typedef_blocks(_PUBLIC_TYPES)
    current = _typedef_blocks(_HEADER.read_text())
    assert len(baseline) == 11
    drift = [
        f"{name}: expected {signature}, found {current.get(name)}"
        for name, signature in baseline.items()
        if current.get(name) != signature
    ]
    assert not drift, "public C types changed:\n" + "\n".join(drift)

    # Keep the binding's ABI version synchronized with the public header.
    from rumi._ffi import API_VERSION
    api_version = re.search(r"^#define RUMI_API_VERSION\s+(\d+)$",
                            _HEADER.read_text(), re.MULTILINE)
    assert api_version and int(api_version[1]) == API_VERSION == 1


def test_device_codes_match_the_public_header():
    from rumi._ffi import lib

    codes = {name: int(code) for name, code in re.findall(
        r"^#define (RUMI_DEVICE_\w+)\s+(\d+)$", _HEADER.read_text(),
        re.MULTILINE)}
    assert codes == {"RUMI_DEVICE_CUDA": 2, "RUMI_DEVICE_METAL": 8,
                     "RUMI_DEVICE_ROCM": 10, "RUMI_DEVICE_ONEAPI": 14}
    assert all(getattr(lib, name) == code for name, code in codes.items())


def test_the_user_defined_crs_value_matches_the_public_header():
    from rumi._ffi import lib

    value = re.search(r"^#define RUMI_CRS_USER_DEFINED\s+(\d+)$",
                      _HEADER.read_text(), re.MULTILINE)
    assert value and int(value[1]) == lib.RUMI_CRS_USER_DEFINED == 32767


def test_binding_refuses_a_library_from_another_api():
    from rumi._ffi import API_VERSION, _check_native_abi

    class StaleLibrary:
        @staticmethod
        def rumi_api_version():
            return API_VERSION - 1

    with pytest.raises(ImportError, match="incompatible with this binding"):
        _check_native_abi(StaleLibrary())


def test_binding_refuses_a_different_dtype_row_size():
    from rumi._ffi import API_VERSION, _check_native_abi, ffi

    class WrongLayout:
        @staticmethod
        def rumi_api_version():
            return API_VERSION

        @staticmethod
        def rumi_dtype_info_size():
            return ffi.sizeof("rumi_dtype_info") + 1

    with pytest.raises(ImportError, match="C interface does not match"):
        _check_native_abi(WrongLayout())


@pytest.mark.parametrize("dtype", [257, 280, -1])
def test_check_samples_rejects_invalid_dtype_values(dtype):
    from rumi._ffi import ffi, lib

    sample = ffi.new("unsigned char[]", [0])
    assert lib.rumi_check_samples(sample, 1, dtype) == lib.RUMI_ERR_INVALID


@pytest.mark.parametrize("dtype", [257, 280, -1])
def test_geozl_compress_rejects_invalid_dtype_values(dtype):
    from rumi._ffi import ffi, lib

    chain = ffi.new("rumi_geozl_codec*", {"kind": lib.RUMI_OPENZL_ZSTD})
    frame, size = ffi.new("unsigned char**"), ffi.new("size_t*")
    status = lib.rumi_geozl_compress(
        chain, 1, dtype, ffi.new("size_t[]", [4, 4]), 2,
        ffi.new("unsigned char[]", 16), frame, size)
    assert status == lib.RUMI_ERR_INVALID
    assert ffi.string(lib.rumi_last_error()) == b"unknown dtype"
    assert frame[0] == ffi.NULL


def test_the_copied_codecs_have_the_numbers_of_the_header():
    from rumi._ffi import ffi
    from rumi.geozl._chain import CODECS

    names = ffi.typeof("rumi_geozl_kind").elements
    ours = {codec._kind: codec._name() for codec in CODECS}
    assert sorted(ours) == sorted(names)
    for kind, name in ours.items():
        prefix = "RUMI_OPENZL_" if name.startswith("openzl.") else "RUMI_GEOZL_"
        assert names[kind].startswith(prefix)
        short = names[kind].removeprefix(prefix).replace("_", "").lower()
        assert short == name.removeprefix("openzl.").lower()


def test_dtype_codes_match_the_torch_dlpack_registry():
    current = {"UNKNOWN": 0}
    for code, symbol in re.findall(
        r"RUMI_DTYPE\(\s*(\d+)\s*,\s*(\w+)", _DTYPES.read_text()
    ):
        current[symbol] = int(code)
    drift = {
        symbol: (code, current.get(symbol))
        for symbol, code in _DTYPE_CODES.items()
        if current.get(symbol) != code
    }
    assert not drift, f"dtype codes changed: {drift}"
    assert current == _DTYPE_CODES
    assert _RESERVED_DTYPE_CODES.isdisjoint(current.values())


def test_the_parser_sees_a_planted_change(c_declarations):
    planted = _declarations(
        "rumi_status rumi_write_base_offset(const rumi_write_desc* desc, "
        "uint32_t* out);"
    )
    assert planted["rumi_write_base_offset"] != c_declarations["rumi_write_base_offset"]
