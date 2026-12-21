#pragma once

#include "rumi.h"
#include "karu/karu.h"

#include <cstdarg>
#include <cstdio>

#include <array>
#include <cstdint>
#include <cstddef>
#include <expected>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(__MINGW32__) && defined(__GNUC__)
#  define RUMI_PRINTF_LIKE(format_index, first_argument) \
    [[gnu::format(gnu_printf, format_index, first_argument)]]
#elif defined(__GNUC__) || defined(__clang__)
#  define RUMI_PRINTF_LIKE(format_index, first_argument) \
    [[gnu::format(printf, format_index, first_argument)]]
#else
#  define RUMI_PRINTF_LIKE(format_index, first_argument)
#endif

struct geozl_2d_graph_s;

namespace rumi {

class ThreadPool;

RUMI_PRINTF_LIKE(1, 0)
[[nodiscard]] std::string vformat_message(const char* fmt, std::va_list ap);
RUMI_PRINTF_LIKE(1, 2)
[[nodiscard]] std::string format_message(const char* fmt, ...);

[[nodiscard]] inline std::unexpected<std::string> err(std::string message)
{
    return std::unexpected(std::move(message));
}
RUMI_PRINTF_LIKE(1, 2)
[[nodiscard]] std::unexpected<std::string> errf(const char* fmt, ...);

[[nodiscard]] std::string ordinal(std::uint64_t n);

// An environment variable, or empty when it is unset or cannot be copied.
// Windows reads the process environment, which every C runtime in the process
// writes, so a value Python or R sets after this library loads is seen.
[[nodiscard]] std::string environment(const char* name) noexcept;

// Keep the status beside the message so the C boundary never infers it from
// message text.
struct Error {
    rumi_status status{RUMI_ERR_INVALID};
    std::string message;
};

[[nodiscard]] inline std::unexpected<Error>
fail(rumi_status status, std::string message)
{
    return std::unexpected(Error{status, std::move(message)});
}
RUMI_PRINTF_LIKE(2, 3)
[[nodiscard]] std::unexpected<Error>
failf(rumi_status status, const char* fmt, ...);

// Shared wire constants keep the parser and writer on the same layout.
// MAGIC is ASCII "LOVE" in the external header.
inline constexpr std::uint32_t MAGIC       = 0x45564F4C;
inline constexpr std::uint16_t VERSION     = 1;
inline constexpr std::size_t   HEADER_SIZE = 32;

// File header constants. FILE_MAGIC is ASCII "RUMI" on the wire.
inline constexpr std::uint32_t FILE_MAGIC   = 0x494D5552;
inline constexpr std::uint16_t FILE_VERSION = 1;
inline constexpr std::uint64_t IFD_OFFSET   = 16;

inline constexpr std::uint64_t IFD_TAGS       = 13;
inline constexpr std::uint64_t IFD_ENTRY_SIZE = 20;
inline constexpr std::uint64_t IFD_SIZE       = 8 + IFD_TAGS * IFD_ENTRY_SIZE + 8;
inline constexpr std::uint64_t IFD_INLINE_BYTES = 8;

inline constexpr std::uint16_t TIFF_ASCII  = 2;
inline constexpr std::uint16_t TIFF_SHORT  = 3;
inline constexpr std::uint16_t TIFF_LONG   = 4;
inline constexpr std::uint16_t TIFF_DOUBLE = 12;
inline constexpr std::uint16_t TIFF_LONG8  = 16;

[[nodiscard]] constexpr std::uint64_t
tiff_field_bytes(std::uint16_t type) noexcept
{
    switch (type) {
        case TIFF_ASCII:  return 1;
        case TIFF_SHORT:  return 2;
        case TIFF_LONG:   return 4;
        case TIFF_DOUBLE:
        case TIFF_LONG8:  return 8;
        default:          return 0;
    }
}

// Canonical IFD order. The final two tags are Rumi extensions.
inline constexpr std::uint16_t TAG_IMAGE_WIDTH          = 256;
inline constexpr std::uint16_t TAG_IMAGE_LENGTH         = 257;
inline constexpr std::uint16_t TAG_BITS_PER_SAMPLE      = 258;
inline constexpr std::uint16_t TAG_SAMPLES_PER_PIXEL    = 277;
inline constexpr std::uint16_t TAG_TILE_WIDTH           = 322;
inline constexpr std::uint16_t TAG_TILE_LENGTH          = 323;
inline constexpr std::uint16_t TAG_TILE_OFFSETS         = 324;
inline constexpr std::uint16_t TAG_TILE_BYTE_COUNTS     = 325;
inline constexpr std::uint16_t TAG_SAMPLE_FORMAT        = 339;
inline constexpr std::uint16_t TAG_MODEL_TRANSFORMATION = 34264;
inline constexpr std::uint16_t TAG_GEO_KEY_DIRECTORY    = 34735;
inline constexpr std::uint16_t TAG_FRAME_UNIT           = 65000;
inline constexpr std::uint16_t TAG_TIME_COUNT           = 65001;

// Bound data expanded from untrusted headers before allocation. Each expanded
// frame needs one uint32 count and one uint64 offset.
inline constexpr std::size_t   MAX_PARSED_INDEX_BYTES = 64u << 20;
inline constexpr std::size_t   MAX_TIME_COORD_BYTES   = 64u << 20;
// The trailer is read whole, so its size is bounded before the read.
inline constexpr std::size_t   MAX_TRAILER_BYTES      = 64u << 20;
inline constexpr std::uint64_t INDEX_BYTES_PER_FRAME =
    sizeof(std::uint32_t) + sizeof(std::uint64_t);

[[nodiscard]] constexpr bool
expanded_index_fits(std::uint64_t frames, std::uint8_t count_bits) noexcept
{
    return count_bits == 0
        || frames <= MAX_PARSED_INDEX_BYTES / INDEX_BYTES_PER_FRAME;
}

// Maximum OpenZL frame format version accepted by the linked decoder.
[[nodiscard]] int openzl_format_version() noexcept;


// External-header blob.

#pragma pack(push, 1)
struct BlobHeader {
    std::uint32_t magic;
    std::uint16_t version;
    std::uint32_t image_width;
    std::uint32_t image_length;
    // Time steps. 1 is an Image, more is a Cube.
    std::uint32_t time_count;
    std::uint16_t tile_width;
    std::uint16_t tile_length;
    std::uint16_t samples_per_pixel;
    // For complex formats (5, 6) this holds the summed component widths.
    std::uint8_t  bits_per_sample;
    std::uint8_t  sample_format;
    // Entry in the frame_unit registry. Its concrete axes depend on B and T.
    std::uint8_t  frame_unit;
    // Counts are count_min plus packed count_bits-wide residuals.
    std::uint32_t count_min;
    std::uint8_t  count_bits;
};
#pragma pack(pop)

static_assert(sizeof(BlobHeader) == HEADER_SIZE);
static_assert(std::is_trivially_copyable_v<BlobHeader>);

// The axes a pattern names. A frame always holds the tile, H then W; Y and X
// are the image axes a pattern splits into a grid axis and a tile-local one.
enum Axis : std::uint8_t {
    AXIS_BAND = 0,
    AXIS_Y    = 1,
    AXIS_X    = 2,
    AXIS_H    = 3,
    AXIS_W    = 4,
    AXIS_TIME = 5,
};

inline constexpr std::size_t MAX_AXES = 4;

// Spatial axes present in every decoded frame.
inline constexpr std::array<std::uint8_t, 2> TILE_AXES{ AXIS_H, AXIS_W };

// Optional non-spatial frame axes.
inline constexpr std::array<std::uint8_t, 2> FRAME_AXES{ AXIS_BAND, AXIS_TIME };

// Placeholder for the only non-spatial axis whose extent exceeds one.
inline constexpr std::uint8_t AXIS_ONE = 0xFE;

// Append-only frame_unit registry. The array index is the stored value. Units
// 0 and 9 have the same decoded shape but different b/t index order.
struct UnitRow {
    std::array<std::uint8_t, MAX_AXES> axes;
    std::uint8_t                       ndim;
    bool                               time_first;
};

inline constexpr std::array<UnitRow, 10> UNIT_REGISTRY{{
    {{AXIS_H, AXIS_W},                       2, false},  // 0  h w
    {{AXIS_ONE, AXIS_H, AXIS_W},             3, false},  // 1  A h w
    {{AXIS_H, AXIS_W, AXIS_ONE},             3, false},  // 2  h w A
    {{AXIS_BAND, AXIS_TIME, AXIS_H, AXIS_W}, 4, false},  // 3  b t h w
    {{AXIS_TIME, AXIS_BAND, AXIS_H, AXIS_W}, 4, false},  // 4  t b h w
    {{AXIS_BAND, AXIS_H, AXIS_W, AXIS_TIME}, 4, false},  // 5  b h w t
    {{AXIS_TIME, AXIS_H, AXIS_W, AXIS_BAND}, 4, false},  // 6  t h w b
    {{AXIS_H, AXIS_W, AXIS_BAND, AXIS_TIME}, 4, false},  // 7  h w b t
    {{AXIS_H, AXIS_W, AXIS_TIME, AXIS_BAND}, 4, false},  // 8  h w t b
    {{AXIS_H, AXIS_W},                       2, true },  // 9  h w, t then b
}};

[[nodiscard]] constexpr bool unit_is_defined(std::uint8_t u) noexcept {
    return u < UNIT_REGISTRY.size();
}

// Number of non-spatial axes with extent greater than one.
[[nodiscard]] constexpr int
axes_present(std::uint16_t bands, std::uint32_t times) noexcept {
    return int(bands > 1) + int(times > 1);
}

// Validate a registry unit against the band and time extents.
[[nodiscard]] constexpr bool
unit_valid_for(std::uint8_t u, std::uint16_t bands, std::uint32_t times) noexcept {
    if (!unit_is_defined(u) || bands == 0 || times == 0) return false;
    const int have = axes_present(bands, times);
    if (u == 0) return true;
    if (u == 1 || u == 2) return have == 1;
    return have == 2;
}

// Resolve a unit's decoded axes. Return zero when the unit is invalid.
[[nodiscard]] constexpr std::size_t
unit_axes(std::uint8_t u, std::uint16_t bands, std::uint32_t times,
          std::array<std::uint8_t, MAX_AXES>& out) noexcept {
    if (!unit_valid_for(u, bands, times)) return 0;
    const UnitRow& row = UNIT_REGISTRY[u];
    const std::uint8_t only = bands > 1 ? AXIS_BAND : AXIS_TIME;
    for (std::size_t i = 0; i < row.ndim; ++i)
        out[i] = row.axes[i] == AXIS_ONE ? only : row.axes[i];
    return row.ndim;
}

[[nodiscard]] constexpr bool
unit_holds(std::uint8_t u, std::uint8_t axis, std::uint16_t bands,
           std::uint32_t times) noexcept {
    std::array<std::uint8_t, MAX_AXES> a{};
    const std::size_t n = unit_axes(u, bands, times, a);
    for (std::size_t i = 0; i < n; ++i) if (a[i] == axis) return true;
    return false;
}

// An axis is indexed when it is not contained in the frame.
[[nodiscard]] constexpr bool
unit_indexes_bands(std::uint8_t u, std::uint16_t bands,
                   std::uint32_t times) noexcept {
    return !unit_holds(u, AXIS_BAND, bands, times);
}

[[nodiscard]] constexpr bool
unit_indexes_time(std::uint8_t u, std::uint16_t bands,
                  std::uint32_t times) noexcept {
    return !unit_holds(u, AXIS_TIME, bands, times);
}

// Multiply two uint64 values without overflow.
[[nodiscard]] constexpr bool
mul_ok(std::uint64_t a, std::uint64_t b, std::uint64_t* out) noexcept {
    if (a != 0 && b > std::numeric_limits<std::uint64_t>::max() / a)
        return false;
    *out = a * b;
    return true;
}

// Compute frame count from the grid and indexed axes. Return false on overflow.
[[nodiscard]] constexpr bool
frame_count_of(std::uint8_t unit, std::uint64_t across, std::uint64_t down,
    std::uint16_t bands, std::uint32_t times,
               std::uint64_t* out) noexcept {
    std::uint64_t n = 0;
    if (!mul_ok(across, down, &n)) return false;
    if (unit_indexes_bands(unit, bands, times)) {
        if (!mul_ok(n, std::uint64_t(bands), &n)) return false;
    }
    if (unit_indexes_time(unit, bands, times)) {
        if (!mul_ok(n, std::uint64_t(times), &n)) return false;
    }
    *out = n;
    return true;
}

// Sample stride along x in the decoded frame layout.
[[nodiscard]] constexpr std::uint64_t
unit_pixel_step(std::uint8_t u, std::uint16_t bands,
                std::uint32_t times) noexcept {
    std::array<std::uint8_t, MAX_AXES> a{};
    const std::size_t n = unit_axes(u, bands, times, a);
    std::uint64_t step = 1;
    bool behind = false;
    for (std::size_t i = 0; i < n; ++i) {
        if (a[i] == AXIS_W) { behind = true; continue; }
        if (!behind || a[i] == AXIS_H) continue;
        step *= a[i] == AXIS_BAND ? bands : times;
    }
    return step;
}

// Sample offset of one (band, time) plane in a C-contiguous decoded frame.
[[nodiscard]] constexpr std::uint64_t
unit_plane_offset(std::uint8_t u, std::uint16_t bands, std::uint32_t times,
                  std::uint32_t band, std::uint32_t time,
                  std::uint32_t h, std::uint32_t w) noexcept {
    std::array<std::uint8_t, MAX_AXES> a{};
    const std::size_t n = unit_axes(u, bands, times, a);
    std::uint64_t stride = 1, off = 0;
    for (std::size_t i = n; i-- > 0;) {
        if (a[i] == AXIS_BAND) { off += std::uint64_t(band) * stride; stride *= bands; }
        else if (a[i] == AXIS_TIME) { off += std::uint64_t(time) * stride; stride *= times; }
        else stride *= (a[i] == AXIS_H ? h : w);
    }
    return off;
}

// The frame's axis order for a unit, such as "b h w". Empty names no layout.
[[nodiscard]] std::string
unit_name(std::uint8_t unit, std::uint16_t bands, std::uint32_t times);

// The letter a pattern writes for an axis role, or an empty view.
[[nodiscard]] std::string_view axis_name(std::uint8_t axis) noexcept;

// Indexed axes from outermost to innermost, omitting singleton axes.
[[nodiscard]] std::size_t
unit_index_axes(std::uint8_t unit, std::uint16_t bands, std::uint32_t times,
                std::array<std::uint8_t, 2>& out) noexcept;

// Resolve an axis order to a frame unit.
[[nodiscard]] std::expected<std::uint8_t, std::string>
unit_from_name(std::string_view name, std::uint16_t bands, std::uint32_t times);


// Every file ends with a trailer: one text per band, then the time axis. It
// follows the frames so that its size never moves one.

// TRAILER_MAGIC is ASCII "TAIL" on the wire. Version 2 adds a CRS definition
// after the time residuals and is written only when there is one.
inline constexpr std::uint32_t TRAILER_MAGIC       = 0x4C494154;
inline constexpr std::uint16_t TRAILER_VERSION     = 1;
inline constexpr std::uint16_t TRAILER_VERSION_CRS = 2;
inline constexpr std::int64_t  TIME_DAY            = 86400;

// A band text and a CRS definition are each stored after a uint16 byte length.
inline constexpr std::size_t   MAX_BAND_TEXT_BYTES = 0xFFFF;
inline constexpr std::size_t   MAX_CRS_TEXT_BYTES  = 0xFFFF;

enum TimeType : std::uint8_t {
    TIME_INTERVAL = 1,
    TIME_INSTANT  = 2,
};

#pragma pack(push, 1)
struct TrailerHead {
    std::uint32_t magic;
    std::uint16_t version;
};

// Follows the last band text.
struct TimeFields {
    std::uint8_t  time_type;
    std::uint8_t  time_bits;
    std::int64_t  time_epoch;
    std::int64_t  time_step;
    std::uint32_t time_scale;
};
#pragma pack(pop)

static_assert(sizeof(TrailerHead) == 6);
static_assert(sizeof(TimeFields) == 22);
static_assert(std::is_trivially_copyable_v<TrailerHead>);
static_assert(std::is_trivially_copyable_v<TimeFields>);

// Decoded time axis. scale converts each coordinate unit to POSIX seconds.
struct TimeAxis {
    std::uint8_t              type{};
    std::uint32_t             scale{1};
    std::vector<std::int64_t> coords;
};

// Decoded trailer. bands holds one UTF-8 text per band, in band order. crs
// holds the PROJJSON of a CRS with no EPSG code, and is empty otherwise.
struct Trailer {
    std::vector<std::string> bands;
    TimeAxis                 time;
    std::string              crs{};
};

// Convert POSIX seconds to a time axis with the canonical storage scale.
[[nodiscard]] std::expected<TimeAxis, std::string>
axis_from_seconds(std::uint8_t type, std::span<const std::int64_t> seconds);

// The trailer bytes for a file with these band and time counts.
[[nodiscard]] std::expected<std::vector<std::byte>, std::string>
encode_trailer(const Trailer& trailer, std::uint16_t bands,
               std::uint32_t time_count);

// Decode and validate a trailer that spans all of bytes.
[[nodiscard]] std::expected<Trailer, std::string>
decode_trailer(std::span<const std::byte> bytes, std::uint16_t bands,
               std::uint32_t time_count);

// Checks a PROJJSON CRS definition and returns its GeoTIFF model,
// MODEL_PROJECTED or MODEL_GEOGRAPHIC, from its type.
[[nodiscard]] std::expected<std::uint16_t, std::string>
crs_definition_model(std::string_view text);

// Number of stored coordinates for T time steps.
[[nodiscard]] constexpr std::uint64_t
time_coord_count(std::uint8_t type, std::uint32_t t) noexcept {
    return type == TIME_INTERVAL ? std::uint64_t(t) * 2 : std::uint64_t(t);
}

// Return the equivalent frame unit with singleton axes omitted.
[[nodiscard]] constexpr std::uint8_t
effective_unit(std::uint8_t u, std::uint16_t bands, std::uint32_t times) noexcept {
    if (!unit_is_defined(u) || unit_valid_for(u, bands, times)) return u;
    std::array<std::uint8_t, MAX_AXES> want{};
    std::size_t nw = 0;
    const UnitRow& row = UNIT_REGISTRY[u];
    const std::uint8_t only = bands > 1 ? AXIS_BAND : AXIS_TIME;
    for (std::size_t i = 0; i < row.ndim; ++i) {
        const std::uint8_t a = row.axes[i] == AXIS_ONE ? only : row.axes[i];
        if ((a == AXIS_BAND && bands <= 1) || (a == AXIS_TIME && times <= 1))
            continue;
        want[nw++] = a;
    }
    for (std::uint8_t k = 0; k < UNIT_REGISTRY.size(); ++k) {
        std::array<std::uint8_t, MAX_AXES> got{};
        const std::size_t ng = unit_axes(k, bands, times, got);
        if (ng != nw) continue;
        bool same = true;
        for (std::size_t i = 0; i < ng; ++i) same &= got[i] == want[i];
        if (same) return k;
    }
    return u;
}

enum class ParseError {
    blob_too_short,
    bad_magic,
    unsupported_version,
    invalid_sample_format,
    invalid_frame_unit,
    invalid_dimensions,
    blob_size_mismatch,
    frame_count_overflow,
    frame_size_overflow,
    frame_too_large,
    index_too_large,
    non_positive_frame_byte_count,
    offset_overflow,
    invalid_count_bits,
    non_canonical_counts,
    count_overflow,
};

[[nodiscard]] std::string_view describe(ParseError e) noexcept;

// Start of frame data in the fixed IFD layout.
[[nodiscard]] std::uint64_t derived_base_offset(std::uint32_t bands,
                                                std::uint64_t frames) noexcept;

// Canonical count packing and packed-region size.
struct CountPacking {
    std::uint32_t min;
    std::uint8_t  bits;
    std::size_t   bytes;
};

[[nodiscard]] CountPacking
plan_counts(std::span<const std::uint32_t> counts) noexcept;

// Writes counts.size() residuals into out, which must hold p.bytes.
void pack_counts(std::span<const std::uint32_t> counts,
                 const CountPacking& p, std::byte* out) noexcept;

[[nodiscard]] std::vector<std::byte>
encode_blob(BlobHeader fields, std::span<const std::uint32_t> counts);

struct Header {
    std::uint32_t image_width{};
    std::uint32_t image_length{};
    std::uint16_t tile_width{};
    std::uint16_t tile_length{};
    std::uint32_t time_count{};
    std::uint16_t samples_per_pixel{};
    std::uint8_t  bits_per_sample{};
    std::uint8_t  sample_format{};
    std::uint8_t  frame_unit{};
    std::uint64_t base_frame_offset{};

    std::uint32_t tiles_across{};
    std::uint32_t tiles_down{};
    std::uint32_t frame_count{};
    std::size_t   bytes_per_sample{};
    std::uint8_t  component_bytes{};
    std::size_t   max_frame_size{};
    rumi_dtype    dtype{RUMI_DT_UNKNOWN};

    std::vector<std::uint32_t> frame_byte_counts;
    std::vector<std::uint64_t> frame_offsets;
    // Constant counts remain implicit to avoid per-frame index allocations.
    std::uint32_t constant_frame_byte_count{};

    [[nodiscard]] std::uint32_t
    frame_byte_count(std::uint32_t i) const noexcept {
        return constant_frame_byte_count != 0
             ? constant_frame_byte_count : frame_byte_counts[i];
    }

    [[nodiscard]] std::uint64_t frame_offset(std::uint32_t i) const noexcept {
        return constant_frame_byte_count != 0
             ? base_frame_offset + std::uint64_t(i) * constant_frame_byte_count
             : frame_offsets[i];
    }

    // Byte just past the last frame. The file must be at least this large.
    [[nodiscard]] std::uint64_t data_end() const noexcept {
        return constant_frame_byte_count != 0
             ? base_frame_offset
               + std::uint64_t(frame_count) * constant_frame_byte_count
             : (frame_offsets.empty()
                ? base_frame_offset
                : frame_offsets.back() + frame_byte_counts.back());
    }

    // Grid position is outermost, followed by the indexed axes in unit order.
    [[nodiscard]] std::uint64_t frame_index(std::uint32_t row,
                                            std::uint32_t col,
                                            std::uint32_t band,
                                            std::uint32_t time) const noexcept {
        std::uint64_t idx = std::uint64_t(row) * tiles_across + col;
        const bool tf = UNIT_REGISTRY[frame_unit].time_first;
        const std::uint8_t order[2] = { tf ? AXIS_TIME : AXIS_BAND,
                                        tf ? AXIS_BAND : AXIS_TIME };
        for (const std::uint8_t ax : order) {
            if (unit_holds(frame_unit, ax, samples_per_pixel, time_count))
                continue;
            idx = ax == AXIS_BAND ? idx * samples_per_pixel + band
                                  : idx * time_count + time;
        }
        return idx;
    }
};

// Allocates the frame arrays, so not noexcept. Format errors use ParseError.
[[nodiscard]] std::expected<Header, ParseError>
parse_blob(std::span<const std::byte> blob);

// Return the dtype registry generated from rumi_dtypes.def.
[[nodiscard]] const rumi_dtype_info*
dtype_table(std::size_t* count) noexcept;

[[nodiscard]] const rumi_dtype_info* find_dtype(rumi_dtype dtype) noexcept;

// Resolve a sample encoding, or return RUMI_DT_UNKNOWN.
[[nodiscard]] rumi_dtype
sample_to_dtype(std::uint8_t sample_format,
                std::uint8_t bits_per_sample) noexcept;

[[nodiscard]] std::size_t dtype_size(rumi_dtype dt) noexcept;


// Sources.

// The C and C++ APIs share the exact range type, including its ABI layout.
using Range = ::rumi_range;

// One Karu client lease per Rumi operation. A calling thread reuses its client
// while the current GDAL-style environment snapshot still matches, retaining
// connections but no object data or metadata. The client remains lazy, so
// memory-backed reads do not start transport workers.
class TransportSession {
public:
    TransportSession() = default;
    ~TransportSession();

    TransportSession(const TransportSession&) = delete;
    TransportSession& operator=(const TransportSession&) = delete;

    [[nodiscard]] karu_client* client() noexcept;
    [[nodiscard]] karu_status status() const noexcept { return status_; }

private:
    std::shared_ptr<karu_client> client_;
    karu_status  status_{KARU_OK};
    bool         initialized_{};
};

// Size and version of a source, as read_ends found them.
struct SourceEnds {
    std::uint64_t size = 0;
    // Strong ETag of a remote object, or empty.
    std::string   version;
};

// Concurrent positional byte source.
class Source {
public:
    virtual ~Source() = default;

    // if_match, when not null, is the version the bytes must come from.
    [[nodiscard]] virtual std::size_t
    read(TransportSession& transport, std::uint64_t offset,
         std::size_t count, void* buffer, const char* if_match) noexcept = 0;

    // Exact addressable size. Remote implementations may perform one explicit
    // metadata request; normal reads avoid this through remote_locator().
    [[nodiscard]] virtual std::expected<std::uint64_t, std::string>
    size(TransportSession& transport) const = 0;

    // The first head.size() and the last tail.size() bytes with the exact
    // size, in one round trip for a remote source. Each span receives
    // min(span.size(), size) bytes.
    [[nodiscard]] virtual std::expected<SourceEnds, std::string>
    read_ends(TransportSession& transport, std::span<std::byte> head,
              std::span<std::byte> tail) const = 0;

    // Remote transport sources expose their resolved Karu locator so an entire
    // decode plan can be fetched as one request batch.
    [[nodiscard]] virtual const karu_locator*
    remote_locator() const noexcept { return nullptr; }
};

// A path or URI resolved by Karu. The source owns identity only; transport
// state belongs to the operation-scoped TransportSession.
class TransportSource final : public Source {
public:
    [[nodiscard]] static std::expected<std::unique_ptr<TransportSource>, std::string>
    open(const char* path) noexcept;

    ~TransportSource() override;

    [[nodiscard]] std::size_t
    read(TransportSession& transport, std::uint64_t offset,
         std::size_t count, void* buffer, const char* if_match) noexcept override;

    [[nodiscard]] std::expected<std::uint64_t, std::string>
    size(TransportSession& transport) const override;

    [[nodiscard]] std::expected<SourceEnds, std::string>
    read_ends(TransportSession& transport, std::span<std::byte> head,
              std::span<std::byte> tail) const override;

    [[nodiscard]] const karu_locator*
    remote_locator() const noexcept override;

    // Used internally to batch positional reads from both paths and URIs.
    [[nodiscard]] const karu_locator* transport_locator() const noexcept;

private:
    TransportSource() = default;
    karu_locator* locator_{};
    bool          remote_{};
};

// Borrowed memory buffer; the caller keeps it alive with the source.
class MemorySource final : public Source {
public:
    MemorySource(const void* data, std::size_t size) noexcept
        : data_(static_cast<const std::byte*>(data)), size_(size) {}

    [[nodiscard]] std::size_t
    read(TransportSession& transport, std::uint64_t offset,
         std::size_t count, void* buffer, const char* if_match) noexcept override;

    [[nodiscard]] std::expected<std::uint64_t, std::string>
    size(TransportSession&) const override { return size_; }

    [[nodiscard]] std::expected<SourceEnds, std::string>
    read_ends(TransportSession& transport, std::span<std::byte> head,
              std::span<std::byte> tail) const override;

private:
    const std::byte* data_;
    std::uint64_t    size_;
};

// Planning and decoding.

struct FrameSpec {
    std::uint16_t tile_width;
    std::uint16_t tile_length;
    std::uint8_t  bytes_per_sample;
    // Complex samples may also decode as a stream of their two components.
    std::uint8_t  component_bytes;
    // Logical sample width; boolean bytes are restricted to 0 or 1.
    std::uint8_t  bits_per_sample;
    // Maximum decoded frame size used to allocate worker scratch buffers.
    std::size_t   frame_bytes;
};

// Decode task for one compressed frame. Direct tasks target the output buffer;
// other tasks decode to scratch before copying the requested rectangle.
struct FrameTask {
    Source*       source;
    // Remote plans point directly at a Karu-owned compressed buffer. Local and
    // memory sources leave this null and are read positionally by the worker.
    const std::byte* compressed;
    std::uint64_t offset;
    std::uint32_t compressed_size;
    std::uint32_t frame_width;
    std::size_t   frame_bytes;
    std::size_t   destination;
    bool          direct;
    std::uint32_t src_x;
    std::uint32_t src_y;
    std::uint32_t w;
    std::uint32_t h;
    std::size_t   dst_pitch;
    std::size_t   dst_pixel_stride;
    // Bytes between adjacent x samples in the decoded frame.
    std::size_t   src_pixel_stride;
    // Source and destination offsets for each selected plane. offset_at points
    // into Plan's backing vectors until bind_offsets assigns stable pointers.
    const std::int64_t* src_offset;
    const std::int64_t* dst_offset;
    std::size_t         offset_at;
    std::size_t         plane_count;
    std::size_t         item;  // 1-based label in a multi-item read, else 0
    // Tasks in the same nonzero write group run on one worker.
    std::size_t         write_group;
};

struct Plan {
    std::vector<FrameTask> tasks;
    FrameSpec              spec;
    // Borrowed for the synchronous lifetime of Executor::run().
    TransportSession*      transport{};
    // CPU reads provide the output base here. Device reads use destination
    // offsets from FrameTask directly.
    std::byte*             output{};
    // Backing storage for FrameTask plane offsets.
    std::vector<std::int64_t> src_offset;
    std::vector<std::int64_t> dst_offset;
    // Zero leaves a task ungrouped.
    std::size_t               next_write_group{1};
};

// Bind task pointers after the offset vectors stop growing.
inline void bind_offsets(Plan& plan) noexcept {
    for (FrameTask& t : plan.tasks) {
        t.src_offset = plan.src_offset.data() + t.offset_at;
        t.dst_offset = plan.dst_offset.data() + t.offset_at;
    }
}

class Executor {
public:
    explicit Executor(ThreadPool* pool) noexcept;
    [[nodiscard]] bool run(std::span<const FrameTask> tasks,
                           const FrameSpec& spec,
                           TransportSession* transport,
                           std::byte* output) const;

    // Status of the most recent run. RUMI_OK when run() returned true.
    [[nodiscard]] rumi_status status() const noexcept;

    // First failing task's message after a run that returned false, else empty.
    [[nodiscard]] const std::string& error() const noexcept { return error_; }

private:
    ThreadPool*         pool_;
    mutable std::string error_;
    mutable rumi_status status_{RUMI_OK};
};

// Layout.

// Compiled frame pattern. input and frame preserve their textual axis order;
// index is outermost first. frame_unit_for resolves singleton extents.
struct FramePattern {
    std::array<std::uint8_t, MAX_AXES> input{};
    std::size_t                        input_ndim{};
    std::array<std::uint8_t, MAX_AXES> frame{};
    std::size_t                        frame_ndim{};
    // The axes the frame index walks, outermost first.
    std::array<std::uint8_t, 2>        index{};
    std::size_t                        index_ndim{};
};

// Parses "b (row h) (col w) -> row col (b h w)". Allocates, so not noexcept.
[[nodiscard]] std::expected<FramePattern, std::string>
compile_frame_pattern(std::string_view pattern);

// Position, clipped shape, and input permutation for one frame index.
struct FrameAt {
    std::uint32_t                      row{}, col{}, band{}, time{}, h{}, w{};
    std::array<std::int64_t, MAX_AXES> dims{};
    // How to permute a cut taken in canonical order, the axes the frame holds
    // in b then t order followed by h and w, into the layout's own order.
    std::array<std::uint8_t, MAX_AXES> perm{};
    std::size_t                        ndim{};
};

[[nodiscard]] std::expected<FrameAt, std::string>
frame_at_index(std::uint8_t unit, std::uint32_t width, std::uint32_t length,
               std::uint16_t tile, std::uint16_t bands, std::uint32_t times,
               std::uint64_t index);

// Grid and frame count for a description, the same arithmetic the writer uses.
[[nodiscard]] std::expected<std::uint64_t, std::string>
frame_geometry(std::uint8_t unit, std::uint32_t width, std::uint32_t length,
               std::uint16_t tile, std::uint16_t bands, std::uint32_t times,
               std::uint32_t* across, std::uint32_t* down);

// The registry value a compiled pattern names for a raster of this shape.
[[nodiscard]] std::expected<std::uint8_t, std::string>
frame_unit_for(const FramePattern& p, std::uint16_t bands, std::uint32_t times);

// The axes a result may carry, in canonical order.
enum OutAxis : std::size_t { OUT_N = 0, OUT_T = 1, OUT_B = 2, OUT_Y = 3, OUT_X = 4 };
inline constexpr std::size_t OUT_NDIM = 5;

struct LayoutPlan {
    std::vector<std::int64_t>              shape;
    std::array<std::int64_t, OUT_NDIM>     stride{};
    bool                                   native{};
};

// Compile output shape and element strides for post-selection extents
// (n, t, b, y, x). Omitted axes must have extent one.
[[nodiscard]] std::expected<LayoutPlan, std::string>
compile_layout(std::string_view pattern,
               std::int64_t n, std::int64_t t, std::int64_t b,
               std::int64_t y, std::int64_t x);


// Resource limits.

// Default maximum decoded frame allocation. This is an implementation resource
// limit, not a format constraint. Passing zero to set_max_frame_bytes restores
// this value.
inline constexpr std::uint64_t DEFAULT_MAX_FRAME_BYTES = 1ull << 30;

std::uint64_t set_max_frame_bytes(std::uint64_t n) noexcept;
[[nodiscard]] std::uint64_t max_frame_bytes() noexcept;

// Threads.

// Process-wide read thread count. The first parallel read pins the value; a
// forked child initializes its own value and pool.
int set_num_threads(int n) noexcept;
[[nodiscard]] int num_threads() noexcept;
[[nodiscard]] const char* thread_configuration_error() noexcept;


// Checksums.

// Process-wide OpenZL checksum verification. The first decoded frame pins it.
bool set_checksum_verification(bool on) noexcept;
[[nodiscard]] bool checksum_verification() noexcept;
[[nodiscard]] bool pin_checksum_verification() noexcept;
[[nodiscard]] const char* checksum_configuration_error() noexcept;


// Reading.

[[nodiscard]] std::expected<void, std::string>
validate_request(const Header& h, std::span<const int> times,
                 std::span<const int> bands,
                 int y_off, int y_size, int x_off, int x_size);

// Headers read together must agree on everything but their image size.
[[nodiscard]] std::expected<void, std::string>
compatible_headers(std::span<const Header* const> headers);

// Compute required ranges from the external header without I/O.
[[nodiscard]] std::vector<Range>
plan_ranges(const Header& h, std::span<const int> times,
            std::span<const int> bands,
            int y_off, int y_size, int x_off, int x_size);

[[nodiscard]] std::expected<std::vector<Range>, std::string>
plan_ranges_checked(const Header& h, std::span<const int> times,
                    std::span<const int> bands,
                    int y_off, int y_size, int x_off, int x_size);

// Band and time indices come from the 1-based C API.
[[nodiscard]] std::expected<void, Error>
read_window(Source& src, const Header& h,
            std::span<const int> times, std::span<const int> bands,
            int y_off, int y_size, int x_off, int x_size,
            const LayoutPlan& layout, std::byte* dst);

// Read one fixed-size window per source. Item k uses (y_offs[k], x_offs[k])
// and lands in OUT_N order.
//
// Headers must agree on tile size, band count, dtype, time step count, and
// which of band and time a frame holds. Image dimensions may differ.
[[nodiscard]] std::expected<void, Error>
read_many(std::span<Source* const> sources,
          std::span<const Header* const> headers,
          std::span<const int> y_offs, std::span<const int> x_offs,
          std::span<const int> times, std::span<const int> bands,
          int y_size, int x_size,
          const LayoutPlan& layout, std::byte* dst);

// Device memory of a DLPack GPU read.
struct GpuOutput;

class GpuDecoder {
public:
    static bool available(int device_type) noexcept;
    // Device of the calling thread's current context, as frameworks set it.
    [[nodiscard]] static std::expected<int, Error> current_device(int device_type);
    static std::expected<std::unique_ptr<GpuDecoder>, Error>
    create(int device_type, int device, std::size_t threads,
           std::size_t max_decoded_bytes);

    ~GpuDecoder();
    GpuDecoder(const GpuDecoder&) = delete;
    GpuDecoder& operator=(const GpuDecoder&) = delete;

    [[nodiscard]] std::expected<void, Error> synchronize();
    [[nodiscard]] std::size_t max_decoded_bytes() const noexcept;
    [[nodiscard]] int device_type() const noexcept;
    [[nodiscard]] int device() const noexcept;
    // Host memory for compressed frames, reused by every read of this decoder
    // and bounded by its decode budget. Empty when it cannot grow.
    [[nodiscard]] std::span<std::byte> transfer_staging(std::size_t bytes) noexcept;
    // The decoder's own CUDA stream, used by DLPack reads. NULL on Metal.
    [[nodiscard]] void* stream() const noexcept;
    // Device memory that outlives this decoder. release frees it.
    [[nodiscard]] std::expected<GpuOutput*, Error> allocate(std::size_t bytes);
    // Marks output ready after the work queued so far on stream().
    [[nodiscard]] std::expected<void, Error> finish(GpuOutput* output);
    static void* data(const GpuOutput* output) noexcept;
    // Makes stream wait for output on the device and frees output in stream
    // order. NULL stream waits on the host and frees once the device is idle.
    [[nodiscard]] static std::expected<void, Error>
    hand_off(GpuOutput* output, void* stream);
    static void release(GpuOutput* output) noexcept;
    [[nodiscard]] std::expected<void, Error>
    decode(const Plan& plan, std::span<const FrameTask> tasks,
           void* destination, std::size_t destination_bytes,
           void* stream, bool force_host);

private:
    struct Impl;
    explicit GpuDecoder(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

[[nodiscard]] std::expected<void, Error>
read_window_gpu(GpuDecoder& gpu, Source& src, const Header& h,
                std::span<const int> times, std::span<const int> bands,
                int y_off, int y_size, int x_off, int x_size,
                const LayoutPlan& layout, void* dst, std::size_t dst_size,
                void* stream, bool force_host);

[[nodiscard]] std::expected<void, Error>
read_many_gpu(GpuDecoder& gpu,
              std::span<Source* const> sources,
              std::span<const Header* const> headers,
              std::span<const int> y_offs, std::span<const int> x_offs,
              std::span<const int> times, std::span<const int> bands,
              int y_size, int x_size, const LayoutPlan& layout,
              void* dst, std::size_t dst_size, void* stream, bool force_host);


// Indexing.

// Georeferencing parsed while indexing a file.
struct FileGeo {
    double        transform[6]{};   // x_res, row_rot, x_origin, col_rot, y_res, y_origin
    std::uint32_t epsg{};           // 0 without a CRS, CRS_USER_DEFINED for one
                                    // the trailer defines
    bool          pixel_is_point{};
};

// Validate a source and build its external header. Optionally return metadata
// stored outside that header.
[[nodiscard]] std::expected<std::vector<std::byte>, Error>
build_blob_from_source(Source& source, FileGeo* geo = nullptr,
                       Trailer* trailer = nullptr) noexcept;

// Convenience wrapper for indexing a local file.
[[nodiscard]] std::expected<std::vector<std::byte>, Error>
build_blob_from_file(const char* path, FileGeo* geo = nullptr,
                     Trailer* trailer = nullptr) noexcept;

// Use this allocator pair for CPU DLPack data.
[[nodiscard]] std::byte* allocate_dlpack_data(std::size_t size) noexcept;
void free_dlpack_data(void* data) noexcept;

// The tensor owns data on success; the caller owns it on failure.
[[nodiscard]] DLManagedTensorVersioned*
build_dlpack(void* data, rumi_dtype dtype,
             const std::int64_t* shape, int ndim) noexcept;

// Wraps GpuDecoder::allocate memory on a GPU. The tensor deleter releases it.
[[nodiscard]] DLManagedTensorVersioned*
build_gpu_dlpack(GpuOutput* memory, int device_type, int device, rumi_dtype dtype,
                 const std::int64_t* shape, int ndim) noexcept;

// See https://docs.ogc.org/is/19-008r4/19-008r4.html
inline constexpr std::uint16_t GT_MODEL_TYPE   = 1024;
inline constexpr std::uint16_t GT_RASTER_TYPE  = 1025;
inline constexpr std::uint16_t GEOGRAPHIC_TYPE = 2048;
inline constexpr std::uint16_t PROJECTED_TYPE  = 3072;

// GeoTIFF's user-defined value. In the CRS key it names a CRS that the
// trailer defines.
inline constexpr std::uint16_t CRS_USER_DEFINED = 32767;

inline constexpr std::uint16_t MODEL_UNDEFINED  = 0;
inline constexpr std::uint16_t MODEL_PROJECTED  = 1;
inline constexpr std::uint16_t MODEL_GEOGRAPHIC = 2;
inline constexpr std::uint16_t RASTER_AREA      = 1;
inline constexpr std::uint16_t RASTER_POINT     = 2;

// GeoKey payloads. rumi's fixed EPSG profile uses only directory.
struct GeoKeys {
    std::vector<std::byte> directory;      // GeoKeyDirectory, SHORT
    std::vector<std::byte> double_params;  // GeoDoubleParams, DOUBLE
    std::vector<std::byte> ascii_params;   // GeoAsciiParams, ASCII
};

// Encodes an EPSG code in the fixed GeoKeyDirectory profile.
[[nodiscard]] std::expected<GeoKeys, std::string>
build_geokeys(std::uint32_t epsg, bool pixel_is_point) noexcept;

// Encodes CRS_USER_DEFINED under model 1 (projected) or 2 (geographic), for a
// CRS that the trailer defines.
[[nodiscard]] std::expected<GeoKeys, std::string>
build_user_geokeys(std::uint16_t model, bool pixel_is_point) noexcept;

// Return the required GTModelTypeGeoKey value for an EPSG code: 1 projected,
// 2 geographic, or 0 when unknown.
[[nodiscard]] std::uint16_t epsg_model_type(std::uint32_t epsg) noexcept;


// Writing.

// Description of one file to write. transform contains six affine coefficients;
// undefined georeferencing uses a null transform and EPSG 0. A CRS with no EPSG
// code uses CRS_USER_DEFINED and its PROJJSON in trailer.crs.
struct WriteDesc {
    std::uint32_t   image_width{};
    std::uint32_t   image_length{};
    std::uint32_t   time_count{1};
    std::uint16_t   tile_size{};
    std::uint16_t   samples_per_pixel{};
    rumi_dtype      dtype{RUMI_DT_UNKNOWN};
    const double*   transform{};
    std::uint32_t   epsg{};
    bool            pixel_is_point{};
    std::uint8_t    frame_unit{};
    // Band texts, time axis and CRS definition written after the frames.
    Trailer         trailer{};
};

// Writes the file and returns the sidecar blob for it. frames are the
// compressed payloads in frame-index order: the grid row by row, and then
// whichever of bands and time steps the frame does not hold, in the order the
// unit fixes. A frame holding both is one per grid position.
[[nodiscard]] std::expected<std::vector<std::byte>, Error>
write_file(const char* path, const WriteDesc& desc,
           const unsigned char* const* frames, const std::size_t* sizes,
           std::size_t frame_count) noexcept;

// Start of frame data for this description, without writing a file.
[[nodiscard]] std::expected<std::uint64_t, std::string>
base_offset(const WriteDesc& desc) noexcept;


// GeoZL compression.

// A GeoZL compression context for one dtype. Threads may share it, and their
// compress calls take turns.
class GeozlGraph {
public:
    [[nodiscard]] static std::expected<std::unique_ptr<GeozlGraph>, Error>
    open(const char* method, rumi_dtype dtype, const void* raster,
         std::size_t n_bytes, std::uint32_t width, std::uint32_t planes,
         const char* error, const void* nodata);

    ~GeozlGraph();
    GeozlGraph(const GeozlGraph&) = delete;
    GeozlGraph& operator=(const GeozlGraph&) = delete;

    // *out must be released with std::free.
    [[nodiscard]] std::expected<std::size_t, Error>
    compress(rumi_dtype dtype, const void* tile, std::size_t n_bytes,
             unsigned char** out);

    // The normalized error recipe, empty for lossless.
    [[nodiscard]] const std::string& error() const noexcept { return error_; }

private:
    struct Close {
        void operator()(geozl_2d_graph_s* graph) const noexcept;
    };

    GeozlGraph(rumi_dtype dtype, std::size_t sample_bytes) noexcept;
    std::unique_ptr<geozl_2d_graph_s, Close> graph_;
    // A GeoZL graph serves one call at a time.
    std::mutex        mutex_;
    rumi_dtype        dtype_;
    std::size_t       sample_bytes_;
    std::string       error_;
    std::string       method_;
};

}  // namespace rumi
